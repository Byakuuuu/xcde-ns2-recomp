// SPDX-License-Identifier: GPL-3.0-or-later
// Page write tracking by page protection (include/nxrt/write_watch.h). Four bitmaps per region, one bit per 4 KiB page:
//   prot    the page is read-only because of us (set by arm, cleared by whoever makes it writable again)
//   valid   armed and not written since (the owner's copy of the page is current)
//   written the CPU wrote it since the owner last asked (take_written)
//   ban     never arm (another view of the page exists)
// The fault handler and before_os_write may run on any thread at any time; they only use atomics, page protection changes and the region's
// slim reader/writer lock: whoever makes pages writable holds it shared, arm() and region_destroy() hold it exclusive, so a page's bit
// and its protection change together as seen by everybody else (no page ends up read-only without its bit, or armed and writable). Regions are
// published in a fixed table; a reader counts itself in g_busy while it looks at a region, and region_destroy waits for that count to
// drop after taking the region out of the table.
#include "nxrt/write_watch.h"

#include "../os/host_prims.h"
#include "../os/plat.h"
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <csignal>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>
#include <ucontext.h>
// The Windows protection codes the file speaks; the POSIX page_protect below returns them.
using DWORD = unsigned long;
constexpr DWORD PAGE_NOACCESS = 1, PAGE_READONLY = 2, PAGE_READWRITE = 4, PAGE_EXECUTE_READWRITE = 0x40;
#endif

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

#include <unordered_map>
#include <vector>

#include "nxrt/config.h"
#include "nxrt/ftrace.h"
#include "nxrt/gauge.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"

namespace nxrt::mem::ww {

struct Region {
    uint64_t base = 0;          // address of page 0
    uint64_t npages = 0;
    uint64_t nwords = 0;
    std::unique_ptr<std::atomic<uint64_t>[]> prot, valid, written, ban;
    std::unique_ptr<std::atomic<uint64_t>[]> guard;     // PAGE_NOACCESS because of guard() (a subset of prot)
    int slot = -1;
    os::srwlock_t lock = {};
    std::unique_ptr<std::atomic<uint16_t>[]> releasing;   // per page: releasers that saw it armed and have not finished its protection change (release_page)
    uint64_t armed_lo = UINT64_MAX;   // conservative word range [armed_lo, armed_hi] containing all armed bits (protected by ExclusiveLock)
    uint64_t armed_hi = 0;
    bool vamm = false;
};

struct SharedLock {
    explicit SharedLock(Region* r) : r_(r) { os::srw_sh(&r_->lock); }
    ~SharedLock() { os::srw_sh_done(&r_->lock); }
    Region* r_;
};
struct ExclusiveLock {
    explicit ExclusiveLock(Region* r) : r_(r) { os::srw_ex(&r_->lock); }
    ~ExclusiveLock() { os::srw_ex_done(&r_->lock); }
    Region* r_;
};

namespace {

constexpr const char* kTag = "mem.ww";
constexpr int kSlots = 512;
std::atomic<Region*> g_slots[kSlots];
std::atomic<int> g_hi{0};              // slots [0, g_hi) may be in use
std::atomic<int> g_busy{0};            // fault handlers and os-write calls looking at the table
std::atomic<int> g_live{0};
std::atomic<uint64_t> g_faults{0};
std::atomic<uint64_t> g_waits{0};      // rounds a fault waited for another releaser (statistics, tests)
std::atomic<uint64_t> g_guard_faults{0};   // accesses that hit a guarded page
std::atomic<GuardHandler> g_guard_fn{nullptr};
std::mutex g_mu;                       // create / destroy
#ifdef _WIN32
PVOID g_veh = nullptr;
#else
void* g_veh = nullptr;   // non-null = the SIGSEGV handler is installed
// POSIX: faults arrive as signals; a SA_SIGINFO handler registered once, with an alternate signal stack per thread so a
// stack overflow of a worker thread still reaches it. Registration happens lazily on each thread that touches the heap
// (thread_setup); the handler itself is process-wide.
bool g_installed_sig = false;
thread_local std::unique_ptr<uint8_t[]> g_altstack;   // freed with the thread (sigaltstack can stay installed; it dies with the thread)
thread_local bool g_altstack_up = false;

// POSIX page-protection probes on a /proc/self/maps walk: exact for our own mappings.
struct MapRange { uint64_t start = 0, end = 0; bool r = false, w = false; };
bool maps_at(uint64_t addr, MapRange& out) {
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f) return false;
    char line[512];
    bool found = false;
    while (fgets(line, sizeof line, f)) {
        unsigned long long a = 0, b = 0;
        char perms[8] = {};
        if (sscanf(line, "%llx-%llx %7s", &a, &b, perms) < 3) continue;
        if (addr >= a && addr < b) {
            out.start = a;
            out.end = b;
            out.r = perms[0] == 'r';
            out.w = perms[1] == 'w';
            found = true;
            break;
        }
        if (a > addr) break;
    }
    fclose(f);
    return found;
}
// "Readable but not writable", the state arm() gives a page (mprotect PROT_READ).
bool page_readonly(uint64_t addr) {
    MapRange m;
    return maps_at(addr, m) && m.r && !m.w;
}
bool page_writable(uint64_t addr) {
    MapRange m;
    return maps_at(addr, m) && m.r && m.w;
}
bool page_present(uint64_t addr) {
    MapRange m;
    return maps_at(addr, m) && m.r;
}
// The write-watched no-access state of guard() (PROT_NONE) cannot be told apart from an unmapped hole on /proc/self/maps
// (a PROT_NONE mapping shows as ---p): maps_at carries no explicit "no-access" bit, so guarded_at covers the difference
// through the guard bitmap instead.
void make_writable(uint64_t addr, uint64_t n) {
    const long ps_l = sysconf(_SC_PAGESIZE);
    const uint64_t ps = ps_l > 0 ? static_cast<uint64_t>(ps_l) : 4096;
    void* p = reinterpret_cast<void*>(addr & ~(ps - 1));
    size_t len = static_cast<size_t>(n) + (addr - reinterpret_cast<uint64_t>(p));
    mprotect(p, len, PROT_READ | PROT_WRITE);
}
void make_readonly(uint64_t addr, uint64_t n) {
    const long ps_l = sysconf(_SC_PAGESIZE);
    const uint64_t ps = ps_l > 0 ? static_cast<uint64_t>(ps_l) : 4096;
    void* p = reinterpret_cast<void*>(addr & ~(ps - 1));
    size_t len = static_cast<size_t>(n) + (addr - reinterpret_cast<uint64_t>(p));
    mprotect(p, len, PROT_READ);
}
void make_noaccess(uint64_t addr, uint64_t n) {
    const long ps_l = sysconf(_SC_PAGESIZE);
    const uint64_t ps = ps_l > 0 ? static_cast<uint64_t>(ps_l) : 4096;
    void* p = reinterpret_cast<void*>(addr & ~(ps - 1));
    size_t len = static_cast<size_t>(n) + (addr - reinterpret_cast<uint64_t>(p));
    mprotect(p, len, PROT_NONE);
}
#endif

// Operating-system writes in progress (OsWriteScope): arm() leaves these ranges alone, so a page cannot become read-only between the
// release in before_os_write and the end of the ReadFile that fills it. When every slot is taken, g_os_overflow stops all arming.
constexpr int kOsSlots = 32;
struct OsRange { std::atomic<uint64_t> lo{0}, hi{0}; };
OsRange g_os[kOsSlots];
std::atomic<int> g_os_overflow{0};

bool os_write_overlaps(uint64_t lo, uint64_t hi) {
    if (g_os_overflow.load(std::memory_order_seq_cst)) return true;
    for (OsRange& o : g_os) {
        const uint64_t h = o.hi.load(std::memory_order_seq_cst);
        if (h && o.lo.load(std::memory_order_seq_cst) < hi && lo < h) return true;
    }
    return false;
}

uint64_t bit(uint64_t page) { return uint64_t{1} << (page & 63); }

bool test(const std::atomic<uint64_t>* bm, uint64_t page) { return (bm[page >> 6].load(std::memory_order_acquire) & bit(page)) != 0; }

// Sets or clears the bits of pages [first, first + count) word by word.
void set_bits(std::atomic<uint64_t>* bm, uint64_t first, uint64_t count, bool on) {
    uint64_t p = first;
    const uint64_t end = first + count;
    while (p < end) {
        const uint64_t w = p >> 6;
        const uint64_t lo = p & 63;
        const uint64_t hi = std::min<uint64_t>(64, lo + (end - p));
        const uint64_t mask = (hi - lo == 64) ? ~uint64_t{0} : (((uint64_t{1} << (hi - lo)) - 1) << lo);
        if (on) bm[w].fetch_or(mask, std::memory_order_acq_rel);
        else bm[w].fetch_and(~mask, std::memory_order_acq_rel);
        p += hi - lo;
    }
}

bool all_set(const std::atomic<uint64_t>* bm, uint64_t first, uint64_t count) {
    if (!count) return true;
    const uint64_t end = first + count;
    const uint64_t w0 = first >> 6, w1 = (end - 1) >> 6;
    if (w0 == w1) {
        const uint64_t lo = first & 63;
        const uint64_t mask = (count == 64) ? ~uint64_t{0} : (((uint64_t{1} << count) - 1) << lo);
        return (bm[w0].load(std::memory_order_acquire) & mask) == mask;
    }
    uint64_t p = first;
    while (p < end) {
        const uint64_t w = p >> 6;
        const uint64_t lo = p & 63;
        const uint64_t hi = std::min<uint64_t>(64, lo + (end - p));
        const uint64_t mask = (hi - lo == 64) ? ~uint64_t{0} : (((uint64_t{1} << (hi - lo)) - 1) << lo);
        if ((bm[w].load(std::memory_order_acquire) & mask) != mask) return false;
        p += hi - lo;
    }
    return true;
}

bool any_set(const std::atomic<uint64_t>* bm, uint64_t first, uint64_t count) {
    uint64_t p = first;
    const uint64_t end = first + count;
    while (p < end) {
        const uint64_t w = p >> 6;
        const uint64_t lo = p & 63;
        const uint64_t hi = std::min<uint64_t>(64, lo + (end - p));
        const uint64_t mask = (hi - lo == 64) ? ~uint64_t{0} : (((uint64_t{1} << (hi - lo)) - 1) << lo);
        if (bm[w].load(std::memory_order_acquire) & mask) return true;
        p += hi - lo;
    }
    return false;
}

#ifdef _WIN32
DWORD page_protect(uint64_t addr) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<void*>(addr), &mbi, sizeof mbi) != sizeof mbi) return 0;
    if (mbi.State != MEM_COMMIT) return 0;
    return mbi.Protect;
}
#else
// Three states matter: writable, read-only (armed), absent. Encoded to keep the callers' shape.
DWORD page_protect(uint64_t addr) {
    MapRange m;
    if (!maps_at(addr, m)) return 0;
    if (m.r && m.w) return PAGE_READWRITE;
    if (m.r) return PAGE_READONLY;
    return 0;   // PROT_NONE or unmapped
}
#endif

// One page of a region becomes writable and counts as written. True when the page is ours to handle (the faulting write may retry).
// The caller holds the region's lock shared.
bool release_page(Region* r, uint64_t page) {
    const uint64_t b = bit(page);
    const uint64_t w = page >> 6;
    // Announce the release before the bit goes: whoever finds the bit already clear can then tell "somebody is making this page writable"
    // (the count is up from before the bit went until after the VirtualProtect) from "nobody is": a foreign read-only page.
    std::atomic<uint16_t>& rel = r->releasing[page];
    const bool armed = (r->prot[w].load(std::memory_order_acquire) & b) != 0;
    if (armed) rel.fetch_add(1, std::memory_order_seq_cst);
    const uint64_t old = r->prot[w].fetch_and(~b, std::memory_order_acq_rel);
    r->valid[w].fetch_and(~b, std::memory_order_acq_rel);
    r->written[w].fetch_or(b, std::memory_order_acq_rel);
    const uint64_t addr = r->base + page * kPage;
    if (r->vamm) {   // write-watched pages are never read-only: nothing to undo
        if (armed) rel.fetch_sub(1, std::memory_order_seq_cst);
        return (old & b) != 0;
    }
    if (old & b) {
        bool ok = true;
#ifdef _WIN32
        DWORD was = 0;
        if (!VirtualProtect(reinterpret_cast<void*>(addr), kPage, PAGE_READWRITE, &was)) {
            ok = false;
        } else if ((was & 0xff) != PAGE_READONLY) {    // somebody else set this protection: give it back and let the fault through
            DWORD tmp = 0;
            VirtualProtect(reinterpret_cast<void*>(addr), kPage, was, &tmp);
            ok = false;
        }
#else
        // POSIX mprotect cannot report what the old protection was and who set it; the MapRange check below stands in for
        // the "somebody else made it read-only" test of the Windows path.
        if (!page_readonly(addr)) ok = false;
        else make_writable(addr, kPage);
#endif
        rel.fetch_sub(1, std::memory_order_seq_cst);
        return ok;
    }
    if (armed) rel.fetch_sub(1, std::memory_order_seq_cst);   // lost the race for the bit: not a releaser (and must not make others wait for it)
    // Not armed (any more): another releaser (also holding the lock shared) may be making it writable right now. Wait for it only while
    // such a release is in progress; with none, a read-only page is somebody else's and the fault goes on at once. The count is read before
    // the protection: a releaser that cleared the bit before our fetch_and has counted itself in before that, so a zero count means every
    // such release has finished and its effect is visible in the protection we read next.
    // The wait has no round limit: a releaser that is counted in will finish (it only has its VirtualProtect left), but it may be descheduled
    // for a long time on a busy machine, and giving up early would pass a fault on that is ours (seen as an unhandled access violation).
    for (int i = 0;; ++i) {
        const uint16_t busy = rel.load(std::memory_order_seq_cst);
        const DWORD pr = page_protect(addr) & 0xff;
        if (pr == PAGE_READWRITE || pr == PAGE_EXECUTE_READWRITE) return true;
        if (pr != PAGE_READONLY || busy == 0) return false;
        g_waits.fetch_add(1, std::memory_order_relaxed);
        if (i < 50) plat::cpu_relax();
        else if (i < 1000) os::host_sleep_us(100);
        else os::host_sleep_ms(1);
    }
}

// [diag] ww_stats (env NXRT_DIAG_WW_STATS=1): faults per region and per 64 KiB block, the 10 busiest blocks logged every 10 s.
std::mutex g_fs_lock;
std::map<std::pair<uint64_t, uint64_t>, uint64_t> g_fs_blocks;   // (region base, 64 KiB block address) -> faults
std::unordered_map<uint64_t, uint64_t> g_fs_regions;     // region base -> faults
uint64_t g_fs_since = 0;
void fault_stat(const Region* r, uint64_t addr) {
    static const bool on = config_get_bool("diag", "ww_stats", false);
    if (!on) return;
    std::lock_guard<std::mutex> lk(g_fs_lock);
    g_fs_blocks[{r->base, addr & ~0xffffull}]++;
    g_fs_regions[r->base]++;
    const uint64_t now = os::host_tick_ms();
    if (!g_fs_since) g_fs_since = now;
    if (now - g_fs_since < 10000) return;
    const double secs = static_cast<double>(now - g_fs_since) / 1000.0;
    std::vector<std::pair<std::pair<uint64_t, uint64_t>, uint64_t>> v(g_fs_blocks.begin(), g_fs_blocks.end());
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    for (const auto& [base, n] : g_fs_regions) NXLOG_I("ww", "faults over %.1f s: region %llx: %.0f/s", secs, static_cast<unsigned long long>(base), n / secs);
    for (size_t i = 0; i < v.size() && i < 10; ++i)
        NXLOG_I("ww", "  region %llx block %llx: %.0f faults/s", static_cast<unsigned long long>(v[i].first.first), static_cast<unsigned long long>(v[i].first.second),
                v[i].second / secs);
    g_fs_blocks.clear();
    g_fs_regions.clear();
    g_fs_since = now;
}

// The guarded pages among [first, first + count) become read-only (armed) again. The caller holds the region's lock exclusive.
void unguard_locked(Region* r, uint64_t first, uint64_t count) {
    for (uint64_t p = first; p < first + count;) {
        if (!test(r->guard.get(), p)) { ++p; continue; }
        uint64_t q = p;
        while (q < first + count && test(r->guard.get(), q)) ++q;
        // protection first, then the bit: a fault that finds the bit clear must find the page accessible (the read path takes no lock)
#ifdef _WIN32
        DWORD was = 0;
        VirtualProtect(reinterpret_cast<void*>(r->base + p * kPage), static_cast<SIZE_T>((q - p) * kPage), PAGE_READONLY, &was);
#else
        make_readonly(r->base + p * kPage, (q - p) * kPage);
#endif
        set_bits(r->guard.get(), p, q - p, false);
        p = q;
    }
}

bool guarded_at(uint64_t addr) {
    bool any = false;
    g_busy.fetch_add(1, std::memory_order_seq_cst);
    const int hi = g_hi.load(std::memory_order_seq_cst);
    for (int i = 0; i < hi && !any; ++i) {
        Region* r = g_slots[i].load(std::memory_order_seq_cst);
        if (!r || addr < r->base || addr >= r->base + r->npages * kPage) continue;
        any = test(r->guard.get(), (addr - r->base) / kPage);
    }
    g_busy.fetch_sub(1, std::memory_order_seq_cst);
    return any;
}

void drop_guard(uint64_t addr, uint64_t size);   // below

#ifdef _WIN32
LONG CALLBACK on_fault(EXCEPTION_POINTERS* ep) {
    if (!ep || !ep->ExceptionRecord) return EXCEPTION_CONTINUE_SEARCH;
    const EXCEPTION_RECORD* rec = ep->ExceptionRecord;
    if (rec->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || rec->NumberParameters < 2) return EXCEPTION_CONTINUE_SEARCH;
    const ULONG_PTR kind = rec->ExceptionInformation[0];     // 0 read, 1 write, 8 execute
    if (kind != 0 && kind != 1) return EXCEPTION_CONTINUE_SEARCH;
    if (g_live.load(std::memory_order_acquire) == 0) return EXCEPTION_CONTINUE_SEARCH;
    const uint64_t addr = static_cast<uint64_t>(rec->ExceptionInformation[1]);
    nxrt::HitchTimer ht(nxrt::kHpFaults);      // the hitch line: time in this handler (a wait for arm's exclusive lock included)
    // A guarded page (read or write): the owner makes it current first (outside every lock: it may wait for the GPU). A write then faults
    // again on the read-only page and is tracked as usual.
    if (guarded_at(addr)) {
        g_guard_faults.fetch_add(1, std::memory_order_relaxed);
        if (GuardHandler fn = g_guard_fn.load(std::memory_order_acquire)) fn(addr & ~(kPage - 1));
        drop_guard(addr & ~(kPage - 1), kPage);   // still guarded (no handler, or it found nothing): read-only again, as it is
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (kind != 1) {
        // a guard dropped by another thread since the access: the page is readable again, let the read retry
        const DWORD pr = page_protect(addr) & 0xff;
        if (pr == PAGE_READONLY || pr == PAGE_READWRITE || pr == PAGE_EXECUTE_READ || pr == PAGE_EXECUTE_READWRITE) {
            bool in_region = false;
            const int hi0 = g_hi.load(std::memory_order_seq_cst);
            for (int i = 0; i < hi0 && !in_region; ++i) {
                Region* r = g_slots[i].load(std::memory_order_seq_cst);
                in_region = r && addr >= r->base && addr < r->base + r->npages * kPage;
            }
            if (in_region) return EXCEPTION_CONTINUE_EXECUTION;
        }
        if (pr == PAGE_NOACCESS && guarded_at(addr)) {    // dropped and guarded again since the check above
            g_guard_faults.fetch_add(1, std::memory_order_relaxed);
            if (GuardHandler fn = g_guard_fn.load(std::memory_order_acquire)) fn(addr & ~(kPage - 1));
            drop_guard(addr & ~(kPage - 1), kPage);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }
    bool ours = false, guarded_now = false;
    g_busy.fetch_add(1, std::memory_order_seq_cst);
    const int hi = g_hi.load(std::memory_order_seq_cst);
    // Pass 0 releases the page in the regions that armed it (usually one). Only when none did (another thread released it meanwhile) does
    // pass 1 ask release_page's slow path in every region: a VirtualQuery over the heap view (milliseconds), which the whole-heap texture
    // region paid for every fault on a pool copy's page, under its shared lock (notes/pacing.md).
    for (int pass = 0; pass < 2 && !ours && !guarded_now; ++pass) {
        for (int i = 0; i < hi; ++i) {
            Region* r = g_slots[i].load(std::memory_order_seq_cst);
            if (!r || addr < r->base || addr >= r->base + r->npages * kPage) continue;
            SharedLock lk(r);
            const uint64_t pg = (addr - r->base) / kPage;
            // guard() (exclusive lock) may have guarded the page since guarded_at above: under the shared lock the bit is final. Releasing a
            // guarded page cleared its armed bit and left it no-access with nobody to claim the fault (a crash in Dagsion, notes/pacing.md).
            if (test(r->guard.get(), pg)) { guarded_now = true; continue; }
            if (pass == 0 && !test(r->prot.get(), pg)) continue;
            const bool mine = release_page(r, pg);
            if (mine) fault_stat(r, addr);
            ours |= mine;
        }
    }
    if (guarded_now) {     // the guard fault as above; the write then faults again on the armed page and is released as usual
        g_busy.fetch_sub(1, std::memory_order_seq_cst);
        g_guard_faults.fetch_add(1, std::memory_order_relaxed);
        if (GuardHandler fn = g_guard_fn.load(std::memory_order_acquire)) fn(addr & ~(kPage - 1));
        drop_guard(addr & ~(kPage - 1), kPage);
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (!ours) {   // a write fault in a tracked region that no region claims: what each one holds for the page (the crash report follows)
        const DWORD pr = page_protect(addr);
        for (int i = 0; i < hi; ++i) {
            Region* r = g_slots[i].load(std::memory_order_seq_cst);
            if (!r || addr < r->base || addr >= r->base + r->npages * kPage) continue;
            const uint64_t pg = (addr - r->base) / kPage;
            NXLOG_E(kTag, "unclaimed write fault at %llx (protection %lx): region %llx (+%llu pages) prot %d valid %d guard %d ban %d releasing %d",
                    static_cast<unsigned long long>(addr), static_cast<unsigned long>(pr), static_cast<unsigned long long>(r->base),
                    static_cast<unsigned long long>(r->npages), test(r->prot.get(), pg), test(r->valid.get(), pg), test(r->guard.get(), pg),
                    test(r->ban.get(), pg), static_cast<int>(r->releasing[pg].load()));
        }
    }
    g_busy.fetch_sub(1, std::memory_order_seq_cst);
    if (!ours) return EXCEPTION_CONTINUE_SEARCH;
    g_faults.fetch_add(1, std::memory_order_relaxed);
    return EXCEPTION_CONTINUE_EXECUTION;
}

#else   // POSIX: a SIGSEGV handler with the same logic. Signal-safety: it touches atomics, mprotect and the log only.
void fault_body(uint64_t addr, uint64_t fault_ip, bool is_write);

void on_fault_sig(int sig, siginfo_t* si, void* ucv) {
    if (sig != SIGSEGV || !si) return;
    ucontext_t* uc = static_cast<ucontext_t*>(ucv);
    const uint64_t addr = reinterpret_cast<uint64_t>(si->si_addr);
    // si_code SEGV_MAPERR = the page is not mapped at all, SEGV_ACCERR = mapped but the access is not allowed. Only a
    // permission fault on a mapped page can be ours (a write fault on an armed page, or a guard).
    if (si->si_code != SEGV_ACCERR) return;
    if (g_live.load(std::memory_order_acquire) == 0) return;
    const uint64_t ip = static_cast<uint64_t>(uc->uc_mcontext.gregs[REG_RIP]);
    // The faulting instruction's access kind: without the decode, a permission fault is treated as a write when the
    // page is read-only and as a read otherwise (the error code bit would be exact: uc->uc_mcontext.gregs[REG_ERR] & 2).
    const bool is_write = (uc->uc_mcontext.gregs[REG_ERR] & 2) != 0;
    fault_body(addr, ip, is_write);
    // Resumed by returning: the instruction re-executes on the (now writable) page. When fault_body did not claim the
    // fault it restores the default handler so the next identical fault kills the process instead of looping.
}

void fault_body(uint64_t addr, uint64_t fault_ip, bool is_write) {
    nxrt::HitchTimer ht(nxrt::kHpFaults);      // the hitch line: time in this handler (a wait for arm's exclusive lock included)
    // A guarded page (read or write): the owner makes it current first (outside every lock: it may wait for the GPU). A write then faults
    // again on the read-only page and is tracked as usual.
    if (guarded_at(addr)) {
        g_guard_faults.fetch_add(1, std::memory_order_relaxed);
        if (GuardHandler fn = g_guard_fn.load(std::memory_order_acquire)) fn(addr & ~(kPage - 1));
        drop_guard(addr & ~(kPage - 1), kPage);   // still guarded (no handler, or it found nothing): read-only again, as it is
        return;
    }
    if (!is_write) {
        // a guard dropped by another thread since the access: the page is readable again, let the read retry
        MapRange m;
        if (maps_at(addr, m) && m.r) {
            bool in_region = false;
            const int hi0 = g_hi.load(std::memory_order_seq_cst);
            for (int i = 0; i < hi0 && !in_region; ++i) {
                Region* r = g_slots[i].load(std::memory_order_seq_cst);
                in_region = r && addr >= r->base && addr < r->base + r->npages * kPage;
            }
            if (in_region) return;
        }
        return;   // not claimed: the handler returns without touching si_addr, the process dies on the retry
    }
    bool ours = false, guarded_now = false;
    g_busy.fetch_add(1, std::memory_order_seq_cst);
    const int hi = g_hi.load(std::memory_order_seq_cst);
    // Pass 0 releases the page in the regions that armed it (usually one). Only when none did (another thread released it meanwhile) does
    // pass 1 ask release_page's slow path in every region.
    for (int pass = 0; pass < 2 && !ours && !guarded_now; ++pass) {
        for (int i = 0; i < hi; ++i) {
            Region* r = g_slots[i].load(std::memory_order_seq_cst);
            if (!r || addr < r->base || addr >= r->base + r->npages * kPage) continue;
            SharedLock lk(r);
            const uint64_t pg = (addr - r->base) / kPage;
            if (test(r->guard.get(), pg)) { guarded_now = true; continue; }
            if (pass == 0 && !test(r->prot.get(), pg)) continue;
            const bool mine = release_page(r, pg);
            if (mine) fault_stat(r, addr);
            ours |= mine;
        }
    }
    if (guarded_now) {     // the guard fault as above; the write then faults again on the armed page and is released as usual
        g_busy.fetch_sub(1, std::memory_order_seq_cst);
        g_guard_faults.fetch_add(1, std::memory_order_relaxed);
        if (GuardHandler fn = g_guard_fn.load(std::memory_order_acquire)) fn(addr & ~(kPage - 1));
        drop_guard(addr & ~(kPage - 1), kPage);
        return;
    }
    if (!ours) {   // a write fault in a tracked region that no region claims: what each one holds for the page (the crash report follows)
        const DWORD pr = page_protect(addr);
        for (int i = 0; i < hi; ++i) {
            Region* r = g_slots[i].load(std::memory_order_seq_cst);
            if (!r || addr < r->base || addr >= r->base + r->npages * kPage) continue;
            const uint64_t pg = (addr - r->base) / kPage;
            NXLOG_E(kTag, "unclaimed write fault at %llx (protection %lx): region %llx (+%llu pages) prot %d valid %d guard %d ban %d releasing %d",
                    static_cast<unsigned long long>(addr), static_cast<unsigned long>(pr), static_cast<unsigned long long>(r->base),
                    static_cast<unsigned long long>(r->npages), test(r->prot.get(), pg), test(r->valid.get(), pg), test(r->guard.get(), pg),
                    test(r->ban.get(), pg), static_cast<int>(r->releasing[pg].load()));
        }
    }
    g_busy.fetch_sub(1, std::memory_order_seq_cst);
    if (!ours) {
        // Not ours: make sure the next fault is fatal instead of looping forever.
        struct sigaction sa{};
        sa.sa_handler = SIG_DFL;
        sigaction(SIGSEGV, &sa, nullptr);
        return;
    }
    g_faults.fetch_add(1, std::memory_order_relaxed);
}
#endif

// Calls fn(region, first page, count) for the part of [addr, addr + size) inside every published region.
template <class Fn>
void for_regions(uint64_t addr, uint64_t size, Fn&& fn) {
    if (g_live.load(std::memory_order_acquire) == 0 || size == 0) return;
    g_busy.fetch_add(1, std::memory_order_seq_cst);
    const int hi = g_hi.load(std::memory_order_seq_cst);
    for (int i = 0; i < hi; ++i) {
        Region* r = g_slots[i].load(std::memory_order_seq_cst);
        if (!r) continue;
        const uint64_t lo = std::max(addr, r->base), end = std::min(addr + size, r->base + r->npages * kPage);
        if (lo >= end) continue;
        const uint64_t first = (lo - r->base) / kPage, last = (end - 1 - r->base) / kPage;
        SharedLock lk(r);
        fn(r, first, last - first + 1);
    }
    g_busy.fetch_sub(1, std::memory_order_seq_cst);
}

void drop_guard(uint64_t addr, uint64_t size) {
    if (g_live.load(std::memory_order_acquire) == 0 || size == 0) return;
    g_busy.fetch_add(1, std::memory_order_seq_cst);
    const int hi = g_hi.load(std::memory_order_seq_cst);
    for (int i = 0; i < hi; ++i) {
        Region* r = g_slots[i].load(std::memory_order_seq_cst);
        if (!r) continue;
        const uint64_t lo = std::max(addr, r->base), end = std::min(addr + size, r->base + r->npages * kPage);
        if (lo >= end) continue;
        const uint64_t first = (lo - r->base) / kPage, last = (end - 1 - r->base) / kPage;
        if (!any_set(r->guard.get(), first, last - first + 1)) continue;
        ExclusiveLock lk(r);
        unguard_locked(r, first, last - first + 1);
    }
    g_busy.fetch_sub(1, std::memory_order_seq_cst);
}

struct Gauges {
    Gauges() {
        nxrt::gauge_register("mem.ww.faults", [] { return static_cast<int64_t>(g_faults.load(std::memory_order_relaxed)); });
        nxrt::gauge_register("mem.ww.regions", [] { return static_cast<int64_t>(g_live.load(std::memory_order_relaxed)); });
    }
    ~Gauges() {
        nxrt::gauge_unregister("mem.ww.faults");
        nxrt::gauge_unregister("mem.ww.regions");
    }
};
Gauges g_gauges;

constexpr uint64_t kGranuleBytes = 64ull << 10;
// VAMM regions (r->vamm): the pages the CPU wrote since their arm, from the write-watch record of each 64 KiB reservation that holds an
// armed page (GetWriteWatch with reset on Windows, the soft-dirty bit of /proc/self/pagemap on Linux). They lose their armed and valid
// bits and count as written, like a write fault elsewhere. Owner.
std::atomic<uint64_t> g_ww_polls{0}, g_ww_poll_us{0}, g_ww_poll_hits{0};

#ifdef _WIN32
void poll_write_watch(Region* r) {
    NXFT_MIN("ww.poll", 1000000);
    const auto t0 = std::chrono::steady_clock::now();
    static thread_local std::vector<PVOID> addrs(4096);
    ExclusiveLock lk(r);
    uint64_t local_polls = 0, local_hits = 0;
    auto drop = [&](uint64_t pg) {
        if (pg >= r->npages || !test(r->prot.get(), pg)) return;
        const uint64_t b = bit(pg);
        r->prot[pg >> 6].fetch_and(~b, std::memory_order_acq_rel);
        r->valid[pg >> 6].fetch_and(~b, std::memory_order_acq_rel);
        r->written[pg >> 6].fetch_or(b, std::memory_order_acq_rel);
        ++local_hits;
    };
    if (r->armed_lo > r->armed_hi || r->nwords == 0) return;
    uint64_t w_first = r->armed_lo;
    const uint64_t w_cap = std::min(r->armed_hi, r->nwords - 1);
    while (w_first <= w_cap && !r->prot[w_first].load(std::memory_order_relaxed)) ++w_first;
    if (w_first > w_cap) {
        r->armed_lo = UINT64_MAX;
        r->armed_hi = 0;
        return;
    }
    uint64_t w_last = w_cap;
    while (w_last > w_first && !r->prot[w_last].load(std::memory_order_relaxed)) --w_last;
    r->armed_lo = w_first;
    r->armed_hi = w_last;

    bool span_done = false;
    {
        // Coalesce armed words across gaps <= 1 word (256 KiB) so GetWriteWatch skips dead holes between armed slices.
        constexpr uint64_t kMaxGapWords = 1;
        bool span_ok = true;
        for (uint64_t w0 = w_first; w0 <= w_last && span_ok;) {
            const uint64_t first_bits = r->prot[w0].load(std::memory_order_acquire);
            if (!first_bits) { ++w0; continue; }
            uint64_t w1 = w0;
            uint64_t last_bits = first_bits;
            uint64_t gap = 0;
            for (uint64_t w = w0 + 1; w <= w_last; ++w) {
                const uint64_t nb = r->prot[w].load(std::memory_order_acquire);
                if (nb) { w1 = w; last_bits = nb; gap = 0; }
                else if (++gap > kMaxGapWords) break;
            }
            const uint64_t p_lo = w0 * 64 + static_cast<uint64_t>(std::countr_zero(first_bits));
            const uint64_t p_hi = std::min<uint64_t>(r->npages, w1 * 64 + (64 - static_cast<uint64_t>(std::countl_zero(last_bits))));
            uint64_t span_lo = r->base + p_lo * kPage;
            const uint64_t span_hi = r->base + p_hi * kPage;
            while (span_lo < span_hi) {
                ULONG_PTR count = addrs.size();
                DWORD gran = 0;
                ++local_polls;
                if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, reinterpret_cast<void*>(span_lo), static_cast<SIZE_T>(span_hi - span_lo),
                                  addrs.data(), &count, &gran) != 0) {
                    span_ok = false;
                    break;
                }
                for (ULONG_PTR i = 0; i < count; ++i) drop((reinterpret_cast<uint64_t>(addrs[i]) - r->base) / kPage);
                if (count < addrs.size()) break;
                const uint64_t last_addr = reinterpret_cast<uint64_t>(addrs[count - 1]);
                span_lo = (last_addr >= span_lo && last_addr + kPage <= span_hi) ? (last_addr + kPage) : span_hi;
            }
            w0 = w1 + 1;
        }
        if (span_ok) span_done = true;
    }
    if (!span_done) {
        const uint64_t gpages = kGranuleBytes / kPage;
        for (uint64_t w = w_first; w <= w_last; ++w) {
            const uint64_t armed = r->prot[w].load(std::memory_order_acquire);
            if (!armed) continue;
            for (uint64_t q = 0; q < 64; q += gpages) {
                if (!((armed >> q) & ((uint64_t{1} << gpages) - 1))) continue;
                const uint64_t first = w * 64 + q;
                const uint64_t addr = r->base + first * kPage;
                ULONG_PTR count = 16;
                DWORD gran = 0;
                ++local_polls;
                const bool ok = GetWriteWatch(WRITE_WATCH_FLAG_RESET, reinterpret_cast<void*>(addr), static_cast<SIZE_T>(kGranuleBytes), addrs.data(), &count, &gran) == 0;
                if (!ok) {   // the reservation is gone (unmapped) or not write-watched: every armed page of it counts as written
                    for (uint64_t i = 0; i < gpages; ++i) drop(first + i);
                    continue;
                }
                for (ULONG_PTR i = 0; i < count; ++i) drop((reinterpret_cast<uint64_t>(addrs[i]) - r->base) / kPage);
            }
        }
    }
    if (local_polls) g_ww_polls.fetch_add(local_polls, std::memory_order_relaxed);
    if (local_hits) g_ww_poll_hits.fetch_add(local_hits, std::memory_order_relaxed);
    g_ww_poll_us.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count()),
                           std::memory_order_relaxed);
    static std::atomic<uint64_t> last_ms{0};
    const uint64_t now = GetTickCount64();
    uint64_t l = last_ms.load();
    if (now - l >= 10000 && last_ms.compare_exchange_strong(l, now))
        NXLOG_I(kTag, "vamm write watch, last 10 s: %llu reservations polled in %.1f ms, %llu written pages found",
                (unsigned long long)g_ww_polls.exchange(0), g_ww_poll_us.exchange(0) / 1000.0, (unsigned long long)g_ww_poll_hits.exchange(0));
}
#else
// POSIX VAMM poll: the kernel marks each written page soft-dirty in its page table entry; clearing the bit (the reset)
// is a write of "4" to /proc/self/clear_refs. The pagemap read maps virtual page -> PFN, entry bit 55 = soft-dirty.
struct SoftDirty {
    int pagemap = -1;
    int clear = -1;
    ~SoftDirty() {
        if (pagemap >= 0) close(pagemap);
        if (clear >= 0) close(clear);
    }
};
SoftDirty& sd() {
    static SoftDirty s;
    if (s.pagemap < 0) s.pagemap = open("/proc/self/pagemap", O_RDONLY);
    if (s.clear < 0) s.clear = open("/proc/self/clear_refs", O_WRONLY);
    return s;
}
// Drops the soft-dirty bit of every present page in [lo, hi). Cheap enough at our poll rate (one write, no page walk).
void clear_soft_dirty() {
    const char four = '4';
    if (sd().clear >= 0) { lseek(sd().clear, 0, SEEK_SET); (void)::write(sd().clear, &four, 1); }
}
// Reads the soft-dirty bits of [lo, hi) page-aligned into out (true where the page was written since the last clear).
bool read_soft_dirty(uint64_t lo, uint64_t hi, std::vector<bool>& out) {
    if (sd().pagemap < 0) return false;
    static const uint64_t ps = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
    const uint64_t a = lo & ~(ps - 1);
    const size_t n = static_cast<size_t>((hi - a + ps - 1) / ps);
    out.assign(n, false);
    std::vector<uint64_t> ent(n, 0);
    if (pread(sd().pagemap, ent.data(), n * sizeof(uint64_t), static_cast<off_t>((a / ps) * sizeof(uint64_t))) != static_cast<ssize_t>(n * sizeof(uint64_t)))
        return false;
    for (size_t i = 0; i < n; ++i) {
        if (!(ent[i] & (1ull << 63))) continue;   // page not present
        out[i] = (ent[i] & (1ull << 55)) != 0;    // bit 55: soft-dirty
    }
    return true;
}

void poll_write_watch(Region* r) {
    NXFT_MIN("ww.poll", 1000000);
    const auto t0 = std::chrono::steady_clock::now();
    static thread_local std::vector<bool> dirty;
    ExclusiveLock lk(r);
    uint64_t local_polls = 0, local_hits = 0;
    auto drop = [&](uint64_t pg) {
        if (pg >= r->npages || !test(r->prot.get(), pg)) return;
        const uint64_t b = bit(pg);
        r->prot[pg >> 6].fetch_and(~b, std::memory_order_acq_rel);
        r->valid[pg >> 6].fetch_and(~b, std::memory_order_acq_rel);
        r->written[pg >> 6].fetch_or(b, std::memory_order_acq_rel);
        ++local_hits;
    };
    if (r->armed_lo > r->armed_hi || r->nwords == 0) return;
    uint64_t w_first = r->armed_lo;
    const uint64_t w_cap = std::min(r->armed_hi, r->nwords - 1);
    while (w_first <= w_cap && !r->prot[w_first].load(std::memory_order_relaxed)) ++w_first;
    if (w_first > w_cap) {
        r->armed_lo = UINT64_MAX;
        r->armed_hi = 0;
        return;
    }
    uint64_t w_last = w_cap;
    while (w_last > w_first && !r->prot[w_last].load(std::memory_order_relaxed)) --w_last;
    r->armed_lo = w_first;
    r->armed_hi = w_last;

    // One read per armed slice: clear the bits first, then see which stayed set is not possible backwards — instead the
    // clear happens at the START of each poll: bits set now are writes since the previous clear (exactly GetWriteWatch
    // with reset when reset is folded into the next query). Order: read the dirty pages of the armed span, then clear.
    ++local_polls;
    const uint64_t span_lo = r->base + w_first * 64 * kPage;
    const uint64_t span_hi = std::min(r->base + r->npages * kPage, r->base + (w_last * 64 + 64) * kPage);
    if (read_soft_dirty(span_lo, span_hi, dirty)) {
        static const uint64_t ps = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
        const uint64_t pages_per = ps / kPage;
        for (size_t i = 0; i < dirty.size(); ++i) {
            if (!dirty[i]) continue;
            for (uint64_t k = 0; k < pages_per; ++k)
                drop((span_lo + i * ps) / kPage + k - r->base / kPage);
        }
    } else {
        // no pagemap (kernel without soft-dirty): every armed page counts as written, the old way
        for (uint64_t pg = w_first * 64; pg <= w_last * 64 + 63 && pg < r->npages; ++pg)
            if (test(r->prot.get(), pg)) drop(pg);
    }
    clear_soft_dirty();

    if (local_polls) g_ww_polls.fetch_add(local_polls, std::memory_order_relaxed);
    if (local_hits) g_ww_poll_hits.fetch_add(local_hits, std::memory_order_relaxed);
    g_ww_poll_us.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count()),
                           std::memory_order_relaxed);
    static std::atomic<uint64_t> last_ms{0};
    const uint64_t now = os::host_tick_ms();
    uint64_t l = last_ms.load();
    if (now - l >= 10000 && last_ms.compare_exchange_strong(l, now))
        NXLOG_I(kTag, "vamm write watch, last 10 s: %llu reservations polled in %.1f ms, %llu written pages found",
                (unsigned long long)g_ww_polls.exchange(0), g_ww_poll_us.exchange(0) / 1000.0, (unsigned long long)g_ww_poll_hits.exchange(0));
}
#endif

// [memory] vamm_write_watch (default on): regions may also lie in the alias window [kAliasBase, +kAliasSize), where MapPhysicalMemory
// commits private pages (the nn::os VAMM: XC2 NS2's big vertex/index pools). arm() takes only private pages there (MEM_PRIVATE: a
// MapSharedMemory / MapTransferMemory view of the heap section in the same window is another view of heap pages and never armed), and
// svc_memory.cpp forgets the pages of every Map/UnmapPhysicalMemory before it changes them.
bool vamm_watch_on() {
    static const bool on = config_get_bool("memory", "vamm_write_watch", true);
    return on;
}
bool in_alias_window(uint64_t start, uint64_t end) {
    const uint64_t ab = alias_base();
    return start >= ab && end <= ab + kAliasSize && start < end;
}

}  // namespace

// Per-thread alternate signal stack so a fault deep in a worker's own stack still reaches on_fault_sig.
void thread_setup();

#ifndef _WIN32
// Per-thread alternate signal stack so a fault deep in a worker's own stack still reaches on_fault_sig.
void thread_setup() {
    if (g_altstack_up) return;
    g_altstack.reset(new uint8_t[SIGSTKSZ * 4]);
    stack_t ss{};
    ss.ss_sp = g_altstack.get();
    ss.ss_size = SIGSTKSZ * 4;
    ss.ss_flags = 0;
    sigaltstack(&ss, nullptr);
    g_altstack_up = true;
}
#endif

Region* region_create(uint64_t addr, uint64_t size) {
    if (!size) return nullptr;
    const uint64_t start = addr & ~(kPage - 1), end = (addr + size + kPage - 1) & ~(kPage - 1);
    const bool vamm = vamm_watch_on() && in_alias_window(start, end);
    if (!vamm && (!heap_exists() || start < kHeapBase || end > kHeapBase + heap_reserved())) return nullptr;
    auto r = std::make_unique<Region>();
    r->vamm = vamm;
    r->base = start;
    r->npages = (end - start) / kPage;
    r->nwords = (r->npages + 63) / 64;
    for (auto* bm : {&r->prot, &r->valid, &r->written, &r->ban, &r->guard}) {
        bm->reset(new std::atomic<uint64_t>[r->nwords]);
        for (uint64_t i = 0; i < r->nwords; ++i) (*bm)[i].store(0, std::memory_order_relaxed);
    }
    r->releasing.reset(new std::atomic<uint16_t>[r->npages]);
    for (uint64_t i = 0; i < r->npages; ++i) r->releasing[i].store(0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(g_mu);
#ifndef _WIN32
        thread_setup();
        struct sigaction sa{};
        sa.sa_sigaction = on_fault_sig;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&sa.sa_mask);
        static struct sigaction g_old_segv{};   // the previous disposition is kept but never restored (regions never uninstall)
        if (sigaction(SIGSEGV, &sa, &g_old_segv) != 0) {
            NXLOG_W(kTag, "sigaction SIGSEGV failed: no write tracking");
            return nullptr;
        }
        g_installed_sig = true;
g_veh = reinterpret_cast<void*>(1);   // installed marker (the Windows PVOID handle)
#else
        if (!g_veh) g_veh = AddVectoredExceptionHandler(1, on_fault);
        if (!g_veh) {
            NXLOG_W(kTag, "AddVectoredExceptionHandler failed: no write tracking");
            return nullptr;
        }
#endif
        int slot = -1;
        for (int i = 0; i < kSlots; ++i)
            if (!g_slots[i].load()) { slot = i; break; }
        if (slot < 0) {
            NXLOG_W(kTag, "region table full (%d): no write tracking for %llx", kSlots, static_cast<unsigned long long>(start));
            return nullptr;
        }
        r->slot = slot;
        g_slots[slot].store(r.get(), std::memory_order_seq_cst);
        if (slot >= g_hi.load()) g_hi.store(slot + 1, std::memory_order_seq_cst);
        g_live.fetch_add(1, std::memory_order_seq_cst);
    }
    // Pages that another view shows can never be tracked. Published first, so an alias made from now on bans them through ban_section.
    std::vector<std::pair<uint64_t, uint64_t>> views;
    heap_alias_ranges(views);
    for (const auto& v : views) {
        const uint64_t lo = std::max(start, kHeapBase + v.first), hi = std::min(end, kHeapBase + v.first + v.second);
        if (lo < hi) set_bits(r->ban.get(), (lo - start) / kPage, (hi - lo) / kPage, true);
    }
    return r.release();
}

void region_destroy(Region* r) {
    if (!r) return;
    // Writable again first (faults on armed pages wait for the lock and then find the page writable), then out of the table.
    {
    ExclusiveLock lk(r);
    for (uint64_t p = 0; p < r->npages && !r->vamm;) {
        if (!test(r->prot.get(), p)) { ++p; continue; }
        uint64_t q = p;
        while (q < r->npages && test(r->prot.get(), q)) ++q;
        set_bits(r->prot.get(), p, q - p, false);
        set_bits(r->guard.get(), p, q - p, false);
#ifdef _WIN32
        DWORD was = 0;
        VirtualProtect(reinterpret_cast<void*>(r->base + p * kPage), static_cast<SIZE_T>((q - p) * kPage), PAGE_READWRITE, &was);
#else
        make_writable(r->base + p * kPage, (q - p) * kPage);
#endif
        p = q;
    }
    }
    {
        std::lock_guard<std::mutex> lk(g_mu);
        g_slots[r->slot].store(nullptr, std::memory_order_seq_cst);
        g_live.fetch_sub(1, std::memory_order_seq_cst);
    }
    while (g_busy.load(std::memory_order_seq_cst) != 0) std::this_thread::yield();
    delete r;
}

uint64_t region_base(const Region* r) { return r ? r->base : 0; }
uint64_t region_pages(const Region* r) { return r ? r->npages : 0; }

bool arm(Region* r, uint64_t first, uint64_t count) {
    if (!r || !count || first >= r->npages || count > r->npages - first) return false;
    nxrt::HitchTimer ht(nxrt::kHpWwArm);
    const uint64_t a = r->base + first * kPage, n = count * kPage;
    // The heap's page table says whether every page is committed read-write (memory.h heap_rw_pages). A VirtualQuery walk over the heap
    // view costs a walk of every page of the run of identical pages after the address (5 to 85 ms on a 10 GiB heap), under the exclusive
    // lock that the game's write faults wait for: the 70 ms frames of the hitch line's "write-watch arming" (notes/pacing.md). The table
    // is read before the lock (memory.cpp takes its lock first and region locks inside it); a change since shows in the epoch.
    const uint64_t epoch = heap_epoch();
    const int table = heap_rw_pages(a, n);
    ExclusiveLock lk(r);
    if (any_set(r->ban.get(), first, count)) return false;
    // A file read (or a mapping change in memory.cpp) into these pages is in progress: leave them alone. Its scope is published before it
    // releases pages under the shared lock, so either this sees it, or its release waits for this arm and undoes it.
    if (os_write_overlaps(a, a + n)) return false;
    if (table == 1 && heap_epoch() == epoch) {
        if (!r->vamm) {
            // what the walk below checks besides the table: no page read-guarded here, or read-only because another region armed it
            if (any_set(r->guard.get(), first, count)) return false;
            bool other = false;
            g_busy.fetch_add(1, std::memory_order_seq_cst);
            const int hi = g_hi.load(std::memory_order_seq_cst);
            for (int i = 0; i < hi && !other; ++i) {
                Region* o = g_slots[i].load(std::memory_order_seq_cst);
                if (!o || o == r) continue;
                const uint64_t lo = std::max(a, o->base), end = std::min(a + n, o->base + o->npages * kPage);
                if (lo < end) other = any_set(o->prot.get(), (lo - o->base) / kPage, (end - lo) / kPage);
            }
            g_busy.fetch_sub(1, std::memory_order_seq_cst);
            if (other) return false;
        }
    } else if (table == 0) {
        return false;
    } else {
        // every page committed read-write (the guest may have changed a protection; a page it made read-only is not ours to take)
#ifdef _WIN32
        for (uint64_t cur = a; cur < a + n;) {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(reinterpret_cast<void*>(cur), &mbi, sizeof mbi) != sizeof mbi || mbi.State != MEM_COMMIT) return false;
            if (r->vamm && mbi.Type != MEM_PRIVATE) return false;   // a view of the heap section in the alias window: not trackable
            const DWORD pr = mbi.Protect & 0xff;
            const bool already = pr == PAGE_READONLY && all_set(r->prot.get(), (cur - r->base) / kPage,
                                                                (std::min<uint64_t>(a + n, reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize) - cur) / kPage);
            if ((pr != PAGE_READWRITE && !already) || (mbi.Protect & PAGE_GUARD)) return false;
            cur = std::min<uint64_t>(a + n, reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize);
        }
#else
        // POSIX: /proc/self/maps walk; every page of [a, a+n) must be present read-write (or already ours, read-only).
        for (uint64_t cur = a; cur < a + n;) {
            MapRange m;
            if (!maps_at(cur, m)) return false;
            if (!m.r) return false;
            const uint64_t run_end = std::min<uint64_t>(a + n, m.end);
            const uint64_t pages_here = (run_end - cur) / kPage;
            const bool already = !m.w && all_set(r->prot.get(), (cur - r->base) / kPage, pages_here);
            if (!m.w && !already) return false;
            cur = run_end;
        }
#endif
    }
    if (r->vamm) {   // the pages' write-watch record from now on; the owner polls it (take_written / capture_poll)
#ifdef _WIN32
        if (ResetWriteWatch(reinterpret_cast<void*>(a), static_cast<SIZE_T>(n)) != 0) {
            for (uint64_t g = a & ~(kGranuleBytes - 1); g < a + n; g += kGranuleBytes) {
                const uint64_t lo = std::max(g, a), hi = std::min(g + kGranuleBytes, a + n);
                if (ResetWriteWatch(reinterpret_cast<void*>(lo), static_cast<SIZE_T>(hi - lo)) != 0) return false;
            }
        }
#else
        clear_soft_dirty();
#endif
        set_bits(r->prot.get(), first, count, true);
        set_bits(r->valid.get(), first, count, true);
        const uint64_t aw0 = first >> 6, aw1 = (first + count - 1) >> 6;
        if (aw0 < r->armed_lo) r->armed_lo = aw0;
        if (aw1 > r->armed_hi) r->armed_hi = aw1;
        return true;
    }
    // Under the exclusive lock no fault is handled until both bits and protection are in place; a write that faults meanwhile waits and
    // then releases the page. A write that lands before the protection does not fault, and the owner's copy (made later) still sees it.
    set_bits(r->prot.get(), first, count, true);
    set_bits(r->valid.get(), first, count, true);
#ifdef _WIN32
    DWORD was = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(a), static_cast<SIZE_T>(n), PAGE_READONLY, &was)) {
        set_bits(r->valid.get(), first, count, false);
        set_bits(r->prot.get(), first, count, false);
        return false;
    }
#else
    make_readonly(a, n);
#endif
    const uint64_t aw0 = first >> 6, aw1 = (first + count - 1) >> 6;
    if (aw0 < r->armed_lo) r->armed_lo = aw0;
    if (aw1 > r->armed_hi) r->armed_hi = aw1;
    return true;
}

bool all_valid(const Region* r, uint64_t first, uint64_t count) {
    if (!r || !count || first >= r->npages || count > r->npages - first) return false;
    return all_set(r->valid.get(), first, count);
}

bool page_valid(const Region* r, uint64_t page) { return r && page < r->npages && test(r->valid.get(), page); }
bool any_valid(const Region* r, uint64_t first, uint64_t count) {
    if (!r || !count || first >= r->npages) return false;
    const uint64_t end = first + std::min(count, r->npages - first);
    for (uint64_t p = first; p < end;) {
        const uint64_t lo = p & 63;
        const uint64_t hi = std::min<uint64_t>(64, lo + (end - p));
        const uint64_t mask = (hi - lo == 64) ? ~uint64_t{0} : (((uint64_t{1} << (hi - lo)) - 1) << lo);
        if (r->valid[p >> 6].load(std::memory_order_acquire) & mask) return true;
        p += hi - lo;
    }
    return false;
}
bool page_banned(const Region* r, uint64_t page) { return !r || page >= r->npages || test(r->ban.get(), page); }

void invalidate(Region* r, uint64_t first, uint64_t count) {
    if (!r || first >= r->npages) return;
    count = std::min(count, r->npages - first);
    if (count) set_bits(r->valid.get(), first, count, false);
}

void set_guard_handler(GuardHandler fn) { g_guard_fn.store(fn, std::memory_order_release); }

bool guard(Region* r, uint64_t first, uint64_t count) {
    if (!r || !count || first >= r->npages || count > r->npages - first) return false;
    if (r->vamm) return false;   // no protection changes on write-watched pages
    ExclusiveLock lk(r);
    if (!all_set(r->prot.get(), first, count) || any_set(r->ban.get(), first, count)) return false;
    const uint64_t a = r->base + first * kPage, n = count * kPage;
    if (os_write_overlaps(a, a + n)) return false;
    set_bits(r->guard.get(), first, count, true);
#ifdef _WIN32
    DWORD was = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(a), static_cast<SIZE_T>(n), PAGE_NOACCESS, &was)) {
        VirtualProtect(reinterpret_cast<void*>(a), static_cast<SIZE_T>(n), PAGE_READONLY, &was);
        set_bits(r->guard.get(), first, count, false);
        return false;
    }
#else
    make_noaccess(a, n);
#endif
    return true;
}

void unguard(Region* r, uint64_t first, uint64_t count) {
    if (!r || first >= r->npages) return;
    count = std::min(count, r->npages - first);
    if (!count || !any_set(r->guard.get(), first, count)) return;
    ExclusiveLock lk(r);
    unguard_locked(r, first, count);
}

bool all_armed(const Region* r, uint64_t first, uint64_t count) {
    if (!r || !count || first >= r->npages || count > r->npages - first) return false;
    return all_set(r->prot.get(), first, count);
}

bool all_valid_or_armed(const Region* r, uint64_t first, uint64_t count, const std::atomic<uint64_t>* alt) {
    if (!r || !alt || !count || first >= r->npages || count > r->npages - first) return false;
    uint64_t p = first;
    const uint64_t end = first + count;
    while (p < end) {
        const uint64_t w = p >> 6;
        const uint64_t lo = p & 63;
        const uint64_t hi = std::min<uint64_t>(64, lo + (end - p));
        const uint64_t mask = (hi - lo == 64) ? ~uint64_t{0} : (((uint64_t{1} << (hi - lo)) - 1) << lo);
        const uint64_t ok = r->valid[w].load(std::memory_order_acquire) |
                            (r->prot[w].load(std::memory_order_acquire) & alt[w].load(std::memory_order_acquire));
        if ((ok & mask) != mask) return false;
        p += hi - lo;
    }
    return true;
}

uint64_t guard_faults() { return g_guard_faults.load(std::memory_order_relaxed); }

std::atomic<bool> g_capture_owns_vamm{false};
std::atomic<uint64_t> g_cap_forgot{0}, g_cap_pollfail{0};
void capture_stats(uint64_t* f, uint64_t* p) { *f = g_cap_forgot.exchange(0); *p = g_cap_pollfail.exchange(0); }
void set_capture_owns_vamm(bool on) { g_capture_owns_vamm.store(on); }
bool region_is_vamm(const Region* r) { return r && r->vamm; }

void capture_poll(Region* r, std::vector<uint64_t>& out) {
    if (!r || !r->vamm) return;
#ifndef _WIN32
    // POSIX: capture_poll is only called while the capture owns the VAMM regions; the same soft-dirty poll as
    // poll_write_watch, but the found pages go to the caller's vector instead of the written bitmap.
    static thread_local std::vector<bool> dirty;
    ExclusiveLock lk(r);
    if (r->armed_lo > r->armed_hi || r->nwords == 0) return;
    uint64_t w_first = r->armed_lo;
    const uint64_t w_cap = std::min(r->armed_hi, r->nwords - 1);
    while (w_first <= w_cap && !r->prot[w_first].load(std::memory_order_relaxed)) ++w_first;
    if (w_first > w_cap) {
        r->armed_lo = UINT64_MAX;
        r->armed_hi = 0;
        return;
    }
    uint64_t w_last = w_cap;
    while (w_last > w_first && !r->prot[w_last].load(std::memory_order_relaxed)) --w_last;
    r->armed_lo = w_first;
    r->armed_hi = w_last;
    static const uint64_t ps = static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
    const uint64_t span_lo = r->base + w_first * 64 * kPage;
    const uint64_t span_hi = std::min(r->base + r->npages * kPage, r->base + (w_last * 64 + 64) * kPage);
    if (read_soft_dirty(span_lo, span_hi, dirty)) {
        const uint64_t pages_per = ps / kPage;
        for (size_t i = 0; i < dirty.size(); ++i) {
            if (!dirty[i]) continue;
            for (uint64_t k = 0; k < pages_per; ++k) {
                const uint64_t pg = (span_lo + i * ps) / kPage + k - r->base / kPage;
                if (pg < r->npages && test(r->prot.get(), pg)) out.push_back(pg);
            }
        }
    } else {
        for (uint64_t pg = w_first * 64; pg <= w_last * 64 + 63 && pg < r->npages; ++pg)
            if (test(r->prot.get(), pg)) out.push_back(pg);
    }
    clear_soft_dirty();
}
#endif
#ifdef _WIN32
    static thread_local std::vector<PVOID> addrs(4096);
    ExclusiveLock lk(r);
    if (r->armed_lo > r->armed_hi || r->nwords == 0) return;
    uint64_t w_first = r->armed_lo;
    const uint64_t w_cap = std::min(r->armed_hi, r->nwords - 1);
    while (w_first <= w_cap && !r->prot[w_first].load(std::memory_order_relaxed)) ++w_first;
    if (w_first > w_cap) {
        r->armed_lo = UINT64_MAX;
        r->armed_hi = 0;
        return;
    }
    uint64_t w_last = w_cap;
    while (w_last > w_first && !r->prot[w_last].load(std::memory_order_relaxed)) --w_last;
    r->armed_lo = w_first;
    r->armed_hi = w_last;

    // Coalesce armed words across gaps <= 1 word (256 KiB) so GetWriteWatch skips dead holes between armed slices.
    constexpr uint64_t kMaxGapWords = 1;
    bool span_ok = true;
    for (uint64_t w0 = w_first; w0 <= w_last && span_ok;) {
        const uint64_t first_bits = r->prot[w0].load(std::memory_order_acquire);
        if (!first_bits) { ++w0; continue; }
        uint64_t w1 = w0;
        uint64_t last_bits = first_bits;
        uint64_t gap = 0;
        for (uint64_t w = w0 + 1; w <= w_last; ++w) {
            const uint64_t nb = r->prot[w].load(std::memory_order_acquire);
            if (nb) { w1 = w; last_bits = nb; gap = 0; }
            else if (++gap > kMaxGapWords) break;
        }
        const uint64_t p_lo = w0 * 64 + static_cast<uint64_t>(std::countr_zero(first_bits));
        const uint64_t p_hi = std::min<uint64_t>(r->npages, w1 * 64 + (64 - static_cast<uint64_t>(std::countl_zero(last_bits))));
        uint64_t span_lo = r->base + p_lo * kPage;
        const uint64_t span_hi = r->base + p_hi * kPage;
        while (span_lo < span_hi) {
            ULONG_PTR count = addrs.size();
            DWORD gran = 0;
            if (GetWriteWatch(WRITE_WATCH_FLAG_RESET, reinterpret_cast<void*>(span_lo), static_cast<SIZE_T>(span_hi - span_lo),
                              addrs.data(), &count, &gran) != 0) {
                span_ok = false;
                break;
            }
            for (ULONG_PTR i = 0; i < count; ++i) {
                const uint64_t pg = (reinterpret_cast<uint64_t>(addrs[i]) - r->base) / kPage;
                if (pg < r->npages && test(r->prot.get(), pg)) out.push_back(pg);
            }
            if (count < addrs.size()) break;
            const uint64_t last_addr = reinterpret_cast<uint64_t>(addrs[count - 1]);
            span_lo = (last_addr >= span_lo && last_addr + kPage <= span_hi) ? (last_addr + kPage) : span_hi;
        }
        w0 = w1 + 1;
    }
    if (span_ok) return;
    // Fallback: one query per 64 KiB reservation when alias window is not a single reservation (e.g. unit tests)
    const uint64_t end = r->base + r->npages * kPage;
    uint64_t g = r->base & ~(kGranuleBytes - 1);
    while (g < end) {
        const uint64_t lo = std::max(g, r->base), hi = std::min(g + kGranuleBytes, end);
        const uint64_t p0 = (lo - r->base) / kPage, p1 = (hi - r->base) / kPage;   // pages [p0, p1) of the region
        bool armed = false;
        for (uint64_t w = p0 >> 6; w <= (p1 - 1) >> 6 && !armed; ++w) {
            uint64_t bits = r->prot[w].load(std::memory_order_acquire);
            if (w == p0 >> 6) bits &= ~((uint64_t{1} << (p0 & 63)) - 1);
            if (w == (p1 - 1) >> 6 && ((p1 - 1) & 63) != 63) bits &= (uint64_t{1} << (((p1 - 1) & 63) + 1)) - 1;
            armed = bits != 0;
        }
        if (!armed) {   // skip ahead to the granule of the next armed page
            uint64_t q = p1;
            while (q < r->npages && !r->prot[q >> 6].load(std::memory_order_relaxed)) q = (q | 63) + 1;
            if (q >= r->npages) break;
            g = std::max(g + kGranuleBytes, (r->base + q * kPage) & ~(kGranuleBytes - 1));
            continue;
        }
        ULONG_PTR count = 16;
        DWORD gran = 0;
        const bool ok = GetWriteWatch(WRITE_WATCH_FLAG_RESET, reinterpret_cast<void*>(lo), static_cast<SIZE_T>(hi - lo), addrs.data(), &count, &gran) == 0;
        if (!ok) {   // the reservation is gone: every armed page of it counts as written, the old way
            g_cap_pollfail.fetch_add(1, std::memory_order_relaxed);
            for (uint64_t pg = p0; pg < p1; ++pg) {
                if (!test(r->prot.get(), pg)) continue;
                const uint64_t b = bit(pg);
                r->prot[pg >> 6].fetch_and(~b, std::memory_order_acq_rel);
                r->valid[pg >> 6].fetch_and(~b, std::memory_order_acq_rel);
                r->written[pg >> 6].fetch_or(b, std::memory_order_acq_rel);
            }
        } else {
            for (ULONG_PTR i = 0; i < count; ++i) {
                const uint64_t pg = (reinterpret_cast<uint64_t>(addrs[i]) - r->base) / kPage;
                if (pg < r->npages && test(r->prot.get(), pg)) out.push_back(pg);
            }
        }
        g += kGranuleBytes;
    }
}
#endif   // _WIN32

void release_written(Region* r, uint64_t pg) {
    if (!r || pg >= r->npages) return;
    ExclusiveLock lk(r);
    const uint64_t b = bit(pg);
    r->prot[pg >> 6].fetch_and(~b, std::memory_order_acq_rel);
    r->valid[pg >> 6].fetch_and(~b, std::memory_order_acq_rel);
    r->written[pg >> 6].fetch_or(b, std::memory_order_acq_rel);
}

void take_written(Region* r, std::vector<uint64_t>& out) {
    if (!r) return;
    if (r->vamm && !g_capture_owns_vamm.load(std::memory_order_relaxed)) poll_write_watch(r);
    for (uint64_t w = 0; w < r->nwords; ++w) {
        if (!r->written[w].load(std::memory_order_relaxed)) continue;
        uint64_t v = r->written[w].exchange(0, std::memory_order_acq_rel);
        while (v) {
            const unsigned long b = static_cast<unsigned long>(std::countr_zero(v));
            v &= v - 1;
            const uint64_t page = w * 64 + b;
            if (page < r->npages) out.push_back(page);
        }
    }
}

namespace {
// An OS-call slot over [p, p + n) (OsWriteScope, OsReadScope): arm() and guard() leave the range alone while it is held.
int os_slot_acquire(const void* p, uint64_t n) {
    const uint64_t lo = reinterpret_cast<uint64_t>(p) & ~(kPage - 1), hi = (reinterpret_cast<uint64_t>(p) + n + kPage - 1) & ~(kPage - 1);
    for (int i = 0; i < kOsSlots; ++i) {
        uint64_t expect = 0;
        if (g_os[i].hi.load(std::memory_order_relaxed) == 0 && g_os[i].lo.compare_exchange_strong(expect, lo | 1, std::memory_order_seq_cst)) {
            g_os[i].lo.store(lo, std::memory_order_seq_cst);
            g_os[i].hi.store(hi, std::memory_order_seq_cst);
            return i;
        }
    }
    g_os_overflow.fetch_add(1, std::memory_order_seq_cst);
    return kOsSlots;
}

void os_slot_release(int slot) {
    if (slot < 0) return;
    if (slot == kOsSlots) {
        g_os_overflow.fetch_sub(1, std::memory_order_seq_cst);
        return;
    }
    g_os[slot].hi.store(0, std::memory_order_seq_cst);
    g_os[slot].lo.store(0, std::memory_order_seq_cst);
}
}  // namespace

OsWriteScope::OsWriteScope(const void* p, uint64_t n) {
    if (!n) return;
    slot_ = os_slot_acquire(p, n);
    before_os_write(p, n);
}

OsWriteScope::~OsWriteScope() { os_slot_release(slot_); }

OsReadScope::OsReadScope(const void* p, uint64_t n) {
    if (!n) return;
    slot_ = os_slot_acquire(p, n);   // first: guard() cannot take a page of the range back between the fetch and the OS call
    before_os_read(p, n);
}

OsReadScope::~OsReadScope() { os_slot_release(slot_); }

void before_os_read(const void* p, uint64_t n) {
    // guarded pages only: their owner makes them current and they become read-only (armed) again, which the OS can read. Armed pages
    // stay armed: a read does not change them.
    if (!n || g_live.load(std::memory_order_acquire) == 0) return;
    const uint64_t lo = reinterpret_cast<uint64_t>(p) & ~(kPage - 1), hi = reinterpret_cast<uint64_t>(p) + n;
    for (uint64_t a = lo; a < hi; a += kPage)
        if (guarded_at(a)) {
            if (GuardHandler fn = g_guard_fn.load(std::memory_order_acquire)) fn(a);
            drop_guard(a, kPage);
        }
}

void before_os_write(const void* p, uint64_t n) {
    // guarded pages first: their owner makes them current (the write may cover only part of a page), outside the region locks
    if (n && g_live.load(std::memory_order_acquire) != 0) {
        const uint64_t lo = reinterpret_cast<uint64_t>(p) & ~(kPage - 1), hi = reinterpret_cast<uint64_t>(p) + n;
        for (uint64_t a = lo; a < hi; a += kPage)
            if (guarded_at(a)) {
                if (GuardHandler fn = g_guard_fn.load(std::memory_order_acquire)) fn(a);
                drop_guard(a, kPage);
            }
    }
    for_regions(reinterpret_cast<uint64_t>(p), n, [](Region* r, uint64_t first, uint64_t count) {
        for (uint64_t q = first; q < first + count; ++q)
            if (test(r->prot.get(), q)) release_page(r, q);
    });
}

void forget(uint64_t addr, uint64_t size, bool ban) {
    for_regions(addr, size, [ban](Region* r, uint64_t first, uint64_t count) {
        if (ban) set_bits(r->ban.get(), first, count, true);
        if (!any_set(r->prot.get(), first, count) && !any_set(r->valid.get(), first, count)) return;
        for (uint64_t q = first; q < first + count; ++q)
            if (test(r->valid.get(), q)) g_cap_forgot.fetch_add(1, std::memory_order_relaxed);
        for (uint64_t q = first; q < first + count; ++q)           // guarded pages: read-only first (the owner's newer copy is dropped)
            if (test(r->guard.get(), q)) {              // protection first, then the bit (see unguard_locked)
#ifdef _WIN32
                DWORD was = 0;
                VirtualProtect(reinterpret_cast<void*>(r->base + q * kPage), kPage, PAGE_READONLY, &was);
#else
                make_readonly(r->base + q * kPage, kPage);
#endif
                r->guard[q >> 6].fetch_and(~bit(q), std::memory_order_acq_rel);
            }
        for (uint64_t q = first; q < first + count; ++q)           // armed pages go back to read-write (the caller may then set its own)
            if (test(r->prot.get(), q)) release_page(r, q);
        set_bits(r->valid.get(), first, count, false);
        set_bits(r->written.get(), first, count, true);
    });
}

void ban_section(uint64_t offset, uint64_t size) { forget(kHeapBase + offset, size, true); }

uint64_t faults() { return g_faults.load(std::memory_order_relaxed); }
uint64_t fault_waits() { return g_waits.load(std::memory_order_relaxed); }

}  // namespace nxrt::mem::ww
