// SPDX-License-Identifier: GPL-3.0-or-later
// Windows backend of os/plat.h: thin forwarders onto the Win32 calls the runtime already used inline, so the
// refactor is mechanical and behaviour is unchanged. Compiled only when NXRT_PLAT_WIN32.
#include "../plat.h"

#ifndef NXRT_PLAT_WIN32
#error "this file is the Windows backend"
#endif

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <atomic>

namespace nxrt::plat {

// ---- virtual memory ----

bool reserve_at(uint64_t addr, uint64_t size) {
    void* p = VirtualAlloc(reinterpret_cast<void*>(addr), static_cast<SIZE_T>(size), MEM_RESERVE, PAGE_NOACCESS);
    return p && reinterpret_cast<uint64_t>(p) == addr;
}

bool release(uint64_t addr, uint64_t) {
    return VirtualFree(reinterpret_cast<void*>(addr), 0, MEM_RELEASE) != 0;
}

bool commit(uint64_t addr, uint64_t size, Prot prot) {
    static constexpr DWORD kProt[] = {PAGE_NOACCESS, PAGE_READONLY, PAGE_READWRITE, PAGE_EXECUTE_READ, PAGE_EXECUTE_READWRITE};
    // Re-committing over committed pages would widen their protection; callers honour that contract (they commit
    // only pages their class table marks not-committed), same as before the refactor.
    return VirtualAlloc(reinterpret_cast<void*>(addr), static_cast<SIZE_T>(size), MEM_COMMIT, kProt[static_cast<int>(prot)]) != nullptr;
}

bool protect(uint64_t addr, uint64_t size, Prot prot) {
    static constexpr DWORD kProt[] = {PAGE_NOACCESS, PAGE_READONLY, PAGE_READWRITE, PAGE_EXECUTE_READ, PAGE_EXECUTE_READWRITE};
    DWORD old = 0;
    return VirtualProtect(reinterpret_cast<void*>(addr), static_cast<SIZE_T>(size), kProt[static_cast<int>(prot)], &old) != 0;
}

bool decommit(uint64_t addr, uint64_t size) {
    return VirtualFree(reinterpret_cast<void*>(addr), static_cast<SIZE_T>(size), MEM_DECOMMIT) != 0;
}

// ---- the heap: alias views ----

std::atomic<uint64_t> g_win32_section{0};

bool section_create(uint64_t addr, uint64_t size) {
    HANDLE sec = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE,
                                    static_cast<DWORD>(size >> 32), static_cast<DWORD>(size & 0xFFFFFFFF), nullptr);
    if (!sec) return false;
    void* v = MapViewOfFileEx(sec, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(size),
                              reinterpret_cast<void*>(addr));
    if (!v || reinterpret_cast<uint64_t>(v) != addr) {
        if (v) UnmapViewOfFile(v);
        CloseHandle(sec);
        return false;
    }
    // The handle leaks intentionally until section_destroy: view lifetimes are managed by the caller's maps.
    g_win32_section.store(reinterpret_cast<uint64_t>(sec), std::memory_order_relaxed);
    return true;
}

bool alias_map(uint64_t addr, uint64_t offset, uint64_t size) {
    const uint64_t sec = g_win32_section.load(std::memory_order_relaxed);
    if (!sec) return false;
    void* v = MapViewOfFileEx(reinterpret_cast<HANDLE>(sec), FILE_MAP_ALL_ACCESS,
                              static_cast<DWORD>(offset >> 32), static_cast<DWORD>(offset & 0xFFFFFFFF),
                              static_cast<SIZE_T>(size), reinterpret_cast<void*>(addr));
    return v && reinterpret_cast<uint64_t>(v) == addr;
}

std::atomic<uint64_t> g_win32_section{0};

bool alias_unmap(uint64_t addr, uint64_t) {
    return UnmapViewOfFile(reinterpret_cast<void*>(addr)) != 0;
}

void* alias_map_anywhere(uint64_t offset, uint64_t size) {
    const uint64_t sec = g_win32_section.load(std::memory_order_relaxed);
    if (!sec) return nullptr;
    void* v = MapViewOfFile(reinterpret_cast<HANDLE>(sec), FILE_MAP_ALL_ACCESS,
                            static_cast<DWORD>(offset >> 32), static_cast<DWORD>(offset & 0xFFFFFFFFu),
                            static_cast<SIZE_T>(size));
    return v;
}

bool unmap_anywhere(void* view, uint64_t) {
    return view && UnmapViewOfFile(view) != 0;
}

void* alloc_anywhere(uint64_t size) {
    return VirtualAlloc(nullptr, static_cast<SIZE_T>(size), MEM_RESERVE | MEM_COMMIT | MEM_TOP_DOWN, PAGE_READWRITE);
}

void alloc_anywhere_free(void* p, uint64_t) {
    if (p) VirtualFree(p, 0, MEM_RELEASE);
}

uint64_t image_base() {
    return reinterpret_cast<uint64_t>(GetModuleHandleW(nullptr));
}

void section_destroy() {
    // Windows destroys the section when its last view unmaps; nothing extra to close besides the stored handle.
    const uint64_t sec = g_win32_section.exchange(0, std::memory_order_relaxed);
    if (sec) CloseHandle(reinterpret_cast<HANDLE>(sec));
}

bool section_active() {
    return g_win32_section.load(std::memory_order_relaxed) != 0;
}

// ---- write watch ----

bool write_watch_arm(uint64_t addr, uint64_t size) {
    PMEMORY_BASIC_INFORMATION mbi;  // GetWriteWatch state must be re-armed per call
    (void)mbi;
    void* pages[1] = {};
    ULONG_PTR n = 0;
    // RESET only: arm == clear the tracking bits for the range.
    return GetWriteWatch(WRITE_WATCH_FLAG_RESET, reinterpret_cast<void*>(addr), static_cast<SIZE_T>(size),
                         pages, &n, &(ULONG){0}) != 0 || GetLastError() == ERROR_NO_MORE_ENTRIES;
}

bool write_watch_query(uint64_t addr, uint64_t size, uint64_t* pages, size_t max_pages, size_t* n_pages) {
    ULONG_PTR n = max_pages;
    ULONG granularity = 0;
    if (GetWriteWatch(0, reinterpret_cast<void*>(addr), static_cast<SIZE_T>(size), reinterpret_cast<void**>(pages),
                      &n, &granularity) == 0) {
        *n_pages = static_cast<size_t>(n);
        return true;
    }
    *n_pages = 0;
    return GetLastError() == ERROR_NO_MORE_ENTRIES;  // nothing written since the last reset
}

// ---- threads ----

uint64_t thread_id() {
    return static_cast<uint64_t>(GetCurrentThreadId());
}

uint32_t core_count() {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    return si.dwNumberOfProcessors;
}

bool thread_set_priority(Priority p) {
    static constexpr int kPri[] = {THREAD_PRIORITY_NORMAL, THREAD_PRIORITY_BELOW_NORMAL, THREAD_PRIORITY_ABOVE_NORMAL, THREAD_PRIORITY_TIME_CRITICAL};
    return SetThreadPriority(GetCurrentThread(), kPri[static_cast<int>(p)]) != 0;
}

void thread_set_name(const char* name) {
    // First argument is a union; the wide variant of the pragma takes a UTF-16 literal only, so convert.
    wchar_t w[64]{};
    MultiByteToWideChar(CP_UTF8, 0, name, -1, w, 63);
    SetThreadDescription(GetCurrentThread(), w);
}

void thread_yield() {
    SwitchToThread();
}

void thread_sleep_ms(uint32_t ms) {
    Sleep(ms);
}

// ---- time ----

int64_t perf_counter_ns() {
    static const LARGE_INTEGER freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f;
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    const int64_t secs = c.QuadPart / freq.QuadPart;
    const int64_t rem = c.QuadPart % freq.QuadPart;
    return secs * 1000000000LL + static_cast<int64_t>(static_cast<double>(rem) * 1e9 / static_cast<double>(freq.QuadPart));
}

int64_t perf_counter_hz() {
    static const LARGE_INTEGER freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f;
    }();
    return freq.QuadPart;
}

uint64_t thread_cpu_ns() {
    FILETIME created{}, exited{}, kernel_time{}, user_time{};
    if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel_time, &user_time)) return 0;
    auto to_u64 = [](const FILETIME& f) { return (static_cast<uint64_t>(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
    const uint64_t t100ns = to_u64(kernel_time) + to_u64(user_time);
    return t100ns * 100ull;   // FILETIME is 100 ns units
}

int current_core() {
    return static_cast<int>(GetCurrentProcessorNumber());
}

// ---- crash / SEH ----

namespace {
thread_local bool t_faulted = false;
thread_local uint64_t t_fault_addr_w = 0;
thread_local uint32_t t_active = 0;   // nesting depth of guard() frames on this thread

// Marks the innermost guard as faulted. guard()'s __except then swallows the exception; this handler only exists
// to record the fault address for nested windows (an access violation thrown while one is being handled).
LONG WINAPI guard_veh(EXCEPTION_POINTERS* ep) {
    if (!t_active) return EXCEPTION_CONTINUE_SEARCH;
    const EXCEPTION_RECORD* rec = ep ? ep->ExceptionRecord : nullptr;
    if (!rec || (rec->ExceptionCode != EXCEPTION_ACCESS_VIOLATION && rec->ExceptionCode != EXCEPTION_IN_PAGE_ERROR))
        return EXCEPTION_CONTINUE_SEARCH;
    if (rec->NumberParameters >= 2) t_fault_addr_w = static_cast<uint64_t>(rec->ExceptionInformation[1]);
    t_faulted = true;
    return EXCEPTION_CONTINUE_SEARCH;
}

struct VehHook {
    VehHook() { AddVectoredExceptionHandler(1, guard_veh); }
};
VehHook g_veh;
}  // namespace

bool probe_free(uint64_t addr, uint64_t size) {
    void* p = VirtualAlloc(reinterpret_cast<void*>(addr), static_cast<SIZE_T>(size), MEM_RESERVE, PAGE_NOACCESS);
    if (!p) return false;
    VirtualFree(p, 0, MEM_RELEASE);
    return reinterpret_cast<uint64_t>(p) == addr;
}

GuardResult guard(void* context, void (*body)(void*)) {
    ++t_active;
    t_faulted = false;
    t_fault_addr_w = 0;
    __try {
        body(context);
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER
                                                                 : EXCEPTION_CONTINUE_SEARCH) {
    }
    --t_active;
    return t_faulted ? GuardResult::Fault : GuardResult::Ok;
}

uint64_t fault_address() {
    return t_fault_addr_w;
}

}  // namespace nxrt::plat
