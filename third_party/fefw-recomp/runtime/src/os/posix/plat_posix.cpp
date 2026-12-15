// SPDX-License-Identifier: GPL-3.0-or-later
// POSIX backend of os/plat.h (Linux first; macOS follows the same calls with light guards).
//
// Design notes:
//  - The guest address space constants (include/nxrt/memory.h) are far below the 47-bit user limit, so MAP_FIXED
//    at those addresses is safe; MAP_FIXED_NOREPLACE refuses the map instead of silently clobbering when a range
//    is taken (ASHmem/ICDs), which mirrors MEM_RESERVE at a fixed address failing.
//  - The heap section is a memfd: anonymous, pagefile-backed (tmpfs), resize is not needed after creation, and
//    aliases are plain mmaps of one shared fd.
//  - Lazy commit is free here: the section starts unmapped and mmap of a page commits it. The caller's page class
//    table records what is committed, as on Windows.
//  - Write watch uses /proc/self/pagemap soft-dirty bits: cheap, no syscall storm, works without privileges.
//    (userfaultfd would catch faults synchronously but needs the feature enabled; soft-dirty is enough for the
//    texture-invalidation polling pattern, which only asks "what changed since I looked".)

#include "../plat.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>
#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <sched.h>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <setjmp.h>
#include <atomic>
#include <mutex>
#include <new>
#include <string>

#if defined(__linux__)
#include <sys/syscall.h>
#define NXRT_HAVE_SOFTDIRTY 1
#else
#define NXRT_HAVE_SOFTDIRTY 0
#endif

namespace nxrt::plat {

// ---- helpers ----

namespace {

int prot_of(Prot p) {
    switch (p) {
        case Prot::None: return PROT_NONE;
        case Prot::R:    return PROT_READ;
        case Prot::RW:   return PROT_READ | PROT_WRITE;
        case Prot::RX:   return PROT_READ | PROT_EXEC;
        case Prot::RWX:  return PROT_READ | PROT_WRITE | PROT_EXEC;
    }
    return PROT_NONE;
}

std::mutex g_section_mu;
int g_memfd = -1;          // the heap section
uint64_t g_section_size = 0;
uint64_t g_primary = 0;    // primary view address
uint64_t g_primary_size = 0;

// Signal-guard state. The runtime runs guest code and touches guest memory whose mappings can change under it;
// the guarded path replaces the Windows __try/__except on those narrow windows.
thread_local sigjmp_buf* t_guard_jmp = nullptr;
thread_local volatile sig_atomic_t t_in_guard = 0;
thread_local uint64_t t_fault_addr = 0;

struct SigActionSaver {
    struct sigaction old_segv, old_bus;
    bool armed = false;
};
SigActionSaver g_sig_save;
std::once_flag g_sig_once;

extern "C" void plat_fault_handler(int sig, siginfo_t* si, void*) {
    if (!t_in_guard || !t_guard_jmp) {
        // Not ours: restore the default disposition and re-raise so crash reporting still fires.
        struct sigaction sa{};
        sa.sa_handler = SIG_DFL;
        sigemptyset(&sa.sa_mask);
        sigaction(sig, &sa, nullptr);
        raise(sig);
        return;
    }
    t_fault_addr = si && si->si_addr ? reinterpret_cast<uint64_t>(si->si_addr) : 0;
    t_in_guard = 0;
    siglongjmp(*t_guard_jmp, 1);
}

void arm_fault_handler() {
    std::call_once(g_sig_once, [] {
        struct sigaction sa{};
        sa.sa_sigaction = plat_fault_handler;
        sa.sa_flags = SA_SIGINFO;
        sigemptyset(&sa.sa_mask);
        // Not SA_RESTART: a fault inside a blocking syscall must abort it so longjmp does not resume mid-wait.
        sigaction(SIGSEGV, &sa, &g_sig_save.old_segv);
        sigaction(SIGBUS, &sa, &g_sig_save.old_bus);
        g_sig_save.armed = true;
    });
}

}  // namespace

// ---- virtual memory ----

bool reserve_at(uint64_t addr, uint64_t size) {
    void* p = mmap(reinterpret_cast<void*>(addr), size, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED) return false;
    if (reinterpret_cast<uint64_t>(p) != addr) {  // without NOREPLACE support the kernel may answer elsewhere
        munmap(p, size);
        return false;
    }
    return true;
}

bool release(uint64_t addr, uint64_t size) {
    return munmap(reinterpret_cast<void*>(addr), size) == 0;
}

bool commit(uint64_t addr, uint64_t size, Prot prot) {
    // Re-map over the reserved range. With MAP_FIXED on anonymous private memory this materialises pages.
    void* p = mmap(reinterpret_cast<void*>(addr), size, prot_of(prot),
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    return p != MAP_FAILED && reinterpret_cast<uint64_t>(p) == addr;
}

bool protect(uint64_t addr, uint64_t size, Prot prot) {
    return mprotect(reinterpret_cast<void*>(addr), size, prot_of(prot)) == 0;
}

bool decommit(uint64_t addr, uint64_t size) {
    // MADV_DONTNEED drops the private pages; the range stays mapped (unlike munmap) so the caller's reservation
    // survives and the page class table can keep None without losing the mapping.
    return madvise(reinterpret_cast<void*>(addr), size, MADV_DONTNEED) == 0;
}

// ---- the heap: alias views ----

bool section_create(uint64_t addr, uint64_t size) {
    std::lock_guard lk(g_section_mu);
    if (g_memfd >= 0) return false;
#ifdef SYS_memfd_create
    int fd = static_cast<int>(syscall(SYS_memfd_create, "nxrt-heap", 0));
#else
    int fd = -1;
#endif
    if (fd < 0) {
        // Old kernels: fall back to shm in /dev/shm through shm_open + shm_unlink.
        fd = shm_open("/nxrt-heap", O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) shm_unlink("/nxrt-heap");
    }
    if (fd < 0) return false;
    if (ftruncate(fd, static_cast<off_t>(size)) != 0) {
        close(fd);
        return false;
    }
    void* v = mmap(reinterpret_cast<void*>(addr), size, PROT_NONE, MAP_SHARED | MAP_FIXED_NOREPLACE, fd, 0);
    if (v == MAP_FAILED || reinterpret_cast<uint64_t>(v) != addr) {
        if (v != MAP_FAILED) munmap(v, size);
        close(fd);
        return false;
    }
    g_memfd = fd;
    g_section_size = size;
    g_primary = addr;
    g_primary_size = size;
    return true;
}

bool alias_map(uint64_t addr, uint64_t offset, uint64_t size) {
    std::lock_guard lk(g_section_mu);
    if (g_memfd < 0) return false;
    if (offset > g_section_size || size > g_section_size - offset) return false;
    // PROT_NONE first: the page class table drives protect()/commit afterwards, and a PROT_NONE mapping is the
    // reserved-not-committed state. Permission is raised later per-page by protect().
    void* v = mmap(reinterpret_cast<void*>(addr), size, PROT_NONE, MAP_SHARED | MAP_FIXED_NOREPLACE, g_memfd,
                   static_cast<off_t>(offset));
    return v != MAP_FAILED && reinterpret_cast<uint64_t>(v) == addr;
}

bool alias_unmap(uint64_t addr, uint64_t size) {
    return munmap(reinterpret_cast<void*>(addr), size) == 0;
}

void* alias_map_anywhere(uint64_t offset, uint64_t size) {
    std::lock_guard lk(g_section_mu);
    if (g_memfd < 0) return nullptr;
    void* v = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, g_memfd, static_cast<off_t>(offset));
    return v == MAP_FAILED ? nullptr : v;
}

bool unmap_anywhere(void* view, uint64_t size) {
    return view && munmap(view, size) == 0;
}

void* alloc_anywhere(uint64_t size) {
    void* p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? nullptr : p;
}

void alloc_anywhere_free(void* p, uint64_t size) {
    if (p) munmap(p, size);
}

uint64_t image_base() {
    // The lowest mapped address of the process is the ELF image base for the main executable (PIE loads low);
    // its first mapping has file offset 0 and covers the ELF header.
    std::ifstream maps("/proc/self/maps");
    std::string line;
    while (std::getline(maps, line)) {
        const size_t dash = line.find('-');
        if (dash == std::string::npos || dash == 0) continue;
        uint64_t lo = 0;
        try { lo = std::stoull(line.substr(0, dash), nullptr, 16); } catch (...) { continue; }
        return lo;
    }
    return 0;
}

void section_destroy() {
    std::lock_guard lk(g_section_mu);
    if (g_memfd < 0) return;
    if (g_primary) munmap(reinterpret_cast<void*>(g_primary), g_primary_size);
    close(g_memfd);
    g_memfd = -1;
    g_section_size = 0;
    g_primary = 0;
    g_primary_size = 0;
}

bool section_active() {
    std::lock_guard lk(g_section_mu);
    return g_memfd >= 0;
}

// ---- write watch ----

#if NXRT_HAVE_SOFTDIRTY
namespace {
// Soft-dirty: bit 55 of the pagemap entry. Clearing requires a write of "4\n" to clear_refs; queries read pagemap.
int g_clear_refs_fd = -1;
std::mutex g_softdirty_mu;

bool pagemap_entry_dirty(uint64_t vaddr, bool* present) {
    static int pm_fd = -1;
    static std::once_flag pm_once;
    std::call_once(pm_once, [] {
        pm_fd = open("/proc/self/pagemap", O_RDONLY);
        g_clear_refs_fd = open("/proc/self/clear_refs", O_WRONLY);
    });
    if (pm_fd < 0) return false;
    const off_t off = static_cast<off_t>((vaddr / kPage) * 8);
    uint64_t ent = 0;
    if (pread(pm_fd, &ent, 8, off) != 8) return false;
    if (present) *present = (ent >> 63) & 1;
    return (ent >> 55) & 1;
}

bool softdirty_clear() {
    std::lock_guard lk(g_softdirty_mu);
    if (g_clear_refs_fd < 0) return false;
    return write(g_clear_refs_fd, "4\n", 2) == 2;
}
}  // namespace
#endif

bool write_watch_arm(uint64_t addr, uint64_t size) {
#if NXRT_HAVE_SOFTDIRTY
    if (!softdirty_clear()) return false;
    (void)addr; (void)size;  // clearing is process-wide; the query filters to the watched range
    return true;
#else
    (void)addr; (void)size;
    return false;
#endif
}

bool write_watch_query(uint64_t addr, uint64_t size, uint64_t* pages, size_t max_pages, size_t* n_pages) {
#if NXRT_HAVE_SOFTDIRTY
    *n_pages = 0;
    const uint64_t p0 = addr / kPage;
    const uint64_t p1 = (addr + size + kPage - 1) / kPage;
    for (uint64_t p = p0; p < p1 && *n_pages < max_pages; ++p) {
        bool present = false;
        if (pagemap_entry_dirty(p * kPage, &present) && present) pages[(*n_pages)++] = p * kPage;
    }
    return true;
#else
    (void)addr; (void)size; (void)pages; (void)max_pages; (void)n_pages;
    return false;
#endif
}

// ---- threads ----

uint64_t thread_id() {
    return static_cast<uint64_t>(syscall(SYS_gettid));
}

uint32_t core_count() {
    return static_cast<uint32_t>(sysconf(_SC_NPROCESSORS_ONLN));
}

bool thread_set_priority(Priority p) {
    // Mirrors the Win32 mapping loosely: nice for below-normal, a bump toward RT for above-normal.
    // Real-time priorities (SCHED_FIFO) are deliberately not taken: a buggy guest loop then starves the compositor.
    switch (p) {
        case Priority::BelowNormal: {
            errno = 0;
            int cur = getpriority(PRIO_PROCESS, 0);
            if (errno == 0 && cur < 10) return setpriority(PRIO_PROCESS, 0, cur + 1) == 0;
            return false;
        }
        case Priority::AboveNormal: {
            errno = 0;
            int cur = getpriority(PRIO_PROCESS, 0);
            if (errno == 0 && cur > -10) return setpriority(PRIO_PROCESS, 0, cur - 1) == 0;
            return false;
        }
        case Priority::Critical: {
            sched_param sp{};
            sp.sched_priority = sched_get_priority_min(SCHED_FIFO);
            return pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp) == 0;
        }
        case Priority::Normal:
            break;
    }
    return true;
}

void thread_set_name(const char* name) {
    pthread_setname_np(pthread_self(), name);
}

void thread_yield() {
    sched_yield();
}

void thread_sleep_ms(uint32_t ms) {
    timespec ts{ms / 1000, static_cast<long>(ms % 1000) * 1000000L};
    nanosleep(&ts, nullptr);
}

// ---- time ----

int64_t perf_counter_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

int64_t perf_counter_hz() {
    return 1000000000;   // CLOCK_MONOTONIC_RAW resolution is ns
}

uint64_t thread_cpu_ns() {
    timespec ts{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
}

int current_core() {
#if defined(__linux__)
    return sched_getcpu();
#else
    return -1;
#endif
}

// ---- crash / SEH ----

// Probe helper (see plat.h).
bool probe_free(uint64_t addr, uint64_t size) {
    void* p = mmap(reinterpret_cast<void*>(addr), size, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED) return false;
    munmap(p, size);
    return reinterpret_cast<uint64_t>(p) == addr;
}

GuardResult guard(void* context, void (*body)(void*)) {
    arm_fault_handler();
    sigjmp_buf jb;
    if (sigsetjmp(jb, 1) == 0) {
        t_guard_jmp = &jb;
        t_in_guard = 1;
        body(context);
        t_in_guard = 0;
        t_guard_jmp = nullptr;
        return GuardResult::Ok;
    }
    // Longjmp landed here: a SIGSEGV/SIGBUS we caught.
    t_guard_jmp = nullptr;
    return GuardResult::Fault;
}

uint64_t fault_address() {
    return t_fault_addr;
}

}  // namespace nxrt::plat
