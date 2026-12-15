// SPDX-License-Identifier: GPL-3.0-or-later
// Guest address space on the host (layout and contract: include/nxrt/memory.h).
//  - fixed reservations at exact addresses (images, stacks, the kernel region), committed on demand;
//  - the heap: one pagefile-backed section (SEC_RESERVE) with a primary view at kHeapBase and alias views of the same
//    section pages, so one physical page can be seen at two guest addresses;
//  - a Horizon-style vm map kept beside the real mappings for svcQueryMemory.
#include "nxrt/game.h"
#include "nxrt/memory.h"

#include "../os/plat.h"
#include "nxrt/config.h"
#include "nxrt/gauge.h"
#include "nxrt/log.h"
#include "nxrt/write_watch.h"

#include <algorithm>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace nxrt::mem {
namespace {

constexpr const char* kTag = "mem";
constexpr uint64_t kAddrLimit = 0x800000000000ull;  // user-mode address limit of x64 hosts (47 bits)
constexpr uint64_t kVmEnd = 0x8000000000ull;         // end of the address space reported by vm_query
constexpr int kAliasTries = 16;

// The public Prot lives in nxrt::mem (memory.h); plat::Prot is the same list by construction. The conversion helpers
// below keep the mapping in one place.

inline plat::Prot plat_prot(Prot p) {
    switch (p) {
        case Prot::None: return plat::Prot::None;
        case Prot::R:    return plat::Prot::R;
        case Prot::RW:   return plat::Prot::RW;
        case Prot::RX:   return plat::Prot::RX;
        case Prot::RWX:  return plat::Prot::RWX;
    }
    return plat::Prot::None;
}

uint64_t align_up(uint64_t v, uint64_t a) { return (v + a - 1) & ~(a - 1); }

// Whole pages covering [addr, addr+size). False when the range leaves the user address space.
bool page_span(uint64_t addr, uint64_t size, uint64_t* start, uint64_t* end) {
    if (size > kAddrLimit || addr > kAddrLimit - size) return false;
    *start = addr & ~(kPage - 1);
    *end = align_up(addr + size, kPage);
    return true;
}

// ---- fixed reservations (guarded by g_fixed_mu) ----
struct Fixed {
    uint64_t size;
    std::string tag;
};
std::mutex g_fixed_mu;
std::map<uint64_t, Fixed> g_fixed;

// ---- module state ----
std::mutex g_state_mu;                    // init / shutdown
std::atomic<bool> g_inited{false};
std::atomic<uint64_t> g_default_heap{0};  // bytes, from Config or [memory] heap_gb
std::mutex g_alias_base_mu;
std::atomic<uint64_t> g_alias_base{0};
std::atomic<uint64_t> g_alias_guard{0};   // init()-time MEM_RESERVE holding the alias window before Vulkan/drivers load

bool host_range_free(uint64_t base, uint64_t size, uint64_t* blocker_start = nullptr, uint64_t* blocker_size = nullptr) {
    uint64_t cur = base;
    const uint64_t end = base + size;
    while (cur < end) {
        // Walk the host's free ranges. On Windows this is VirtualQuery over MEM_FREE regions; on Linux the address
        // space below kMainBase is ours to claim, and only /proc/self/maps ranges that are mapped block a probe.
        // The probe mmaps PROT_NONE with MAP_FIXED_NOREPLACE, which fails cleanly on a taken range.
#if NXRT_PLAT_WIN32
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof mbi) != sizeof mbi) return false;
        if (mbi.State != MEM_FREE) {
            if (blocker_start) *blocker_start = reinterpret_cast<uint64_t>(mbi.BaseAddress);
            if (blocker_size) *blocker_size = mbi.RegionSize;
            return false;
        }
        const uint64_t r_end = reinterpret_cast<uint64_t>(mbi.BaseAddress) + static_cast<uint64_t>(mbi.RegionSize);
#else
        // Probe one allocation-granularity page: MAP_FIXED_NOREPLACE fails when anything is mapped there.
        if (!plat::probe_free(cur, kAllocGranularity)) {
            if (blocker_start) *blocker_start = cur;
            if (blocker_size) *blocker_size = kAllocGranularity;
            return false;
        }
        // Assume the caller-aligned stride; the loop below advances by one stride and re-probes.
        const uint64_t r_end = cur + kAllocGranularity;
#endif
        if (r_end <= cur) return false;
        cur = r_end;
    }
    return true;
}

uint64_t select_alias_base() {
    uint64_t b_start = 0, b_size = 0;
    if (host_range_free(kAliasBase, kAliasSize, &b_start, &b_size)) return kAliasBase;
    static constexpr uint64_t kPreferred[] = {
        0x4000000000ull, 0x3000000000ull, 0x1000000000ull, 0x5000000000ull,
    };
    for (uint64_t cand : kPreferred) {
        if (cand + kAliasSize <= kMainBase && host_range_free(cand, kAliasSize)) {
            NXLOG_W(kTag, "alias region %llx (+%llx) blocked on host at %llx (+%llx); using %llx instead",
                    static_cast<unsigned long long>(kAliasBase), static_cast<unsigned long long>(kAliasSize),
                    static_cast<unsigned long long>(b_start), static_cast<unsigned long long>(b_size),
                    static_cast<unsigned long long>(cand));
            return cand;
        }
    }
    for (uint64_t cand = 0x0800000000ull; cand + kAliasSize <= kMainBase; cand += 0x10000000ull) {
        if (host_range_free(cand, kAliasSize)) {
            NXLOG_W(kTag, "alias region %llx (+%llx) blocked on host at %llx (+%llx); using %llx instead",
                    static_cast<unsigned long long>(kAliasBase), static_cast<unsigned long long>(kAliasSize),
                    static_cast<unsigned long long>(b_start), static_cast<unsigned long long>(b_size),
                    static_cast<unsigned long long>(cand));
            return cand;
        }
    }
    NXLOG_W(kTag, "alias region %llx (+%llx) blocked on host at %llx (+%llx) and no free 128 GiB window found; keeping %llx",
            static_cast<unsigned long long>(kAliasBase), static_cast<unsigned long long>(kAliasSize),
            static_cast<unsigned long long>(b_start), static_cast<unsigned long long>(b_size),
            static_cast<unsigned long long>(kAliasBase));
    return kAliasBase;
}

std::mutex g_kernel_mu;
uint64_t g_kernel_next = kKernelBase;     // guarded by g_kernel_mu

std::mutex g_vm_mu;
std::map<uint64_t, VmInfo> g_vm;          // start -> block, guarded by g_vm_mu
std::atomic<uint64_t> g_vm_gen{1};        // vm_generation(): changes with every change of g_vm

// ---- heap (guarded by g_heap_mu) ----
std::mutex g_heap_mu;
uint64_t g_heap_size = 0;                 // 0 = no heap; otherwise the section size = size of the primary view
std::vector<uint64_t> g_commit_bits;      // one bit per 4 KiB page of the section, set by heap_commit
uint64_t g_committed = 0;                 // bytes of pages whose bit is set
// Per 4 KiB page of the section, what the host reports for it: 0 never committed, 1 committed but no-access (a decommitted page or one
// the guest made inaccessible), 2 committed and accessible but not writable, 3 committed read-write. The table (not a host walk of the
// section view: VirtualQuery walked every page table entry, and /proc/self/smaps has no cheap equivalent) answers is_mapped, protect and
// the write tracker's arm (heap_rw_pages) for heap ranges.
std::vector<uint8_t> g_heap_cls;
std::atomic<uint64_t> g_heap_epoch{0};    // bumped by every change of the table, inside the change's OsWriteScope
struct Alias {
    uint64_t size;
    uint64_t offset;                      // section offset of the first byte of the view
};
std::map<uint64_t, Alias> g_aliases;      // view address -> record
// Alias region in use: start -> size for every live view and for every candidate address the kernel refused.
std::map<uint64_t, uint64_t> g_alias_used;
// Host-chosen views (GPU imports): address -> size, so unmap knows the length.
std::map<uint64_t, uint64_t> g_private_views;

// The heap is a plat:: section (memfd on POSIX, a SEC_RESERVE file mapping on Windows): `plat::section_active()` is
// "is the section there"; the private-heap fallback reserves kHeapBase anonymously instead.

// ---- gauges (include/nxrt/gauge.h); each callback takes the lock of the state it reads ----
// Removes its gauge when this file's statics are torn down (declared after them, so it goes first).
struct GaugeHook {
    const char* name;
    GaugeHook(const char* n, std::function<int64_t()> f) : name(n) { nxrt::gauge_register(n, std::move(f)); }
    ~GaugeHook() { nxrt::gauge_unregister(name); }
};
GaugeHook gauge_heap_reserved("mem.heap_reserved", [] { return static_cast<int64_t>(heap_reserved()); });   // section size
GaugeHook gauge_heap_committed("mem.heap_committed", [] { return static_cast<int64_t>(heap_committed()); });   // committed through heap_commit
GaugeHook gauge_aliases("mem.aliases", [] {   // heap alias views live (g_heap_mu)
    std::lock_guard<std::mutex> lk(g_heap_mu);
    return static_cast<int64_t>(g_aliases.size());
});
GaugeHook gauge_alias_used("mem.alias_used", [] {   // alias-region ranges in use, plus addresses the kernel refused (never freed: only grows)
    std::lock_guard<std::mutex> lk(g_heap_mu);
    return static_cast<int64_t>(g_alias_used.size());
});
GaugeHook gauge_fixed("mem.fixed_regions", [] {   // fixed reservations of this module (images, stacks, kernel region)
    std::lock_guard<std::mutex> lk(g_fixed_mu);
    return static_cast<int64_t>(g_fixed.size());
});
GaugeHook gauge_fixed_bytes("mem.fixed_bytes", [] {
    std::lock_guard<std::mutex> lk(g_fixed_mu);
    uint64_t n = 0;
    for (const auto& kv : g_fixed) n += kv.second.size;
    return static_cast<int64_t>(n);
});
GaugeHook gauge_vm_blocks("mem.vm_blocks", [] {   // blocks of the Horizon-style vm map kept for QueryMemory
    std::lock_guard<std::mutex> lk(g_vm_mu);
    return static_cast<int64_t>(g_vm.size());
});

// [memory] fast_query = false: ask the host (VirtualQuery / a probe map) instead of the page table above; for before/after measurements.
bool fast_query() {
    static const bool v = config_get_bool("memory", "fast_query", true);
    return v;
}

// True when [start, end) lies inside the heap primary view (g_heap_mu held).
bool in_heap_view(uint64_t start, uint64_t end) {
    return fast_query() && g_heap_size && !g_heap_cls.empty() && start >= kHeapBase && end <= kHeapBase + g_heap_size && start < end;
}

bool bit_test(uint64_t page) { return (g_commit_bits[page / 64] >> (page % 64)) & 1; }
void bit_set(uint64_t page) { g_commit_bits[page / 64] |= uint64_t{1} << (page % 64); }
void bit_clear(uint64_t page) { g_commit_bits[page / 64] &= ~(uint64_t{1} << (page % 64)); }

// ---- lazy commit (HANDOVER 80) ----------------------------------------------------------------------------------------
// SetHeapSize grants the guest a heap of several GiB, but on the host only the pages the game really touches are charged to the
// commit limit. The grant is recorded as a prefix (g_guest_hi) and commit happens on the first touch: in heap_fault (the
// Windows VEH) or in heap_fault_service (the POSIX SIGSEGV path), both without taking g_heap_mu — the faulting thread
// may hold it.
// vectored handler below) for a guest access, or in heap_touch_locked for the paths that need real pages before the guest gets
// there (is_mapped, heap_rw_pages, alias and private views). [memory] heap_commit_mb (default 1024) stays eager so start-up and
// the first pools never fault; 0 commits everything, i.e. the old behaviour.
std::atomic<uint64_t> g_guest_hi{0};                     // end of the guest-committed prefix, offset from kHeapBase
std::atomic<uint64_t> g_real_bytes{0};                   // bytes really committed to the host
std::unique_ptr<std::atomic<uint64_t>[]> g_real_bits;    // one bit per kPage: really committed
size_t g_real_words = 0;
uint64_t g_eager_bytes = 0;                              // eager commit limit; 0 = no lazy pages
// Windows VEH handle for heap_fault; unused on POSIX.
#if NXRT_PLAT_WIN32
PVOID g_heap_veh = nullptr;
#else
void* g_heap_veh = nullptr;
#endif

bool real_test(uint64_t page) {
    const size_t w = static_cast<size_t>(page >> 6);
    return w < g_real_words && ((g_real_bits[w].load(std::memory_order_relaxed) >> (page & 63)) & 1ull);
}
void real_set(uint64_t page) {
    const size_t w = static_cast<size_t>(page >> 6);
    if (w < g_real_words) g_real_bits[w].fetch_or(uint64_t{1} << (page & 63), std::memory_order_relaxed);
}
void real_clear(uint64_t page) {
    const size_t w = static_cast<size_t>(page >> 6);
    if (w < g_real_words) g_real_bits[w].fetch_and(~(uint64_t{1} << (page & 63)), std::memory_order_relaxed);
}
bool real_claim(uint64_t page) {   // true when this call set the bit
    const size_t w = static_cast<size_t>(page >> 6);
    if (w >= g_real_words) return false;
    const uint64_t m = uint64_t{1} << (page & 63);
    return (g_real_bits[w].fetch_or(m, std::memory_order_acq_rel) & m) == 0;
}

// Commit pages [p0, p1) of the primary view. g_heap_mu held, or the page already claimed by the fault handler.
bool commit_pages_locked(uint64_t p0, uint64_t p1) {
    for (uint64_t p = p0; p < p1;) {
        if (real_test(p)) {
            ++p;
            continue;
        }
        uint64_t q = p + 1;
        while (q < p1 && !real_test(q)) ++q;
        const uint64_t len = (q - p) * kPage;
        if (!plat::commit(kHeapBase + p * kPage, len, plat_prot(Prot::RW))) {
            NXLOG_E(kTag, "lazy commit [%llx, +%llx): commit failed", static_cast<unsigned long long>(p * kPage),
                    static_cast<unsigned long long>(len));
            return false;
        }
        for (uint64_t r = p; r < q; ++r) real_set(r);
        g_real_bytes.fetch_add(len, std::memory_order_relaxed);
        p = q;
    }
    return true;
}

// Commit whatever part of [start, end) is granted but not committed yet. g_heap_mu held.
// On Windows commit = VirtualAlloc(MEM_COMMIT) of untouched pages (plat::commit). On POSIX the primary view and the aliases are
// mapped PROT_NONE (never committed) and commit raises the page to its class protection — the same job through
// plat::commit over the range's not-yet-real pages. Either way, the bit table is the single source of truth.
bool heap_touch_locked(uint64_t start, uint64_t end) {
    if (!g_heap_size || start >= end || start < kHeapBase || start >= kHeapBase + g_heap_size) return false;
    end = std::min<uint64_t>(end, kHeapBase + g_heap_size);
    const uint64_t p0 = (start - kHeapBase) / kPage;
    const uint64_t p1 = align_up(end - kHeapBase, kPage) / kPage;
    return p0 >= p1 ? true : commit_pages_locked(p0, p1);
}

// First touch of a granted heap page. Windows: a VEH commits the 64 KiB chunk holding it and resumes. POSIX: the
// diag signal dispatch routes SIGSEGV inside the heap window here first; it commits the chunk and lets the access
// re-run. The faulting thread may hold g_heap_mu (the fault happened inside a heap operation), so NOTHING here may
// take a lock — atomics only, exactly like the Windows VEH path.
// Returns true when the page was committed by this call and the faulting access may simply resume.
bool heap_fault_service(uint64_t a) {
    const uint64_t hi = g_guest_hi.load(std::memory_order_acquire);
    if (!hi || a < kHeapBase || a >= kHeapBase + hi) return false;
    const uint64_t page = (a - kHeapBase) / kPage;
    if (real_test(page)) return false;   // committed already: this is a genuine fault
    // Commit the 64 KiB chunk that holds the page, but ONLY the pages of it that are still unmapped: committing
    // over a page the guest made read-only would silently widen it (Monolith's allocator relies on that).
    // plat::commit re-materialises pages as RW, so pages whose table class is narrower get restored right after,
    // from the table, without the lock: the table is written only under g_heap_mu AND with the epoch bumped, and
    // this thread either holds the lock itself (its own view is consistent) or the table is stable while it reads.
    const uint64_t chunk = (page * kPage) & ~(kAllocGranularity - 1);
    const uint64_t len = std::min<uint64_t>(kAllocGranularity, hi - chunk);
    if (!plat::commit(kHeapBase + chunk, len, plat::Prot::RW)) return false;
    for (uint64_t r = chunk / kPage; r < (chunk + len) / kPage; ++r) {
        if (real_claim(r)) g_real_bytes.fetch_add(kPage, std::memory_order_relaxed);
    }
    // Restore narrower classes the chunk commit widened. Class encoding: 1 = no-access (must go back to PROT_NONE),
    // 2 = read-only, 3 = read-write. Pages with class 0 keep the fresh RW: the table says never granted, but the
    // grant prefix (g_guest_hi) says otherwise — the grant is authoritative for first touch, so leave RW.
    const uint64_t epoch0 = g_heap_epoch.load(std::memory_order_acquire);
    for (uint64_t r = chunk / kPage; r < (chunk + len) / kPage; ++r) {
        const uint8_t cls = g_heap_cls[r];
        if (cls == 1) plat::protect(kHeapBase + r * kPage, kPage, plat::Prot::None);
        else if (cls == 2) plat::protect(kHeapBase + r * kPage, kPage, plat::Prot::R);
    }
    (void)epoch0;
    static std::atomic<uint32_t> n{0};
    const uint32_t k = n.fetch_add(1, std::memory_order_relaxed);
    if (k < 8 || (k % 4096) == 0)
        NXLOG_I(kTag, "heap fault #%u at %llx: committed %llu KiB at +%llx (real %llu MiB of %llu)", k, static_cast<unsigned long long>(a),
                static_cast<unsigned long long>(len >> 10), static_cast<unsigned long long>(chunk),
                static_cast<unsigned long long>(g_real_bytes.load(std::memory_order_relaxed) >> 20),
                static_cast<unsigned long long>(hi >> 20));
    return true;
}

// Bookkeeping for a fresh heap: page tables, the eager-commit limit and the first-touch hook.
// POSIX: diag's SIGSEGV dispatch finds heap_fault_service when the address is in the heap window; no handler is
// registered here. Windows: the VEH stays (it resumes the faulting instruction).
void init_heap_tables(uint64_t size) {
    g_heap_size = size;
    g_commit_bits.assign(static_cast<size_t>((size / kPage + 63) / 64), 0);
    g_heap_cls.assign(static_cast<size_t>(size / kPage), 0);
    g_real_words = static_cast<size_t>((size / kPage + 63) / 64);
    g_real_bits = std::make_unique<std::atomic<uint64_t>[]>(g_real_words);
    for (size_t i = 0; i < g_real_words; ++i) g_real_bits[i].store(0, std::memory_order_relaxed);
    g_committed = 0;
    g_guest_hi.store(0, std::memory_order_release);
    g_real_bytes.store(0, std::memory_order_relaxed);
    // Default 0 = commit the whole grant at SetHeapSize (the behaviour before lazy commit existed). A positive value keeps only that
    // many MiB eager and commits the rest on first touch; it is implemented and measured but NOT the default, see HANDOVER 80.4.
    int64_t mb = nxrt::config_get_int("memory", "heap_commit_mb", 0);
    if (mb < 0) mb = 0;
    g_eager_bytes = mb ? static_cast<uint64_t>(mb) << 20 : 0;
#if NXRT_PLAT_WIN32
    if (!g_heap_veh) g_heap_veh = AddVectoredExceptionHandler(1, heap_fault);
    if (!g_heap_veh) NXLOG_W(kTag, "AddVectoredExceptionHandler failed: the heap cannot commit lazily");
#else
    // heap_fault_service is wired through the POSIX signal dispatch (diag)
#endif
}

// First address >= from at which `size` bytes are free in the alias region; 0 when there is none.
uint64_t find_free_alias(uint64_t from, uint64_t size) {
    const uint64_t base = alias_base();
    const uint64_t limit = base + kAliasSize;
    uint64_t cand = std::max(from, base);
    for (;;) {
        if (cand >= limit || size > limit - cand) return 0;
        bool moved = false;
        auto it = g_alias_used.upper_bound(cand);
        if (it != g_alias_used.begin()) {
            auto p = std::prev(it);
            if (p->first + p->second > cand) {
                cand = align_up(p->first + p->second, kAllocGranularity);
                moved = true;
            }
        }
        if (!moved && it != g_alias_used.end() && it->first < cand + size) {
            cand = align_up(it->first + it->second, kAllocGranularity);
            moved = true;
        }
        if (!moved) return cand;
    }
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------------
// init / shutdown

bool init(const Config& cfg) {
    std::lock_guard lk(g_state_mu);
    if (g_inited.load()) return true;

    uint64_t heap = cfg.heap_reserve;
    if (heap == 0) {
        int64_t gb = nxrt::config_get_int("memory", "heap_gb", nxrt::game::info().platform == nxrt::game::Platform::Switch2 ? 12 : 6);
        if (gb < 1 || gb > 1024) {
            NXLOG_W(kTag, "[memory] heap_gb=%lld is out of range: using 6", static_cast<long long>(gb));
            gb = 6;
        }
        heap = static_cast<uint64_t>(gb) << 30;
    }
    g_default_heap.store(align_up(heap, kAllocGranularity));

    if (cfg.reserve_regions) {
        if (!reserve_fixed(kStackBase, kStackSize, "stack")) {
            NXLOG_E(kTag, "init failed: the stack region could not be reserved");
            return false;
        }
        if (!reserve_fixed(kKernelBase, kKernelSize, "kernel")) {
            NXLOG_E(kTag, "init failed: the kernel region could not be reserved");
            release_fixed(kStackBase);
            return false;
        }
        // Hold the alias window BEFORE Vulkan / ICDs initialize so bottom-up 256 GiB driver VA arenas (issue #33) cannot
        // swallow 0x2000000000..0x4000000000; released lazily once the guest / heap starts mapping inside it.
        std::lock_guard al(g_alias_base_mu);
        uint64_t chosen = g_alias_base.load(std::memory_order_relaxed);
        if (!chosen) {
            chosen = select_alias_base();
            g_alias_base.store(chosen, std::memory_order_release);
        }
        if (g_alias_guard.load(std::memory_order_relaxed) == 0) {
            if (plat::reserve_at(chosen, kAliasSize)) {
                g_alias_guard.store(chosen, std::memory_order_release);
            } else {
                NXLOG_W(kTag, "init: alias guard %llx (+%llx) failed", static_cast<unsigned long long>(chosen),
                        static_cast<unsigned long long>(kAliasSize));
            }
        }
    }
    {
        std::lock_guard kl(g_kernel_mu);
        g_kernel_next = kKernelBase;
    }
    g_inited.store(true);
    NXLOG_I(kTag, "init: stack %llx (+%llx), kernel %llx (+%llx), default heap %llu MiB, regions %s",
            static_cast<unsigned long long>(kStackBase), static_cast<unsigned long long>(kStackSize),
            static_cast<unsigned long long>(kKernelBase), static_cast<unsigned long long>(kKernelSize),
            static_cast<unsigned long long>(g_default_heap.load() >> 20), cfg.reserve_regions ? "reserved" : "skipped");
    return true;
}

void shutdown() {
    std::lock_guard lk(g_state_mu);
    {
        std::lock_guard hl(g_heap_mu);
        for (auto& [view, rec] : g_aliases) {
            (void)rec;
            if (!plat::alias_unmap(view, rec.size)) {
                NXLOG_E(kTag, "shutdown: unmap(alias %llx) failed", static_cast<unsigned long long>(view));
            }
        }
        g_aliases.clear();
        g_alias_used.clear();
        if (g_heap_size && !plat::section_active()) {
            plat::release(kHeapBase, g_heap_size);   // the private heap (heap_create)
        } else if (g_heap_size) {
            plat::section_destroy();                 // unmaps the primary view with the section
        }
        g_heap_size = 0;
        g_commit_bits.clear();
        g_heap_cls.clear();
        g_committed = 0;
    }
    {
        std::lock_guard fl(g_fixed_mu);
        for (auto& [addr, f] : g_fixed) {
            (void)f;
            if (!plat::release(addr, f.size)) {
                NXLOG_E(kTag, "shutdown: release(%llx) failed", static_cast<unsigned long long>(addr));
            }
        }
        g_fixed.clear();
    }
    {
        std::lock_guard vl(g_vm_mu);
        g_vm.clear();
        g_vm_gen.fetch_add(1, std::memory_order_acq_rel);
    }
    {
        std::lock_guard kl(g_kernel_mu);
        g_kernel_next = kKernelBase;
    }
    release_alias_guard();
    g_default_heap.store(0);
    g_alias_base.store(0, std::memory_order_release);
    g_inited.store(false);
    NXLOG_I(kTag, "shutdown: all mappings of this module released");
}

void release_alias_guard() {
    if (g_alias_guard.load(std::memory_order_acquire) == 0) return;
    std::lock_guard lk(g_alias_base_mu);
    const uint64_t guard = g_alias_guard.exchange(0, std::memory_order_acq_rel);
    if (!guard) return;
    if (!plat::release(guard, kAliasSize)) {
        NXLOG_W(kTag, "release_alias_guard %llx: release failed", static_cast<unsigned long long>(guard));
    } else {
        NXLOG_D(kTag, "released alias guard at %llx (+%llx)", static_cast<unsigned long long>(guard),
                static_cast<unsigned long long>(kAliasSize));
    }
}

uint64_t alias_base() {
    if (const uint64_t cached = g_alias_base.load(std::memory_order_acquire)) return cached;
    std::lock_guard lk(g_alias_base_mu);
    if (const uint64_t cached = g_alias_base.load(std::memory_order_relaxed)) return cached;
    const uint64_t chosen = select_alias_base();
    g_alias_base.store(chosen, std::memory_order_release);
    return chosen;
}

bool initialised() { return g_inited.load(); }

// ---------------------------------------------------------------------------------------------------------------------
// fixed mappings

bool reserve_fixed(uint64_t addr, uint64_t size, const char* tag) {
    if (size == 0 || addr % kAllocGranularity != 0 || addr >= kAddrLimit || size > kAddrLimit - addr) {
        NXLOG_E(kTag, "reserve %llx (+%llx) %s: address must be 64 KiB aligned and inside the user address space",
                static_cast<unsigned long long>(addr), static_cast<unsigned long long>(size), tag ? tag : "");
        return false;
    }
    size = align_up(size, kPage);
    std::lock_guard lk(g_fixed_mu);
    if (!plat::reserve_at(addr, size)) {
        NXLOG_E(kTag, "reserve %llx (+%llx) %s: reservation at that address failed",
                static_cast<unsigned long long>(addr), static_cast<unsigned long long>(size), tag ? tag : "");
        return false;
    }
    g_fixed[addr] = Fixed{size, tag ? tag : ""};
    NXLOG_D(kTag, "reserved %llx (+%llx) %s", static_cast<unsigned long long>(addr),
            static_cast<unsigned long long>(size), tag ? tag : "");
    return true;
}

bool release_fixed(uint64_t addr) {
    std::lock_guard lk(g_fixed_mu);
    auto it = g_fixed.find(addr);
    if (it == g_fixed.end()) {
        NXLOG_W(kTag, "release %llx: no reservation of this module starts there", static_cast<unsigned long long>(addr));
        return false;
    }
    if (!plat::release(addr, it->second.size)) {
        NXLOG_E(kTag, "release %llx: release failed", static_cast<unsigned long long>(addr));
        return false;
    }
    g_fixed.erase(it);
    return true;
}

bool commit(uint64_t addr, uint64_t size, Prot p) {
    uint64_t start = 0, end = 0;
    if (!page_span(addr, size, &start, &end)) return false;
    if (start == end) return true;
    const ww::OsWriteScope wws(reinterpret_cast<void*>(start), end - start);   // the write tracker keeps out of the range while it changes
    if (!plat::commit(start, end - start, plat_prot(p))) {
        NXLOG_E(kTag, "commit %llx (+%llx): commit failed", static_cast<unsigned long long>(start),
                static_cast<unsigned long long>(end - start));
        return false;
    }
    return true;
}

bool decommit(uint64_t addr, uint64_t size) {
    uint64_t start = 0, end = 0;
    if (!page_span(addr, size, &start, &end)) return false;
    if (start == end) return true;
    const ww::OsWriteScope wws(reinterpret_cast<void*>(start), end - start);
    if (!plat::decommit(start, end - start)) {
        NXLOG_E(kTag, "decommit %llx (+%llx): decommit failed", static_cast<unsigned long long>(start),
                static_cast<unsigned long long>(end - start));
        return false;
    }
    return true;
}

bool protect(uint64_t addr, uint64_t size, Prot p) {
    uint64_t start = 0, end = 0;
    if (!page_span(addr, size, &start, &end)) return false;
    if (start == end) return true;
    const ww::OsWriteScope wws(reinterpret_cast<void*>(start), end - start);   // pages the write tracker armed get this protection, not its own
    {   // heap: the page table says whether every page is committed, so one host call does it (no page-table walk over the view)
        std::lock_guard hk(g_heap_mu);
        if (in_heap_view(start, end)) {
            const uint64_t p0 = (start - kHeapBase) / kPage, p1 = (end - kHeapBase) / kPage;
            bool all = true;
            for (uint64_t q = p0; q < p1 && all; ++q) all = g_heap_cls[q] != 0;
            if (all && plat::protect(start, end - start, plat_prot(p))) {
                std::fill(g_heap_cls.begin() + static_cast<std::ptrdiff_t>(p0), g_heap_cls.begin() + static_cast<std::ptrdiff_t>(p1),
                          p == Prot::None ? uint8_t{1} : p == Prot::RW ? uint8_t{3} : uint8_t{2});
                g_heap_epoch.fetch_add(1, std::memory_order_seq_cst);
                return true;
            }
        }
    }
    // Pass 1: every page must be committed, so a failure never leaves the range half changed.
    // On POSIX this walk cannot use /proc cheaply; the heap table above already covered the heap, and every caller
    // outside it has just mapped or committed the range (their contract), so the verify pass is a Windows-only audit.
#if NXRT_PLAT_WIN32
    for (uint64_t cur = start; cur < end;) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<void*>(cur), &mbi, sizeof mbi) != sizeof mbi || mbi.RegionSize == 0) {
            NXLOG_E(kTag, "protect %llx: VirtualQuery failed, error %lu", static_cast<unsigned long long>(cur),
                    static_cast<unsigned long>(GetLastError()));
            return false;
        }
        if (mbi.State != MEM_COMMIT) {
            NXLOG_E(kTag, "protect %llx: page is not committed", static_cast<unsigned long long>(cur));
            return false;
        }
        cur = std::min<uint64_t>(end, reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize);
    }
#else
    (void)start; (void)end;
#endif
    // Pass 2: change the whole range in one host call (the page-span start/end above are already page-aligned, and
    // a range spanning differently-protected regions is fine: both hosts honour per-page protection afterwards).
    g_heap_epoch.fetch_add(1, std::memory_order_seq_cst);
    if (!plat::protect(start, end - start, plat_prot(p))) {
        NXLOG_E(kTag, "protect %llx (+%llx): mprotect/VirtualProtect failed", static_cast<unsigned long long>(start),
                static_cast<unsigned long long>(end - start));
        return false;
    }
    return true;
}

uint64_t alloc_kernel(uint64_t size, uint64_t align) {
    if (!initialised() && !init()) return 0;
    if (align == 0) align = kPage;
    if (align & (align - 1)) {
        NXLOG_E(kTag, "alloc_kernel: alignment %llx is not a power of two", static_cast<unsigned long long>(align));
        return 0;
    }
    align = std::max(align, kPage);
    if (size == 0) size = 1;
    if (size > kKernelSize) return 0;
    size = align_up(size, kPage);

    std::lock_guard lk(g_kernel_mu);
    const uint64_t a = align_up(g_kernel_next, align);
    if (a < g_kernel_next || a > kKernelBase + kKernelSize || size > kKernelBase + kKernelSize - a) {
        NXLOG_E(kTag, "alloc_kernel: kernel region exhausted (%llx used of %llx)",
                static_cast<unsigned long long>(g_kernel_next - kKernelBase),
                static_cast<unsigned long long>(kKernelSize));
        return 0;
    }
    if (!commit(a, size, Prot::RW)) return 0;
    g_kernel_next = a + size;
    return a;
}

bool is_mapped(uint64_t addr, uint64_t size) {
    uint64_t start = 0, end = 0;
    if (!page_span(addr, size, &start, &end)) return false;
    {
        std::lock_guard hk(g_heap_mu);
        if (in_heap_view(start, end)) {
            // The caller is about to use these bytes: a granted page that is not committed yet is committed here rather than left to
            // fault, so the answer is the truth and the write tracker / HLE paths get real pages (lazy commit, HANDOVER 80).
            if (!heap_touch_locked(start, end)) return false;
            const uint64_t p0 = (start - kHeapBase) / kPage, p1 = (end - kHeapBase) / kPage;
            for (uint64_t q = p0; q < p1; ++q)
                if (g_heap_cls[q] < 2) return false;
            return true;
        }
    }
    for (uint64_t cur = start; cur < end;) {
#if NXRT_PLAT_WIN32
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<void*>(cur), &mbi, sizeof mbi) != sizeof mbi || mbi.RegionSize == 0) return false;
        if (mbi.State != MEM_COMMIT) return false;
        if ((mbi.Protect & 0xFF) == PAGE_NOACCESS || (mbi.Protect & PAGE_GUARD)) return false;
        cur = std::min<uint64_t>(end, reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize);
#else
        // POSIX: mappings the runtime made itself are known to the module's own state (heap table, fixed reservations);
        // anything else in [start, end) is host-owned and mapped by definition (the loader's own image), so read the
        // effective reachability from the same probe host_range_free uses.
        if (plat::probe_free(cur, kAllocGranularity)) return false;   // was free: not mapped, so not accessible to the caller
        cur += kAllocGranularity;
#endif
    }
    return true;
}

// ---------------------------------------------------------------------------------------------------------------------
// heap section

bool heap_create(uint64_t reserve_bytes) {
    if (!initialised() && !init()) return false;
    std::lock_guard lk(g_heap_mu);
    if (g_heap_size) return true;  // a heap already exists: nothing to do

    const uint64_t want = reserve_bytes ? reserve_bytes : g_default_heap.load();
    if (want == 0) {
        NXLOG_E(kTag, "heap_create: no size given and no configured default");
        return false;
    }
    const uint64_t size = align_up(want, kAllocGranularity);
    if (size > kHeapMax) {
        NXLOG_E(kTag, "heap_create: %llu bytes exceed the heap region limit of %llu bytes",
                static_cast<unsigned long long>(size), static_cast<unsigned long long>(kHeapMax));
        return false;
    }
    // [memory] heap_section: auto (default) = a section, 1 = always, 0 = never (the Wine check is gone: on POSIX there is
    // no Wine, and under Wine on Windows the old detection still applies).
    const std::string mode = nxrt::config_get_str("memory", "heap_section", "auto");
#if NXRT_PLAT_WIN32
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const bool wine = ntdll && GetProcAddress(ntdll, "wine_get_version");
#else
    const bool wine = false;
#endif
    // A big heap used to take the private path unconditionally, because a 10.4 GiB MapViewOfFileEx at kHeapBase once failed with
    // ERROR_INVALID_ADDRESS (HANDOVER 80). The section view works again as of 2026-11-14 (measured: "section of 12288 MiB, primary
    // view at 7800000000"), and the private path costs the alias views every NVN pool needs. So the section is now tried for every
    // size and the private path is a REACTIVE fallback: only when the section or its view actually fails. [memory] heap_section = 1
    // still forbids the fallback (a failure is then an error), 0 still forbids the section.
    auto make_private = [&](const char* why) -> bool {
        if (!plat::reserve_at(kHeapBase, size)) {
            NXLOG_E(kTag, "heap_create: reserve %llu MiB at %llx failed", static_cast<unsigned long long>(size >> 20),
                    static_cast<unsigned long long>(kHeapBase));
            return false;
        }
        init_heap_tables(size);
        NXLOG_I(kTag, "heap: private memory of %llu MiB at %llx, no section (%s): no alias views, pools import at their own address",
                static_cast<unsigned long long>(size >> 20), static_cast<unsigned long long>(kHeapBase), why);
        return true;
    };
    if (mode == "0") return make_private("[memory] heap_section = 0");
    if (mode != "1" && wine) return make_private("Wine");
    if (!plat::section_create(kHeapBase, size)) {
        if (mode == "1") {
            NXLOG_E(kTag, "heap_create: section of %llu MiB at %llx failed", static_cast<unsigned long long>(size >> 20),
                    static_cast<unsigned long long>(kHeapBase));
            return false;
        }
        NXLOG_W(kTag, "heap_create: section of %llu MiB at %llx failed: private memory instead (no alias views)",
                static_cast<unsigned long long>(size >> 20), static_cast<unsigned long long>(kHeapBase));
        return make_private("section_create failed");
    }
    init_heap_tables(size);
    NXLOG_I(kTag, "heap: section of %llu MiB, primary view at %llx", static_cast<unsigned long long>(size >> 20),
            static_cast<unsigned long long>(kHeapBase));
    return true;
}

bool heap_exists() {
    std::lock_guard lk(g_heap_mu);
    return g_heap_size != 0;
}

bool heap_has_section() {
    std::lock_guard lk(g_heap_mu);
    return g_heap_size != 0 && plat::section_active();
}

uint64_t heap_reserved() {
    std::lock_guard lk(g_heap_mu);
    return g_heap_size;
}

bool heap_commit(uint64_t offset, uint64_t size) {
    std::lock_guard lk(g_heap_mu);
    if (!g_heap_size) {
        NXLOG_W(kTag, "heap_commit: no heap");
        return false;
    }
    if (size == 0) return true;
    if (offset > g_heap_size || size > g_heap_size - offset) {
        NXLOG_E(kTag, "heap_commit: [%llx, +%llx) is outside the %llu MiB section",
                static_cast<unsigned long long>(offset), static_cast<unsigned long long>(size),
                static_cast<unsigned long long>(g_heap_size >> 20));
        return false;
    }
    const uint64_t start = offset & ~(kPage - 1);
    const uint64_t end = align_up(offset + size, kPage);
    // The guest's grant is recorded first: from here on a first touch commits the page (heap_fault), and the paths that need real
    // pages commit them themselves (heap_touch_locked). The guest view (g_heap_cls = 3, bit set) is the granted range either way.
    // heap_decommit leaves host-committed pages PAGE_NOACCESS (class 1) with their real-commit bit set, and
    // commit_pages_locked skips pages that have that bit: read-write again here, or a regrown page would be
    // class 3 (and readable to queries) while every access to it faults.
    for (uint64_t p = start / kPage; p < end / kPage;) {
        if (!(g_heap_cls[p] == 1 && real_test(p))) {
            ++p;
            continue;
        }
        uint64_t q = p + 1;
        while (q < end / kPage && g_heap_cls[q] == 1 && real_test(q)) ++q;
        if (!plat::protect(kHeapBase + p * kPage, (q - p) * kPage, plat_prot(Prot::RW)))
            NXLOG_E(kTag, "heap_commit: protect [%llx, +%llx) failed", static_cast<unsigned long long>(p * kPage),
                    static_cast<unsigned long long>((q - p) * kPage));
        p = q;
    }
    for (uint64_t p = start / kPage; p < end / kPage; p++) {
        if (!bit_test(p)) {
            bit_set(p);
            g_committed += kPage;
        }
        g_heap_cls[p] = 3;
    }
    if (end > g_guest_hi.load(std::memory_order_relaxed)) g_guest_hi.store(end, std::memory_order_release);
    // Eager part: [memory] heap_commit_mb, so start-up and the first pools never take a fault. 0 = commit everything.
    uint64_t eager_end = end;
    if (g_eager_bytes) eager_end = std::min(end, std::max<uint64_t>(g_eager_bytes, kAllocGranularity));
    if (eager_end > start) {
        const ww::OsWriteScope wws(reinterpret_cast<void*>(kHeapBase + start), eager_end - start);   // MEM_COMMIT makes committed pages read-write again
        if (!commit_pages_locked(start / kPage, eager_end / kPage)) return false;
    }
    g_heap_epoch.fetch_add(1, std::memory_order_seq_cst);
    return true;
}

bool heap_decommit(uint64_t offset, uint64_t size) {
    std::lock_guard lk(g_heap_mu);
    if (!g_heap_size) return false;
    if (size == 0) return true;
    if (offset > g_heap_size || size > g_heap_size - offset) {
        NXLOG_E(kTag, "heap_decommit: [%llx, +%llx) is outside the section", static_cast<unsigned long long>(offset),
                static_cast<unsigned long long>(size));
        return false;
    }
    // VirtualFree(MEM_DECOMMIT) is refused on pages of a section view (ERROR_INVALID_PARAMETER), so on Windows the pages are made
    // PAGE_NOACCESS through the primary view instead: guest accesses fault, the host pages stay charged to the section
    // (as in smo-recomp's SetMemoryHeapSize), and the alias views still show the section's contents.
    const uint64_t start = offset & ~(kPage - 1);
    const uint64_t end = align_up(offset + size, kPage);
    if (end >= g_guest_hi.load(std::memory_order_relaxed)) g_guest_hi.store(start, std::memory_order_release);   // the grant shrinks with the heap
    const ww::OsWriteScope wws(reinterpret_cast<void*>(kHeapBase + start), end - start);
    for (uint64_t p = start / kPage; p < end / kPage;) {
        if (!bit_test(p) || !real_test(p)) {   // never granted, or granted but never committed: already inaccessible
            p++;
            continue;
        }
        uint64_t run = p;
        while (run < end / kPage && bit_test(run)) run++;
        if (!plat::protect(kHeapBase + p * kPage, (run - p) * kPage, plat_prot(Prot::None))) {
            NXLOG_E(kTag, "heap_decommit [%llx, +%llx): protect failed",
                    static_cast<unsigned long long>(p * kPage), static_cast<unsigned long long>((run - p) * kPage));
            return false;
        }
        for (uint64_t q = p; q < run; q++) {
            bit_clear(q);
            g_committed -= kPage;
            g_heap_cls[q] = 1;
        }
        g_heap_epoch.fetch_add(1, std::memory_order_seq_cst);
        p = run;
    }
    return true;
}

int heap_rw_pages(uint64_t addr, uint64_t size) {
    uint64_t start = 0, end = 0;
    if (!page_span(addr, size, &start, &end)) return 0;
    std::lock_guard lk(g_heap_mu);
    if (!in_heap_view(start, end)) return -1;
    // mprotect (the guard pages the write tracker arms) needs committed pages: commit the granted ones here.
    if (!heap_touch_locked(start, end)) return 0;
    const uint64_t p0 = (start - kHeapBase) / kPage, p1 = (end - kHeapBase) / kPage;
    for (uint64_t q = p0; q < p1; ++q)
        if (g_heap_cls[q] != 3) return 0;
    return 1;
}

uint64_t heap_epoch() { return g_heap_epoch.load(std::memory_order_seq_cst); }

int heap_readable_span(uint64_t addr, uint64_t max_end, uint64_t* end) {
    // Side-effect free (unlike heap_rw_pages, which commits granted pages first): the pages from addr's that are committed on
    // the host and readable to the guest (class 2 read-only or 3 read-write), up to max_end. A granted page a lazy heap has
    // not committed yet counts as not readable, as VirtualQuery would answer.
    const uint64_t page = addr & ~(kPage - 1);
    std::lock_guard lk(g_heap_mu);
    if (!in_heap_view(page, page + kPage)) return -1;
    const uint64_t limit = std::min<uint64_t>(max_end, kHeapBase + g_heap_size);
    uint64_t q = (page - kHeapBase) / kPage;
    const uint64_t q_end = (align_up(limit, kPage) - kHeapBase) / kPage;
    const auto readable = [](uint64_t i) { return g_heap_cls[i] >= 2 && real_test(i); };
    if (q >= q_end || !readable(q)) return 0;
    while (q < q_end && readable(q)) ++q;
    *end = std::min<uint64_t>(kHeapBase + q * kPage, limit);
    return 1;
}

uint64_t heap_committed() {   // what the host is charged, not what the guest was granted
    return g_real_bytes.load(std::memory_order_relaxed);
}

uint64_t heap_granted() {     // the guest's SetHeapSize value
    return g_guest_hi.load(std::memory_order_acquire);
}

uint64_t heap_alias(uint64_t offset, uint64_t size, uint64_t at, Prot p) {
    release_alias_guard();
    std::lock_guard lk(g_heap_mu);
    if (!g_heap_size || !plat::section_active()) {
        NXLOG_W(kTag, "heap_alias: %s", g_heap_size ? "the heap is private memory (no section): no alias views" : "no heap");
        return 0;
    }
    if (size == 0 || offset % kAllocGranularity || size % kAllocGranularity || offset > g_heap_size ||
        size > g_heap_size - offset) {
        NXLOG_W(kTag, "heap_alias: [%llx, +%llx) must be 64 KiB multiples inside the section",
                static_cast<unsigned long long>(offset), static_cast<unsigned long long>(size));
        return 0;
    }
    if (at % kAllocGranularity) {
        NXLOG_W(kTag, "heap_alias: target %llx is not 64 KiB aligned", static_cast<unsigned long long>(at));
        return 0;
    }
    // A view of a granted page that is not committed yet would read zeros the guest never wrote: commit first (lazy commit).
    if (!heap_touch_locked(kHeapBase + offset, kHeapBase + offset + size)) return 0;
    const plat::Prot prot = (p == Prot::R) ? plat::Prot::R : plat::Prot::RW;

    ww::ban_section(offset, size);   // before the view exists: writes through it would not fault in the primary view
    if (at != 0) {
        if (!plat::alias_map(at, offset, size)) {
            NXLOG_E(kTag, "heap_alias at %llx (section %llx, +%llx): map failed",
                    static_cast<unsigned long long>(at), static_cast<unsigned long long>(offset),
                    static_cast<unsigned long long>(size));
            return 0;
        }
        if (prot == plat::Prot::R && !plat::protect(at, size, plat::Prot::R)) {
            plat::alias_unmap(at, size);
            NXLOG_E(kTag, "heap_alias at %llx: read-only protection failed", static_cast<unsigned long long>(at));
            return 0;
        }
        g_aliases.emplace(at, Alias{size, offset});
        g_alias_used[at] = size;
        NXLOG_I(kTag, "heap alias: section %llx (+%llx) at %llx", static_cast<unsigned long long>(offset),
                static_cast<unsigned long long>(size), static_cast<unsigned long long>(at));
        return at;
    }

    uint64_t cand = alias_base();
    for (int tries = 0; tries < kAliasTries; tries++) {
        cand = find_free_alias(cand, size);
        if (!cand) break;
        if (plat::alias_map(cand, offset, size)) {
            if (prot == plat::Prot::R && !plat::protect(cand, size, plat::Prot::R)) {
                plat::alias_unmap(cand, size);
            } else {
                g_aliases.emplace(cand, Alias{size, offset});
                g_alias_used[cand] = size;
                NXLOG_I(kTag, "heap alias: section %llx (+%llx) at %llx", static_cast<unsigned long long>(offset),
                        static_cast<unsigned long long>(size), static_cast<unsigned long long>(cand));
                return cand;
            }
        }
        NXLOG_W(kTag, "heap_alias: %llx is taken: marking it unusable", static_cast<unsigned long long>(cand));
        g_alias_used[cand] = size;  // refused by the kernel: never offer it again
    }
    NXLOG_E(kTag, "heap_alias: no free range for %llx bytes in the alias region", static_cast<unsigned long long>(size));
    return 0;
}

void* heap_private_view(uint64_t offset, uint64_t size) {
    std::lock_guard lk(g_heap_mu);
    if (!plat::section_active() || size == 0 || offset % kAllocGranularity || offset > g_heap_size || size > g_heap_size - offset) return nullptr;
    // The GPU imports through this view, so the pages must exist: commit the granted ones first (lazy commit, HANDOVER 80).
    if (!heap_touch_locked(kHeapBase + offset, kHeapBase + offset + size)) return nullptr;
    void* v = plat::alias_map_anywhere(offset, size);
    if (v) g_private_views[reinterpret_cast<uint64_t>(v)] = size;   // unmap needs the size
    return v;
}

bool heap_private_view_unmap(void* view) {
    if (!view) return false;
    std::lock_guard lk(g_heap_mu);
    auto it = g_private_views.find(reinterpret_cast<uint64_t>(view));
    if (it == g_private_views.end()) return false;
    const bool ok = plat::unmap_anywhere(view, it->second);
    g_private_views.erase(it);
    return ok;
}

bool heap_alias_unmap(uint64_t view_addr) {
    std::lock_guard lk(g_heap_mu);
    auto it = g_aliases.find(view_addr);
    if (it == g_aliases.end()) {
        NXLOG_W(kTag, "heap_alias_unmap: %llx is not an alias view", static_cast<unsigned long long>(view_addr));
        return false;
    }
    if (!plat::alias_unmap(view_addr, it->second.size)) {
        NXLOG_E(kTag, "heap_alias_unmap %llx: unmap failed", static_cast<unsigned long long>(view_addr));
        return false;
    }
    g_alias_used.erase(view_addr);
    g_aliases.erase(it);
    return true;
}

void heap_alias_ranges(std::vector<std::pair<uint64_t, uint64_t>>& out) {
    std::lock_guard lk(g_heap_mu);
    for (const auto& a : g_aliases) out.emplace_back(a.second.offset, a.second.size);
}

size_t heap_alias_count() {
    std::lock_guard lk(g_heap_mu);
    return g_aliases.size();
}

bool heap_offset_of(uint64_t addr, uint64_t* offset) {
    if (!offset) return false;
    std::lock_guard lk(g_heap_mu);
    if (g_heap_size && addr >= kHeapBase && addr - kHeapBase < g_heap_size) {
        *offset = addr - kHeapBase;
        return true;
    }
    auto it = g_aliases.upper_bound(addr);
    if (it == g_aliases.begin()) return false;
    --it;
    if (addr - it->first < it->second.size) {
        *offset = it->second.offset + (addr - it->first);
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------------------------------------------------
// vm map (svcQueryMemory)

uint64_t vm_generation() { return g_vm_gen.load(std::memory_order_acquire); }

void vm_set(uint64_t addr, uint64_t size, uint32_t state, uint32_t perm) {
    if (size == 0 || addr + size < addr) return;
    const uint64_t end = addr + size;
    std::lock_guard lk(g_vm_mu);
    g_vm_gen.fetch_add(1, std::memory_order_acq_rel);
    // Cut every block that overlaps [addr, end); the parts outside the new range stay.
    auto it = g_vm.lower_bound(addr);
    if (it != g_vm.begin()) {
        auto p = std::prev(it);
        if (p->second.addr + p->second.size > addr) it = p;
    }
    while (it != g_vm.end() && it->second.addr < end) {
        VmInfo b = it->second;
        it = g_vm.erase(it);
        if (b.addr < addr) g_vm.emplace(b.addr, VmInfo{b.addr, addr - b.addr, b.state, b.perm});
        if (b.addr + b.size > end) g_vm.emplace(end, VmInfo{end, b.addr + b.size - end, b.state, b.perm});
    }
    if (state != kMemFree) g_vm.emplace(addr, VmInfo{addr, size, state, perm});
}

VmInfo vm_query(uint64_t addr) {
    std::lock_guard lk(g_vm_mu);
    auto it = g_vm.upper_bound(addr);  // first block that starts after addr
    if (it != g_vm.begin()) {
        auto p = std::prev(it);
        if (addr < p->second.addr + p->second.size) return p->second;
        const uint64_t gap_start = p->second.addr + p->second.size;
        const uint64_t gap_end = it == g_vm.end() ? kVmEnd : it->first;
        return VmInfo{gap_start, gap_end - gap_start, kMemFree, 0};
    }
    const uint64_t gap_end = it == g_vm.end() ? kVmEnd : it->first;
    return VmInfo{0, gap_end, kMemFree, 0};
}

}  // namespace nxrt::mem
