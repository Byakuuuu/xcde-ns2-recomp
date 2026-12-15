// SPDX-License-Identifier: GPL-3.0-or-later
// Pattern from smo-recomp runtime/core/hostrt.c crash_filter (RtlVirtualUnwind loop).
#include "stackwalk.h"

#include <cstdio>
#include <vector>

namespace nxrt::detail {

#ifdef _WIN32

namespace {

bool stack_readable(DWORD64 addr, size_t bytes) {
    if (addr < 0x10000 || (addr & 7) != 0) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(addr)), &mbi, sizeof mbi)) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
    const DWORD kReadable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                            PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if (!(mbi.Protect & kReadable)) return false;
    const DWORD64 region_end = static_cast<DWORD64>(reinterpret_cast<uintptr_t>(mbi.BaseAddress)) + mbi.RegionSize;
    return addr + bytes <= region_end;
}

}  // namespace

size_t capture_stack(const CONTEXT* ctx, uint64_t* frames, size_t max) {
    if (!ctx || !frames || max == 0) return 0;
    CONTEXT c = *ctx;
    size_t n = 0;
    __try {
        while (n < max && c.Rip) {
            frames[n++] = c.Rip;
            DWORD64 image_base = 0;
            RUNTIME_FUNCTION* rf = RtlLookupFunctionEntry(c.Rip, &image_base, nullptr);
            if (!rf) {  // leaf function without unwind info: the return address is at [rsp]
                if (!stack_readable(c.Rsp, sizeof(DWORD64))) break;
                c.Rip = *reinterpret_cast<DWORD64*>(c.Rsp);
                c.Rsp += 8;
                if (n > 1) break;   // only the first frame may be a leaf; anything else means we lost the chain
                continue;
            }
            if (!stack_readable(c.Rsp, 64)) break;
            void* handler_data = nullptr;
            DWORD64 establisher = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, c.Rip, rf, &c, &handler_data, &establisher, nullptr);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        // Under Wine/Proton, unwinding a thread suspended inside a unix-call transition can fault in ntdll!RtlVirtualUnwind.
    }
    return n;
}

#else   // POSIX: frame-pointer chain walk, verified through /proc/self/maps ranges.

namespace {

// The mapped ranges of this process, parsed once per capture (captures are rare: crash paths and watchdog dumps).
// Cheap on purpose: line-by-line fscanf of /proc/self/maps without allocations beyond the vector.
struct Range { uint64_t start = 0, end = 0; bool readable = false; };
std::vector<Range>& ranges() {
    static thread_local std::vector<Range> v;   // thread_local: no locking, refilled by the capturing thread
    v.clear();
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f) return v;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        unsigned long long a = 0, b = 0;
        char perms[8] = {};
        if (sscanf(line, "%llx-%llx %7s", &a, &b, perms) < 3) continue;
        v.push_back({a, b, perms[0] == 'r'});
    }
    fclose(f);
    return v;
}

bool stack_readable(uint64_t addr, size_t bytes) {
    if (addr < 0x10000 || (addr & 7) != 0) return false;
    for (const Range& r : ranges())
        if (addr >= r.start && addr + bytes <= r.end) return r.readable;
    return false;
}

}  // namespace

size_t capture_stack(const CONTEXT* ctx, uint64_t* frames, size_t max) {
    if (!ctx || !frames || max == 0) return 0;
    size_t n = 0;
    uint64_t pc = ctx->rip, fp = ctx->rbp;
    if (pc) frames[n++] = pc;
    while (n < max && fp) {
        if (!stack_readable(fp, 16)) break;          // [fp] saved rbp, [fp+8] return address
        const uint64_t next_fp = *reinterpret_cast<uint64_t*>(fp);
        const uint64_t ret = *reinterpret_cast<uint64_t*>(fp + 8);
        if (ret < 0x10000) break;                    // not a code address: the chain is broken
        frames[n++] = ret;
        if (next_fp <= fp) break;                    // the chain must climb (or stop); otherwise it loops
        fp = next_fp;
    }
    return n;
}

#endif

}  // namespace nxrt::detail
