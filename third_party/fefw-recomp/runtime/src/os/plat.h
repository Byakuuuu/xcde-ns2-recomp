// SPDX-License-Identifier: GPL-3.0-or-later
// Platform abstraction: the pieces of the OS surface the runtime needs, with one backend per host OS.
// Contract: call sites never include <windows.h> nor <pthread.h>; they include this header and use the
// plat:: namespace. Windows keeps its native implementation; Linux/macOS use os/posix/plat_posix.cpp.
//
// Everything here is process-wide and thread-safe unless noted.
#pragma once

#if defined(_WIN32)
#define NXRT_PLAT_WIN32 1
#else
#define NXRT_PLAT_POSIX 1
#endif

#include <cstdint>
#include <cstddef>

namespace nxrt::plat {

// ---- virtual memory ----
constexpr uint64_t kPage = 4096;              // the runtime assumes 4 KiB everywhere (a 64 KiB-granule host fails at boot)
constexpr uint64_t kAllocGranularity = 4096;  // POSIX: the page; Win32: the allocation granularity (64 KiB), passed through

// Protections, host-neutral. None = guard / reserved, RW = private dirty, RX = code, RWX = JIT-style.
enum class Prot : uint8_t { None, R, RW, RX, RWX };

// Reserve [addr, addr+size) at exactly `addr` (MAP_FIXED_NOREPLACE / MEM_RESERVE), no backing commit.
// Returns true when the range is reserved at that address. size and addr must be kPage-aligned.
bool reserve_at(uint64_t addr, uint64_t size);

// Release a reservation (or a committed mapping) made through this module. Partial ranges are allowed.
bool release(uint64_t addr, uint64_t size);

// Commit pages of a previously reserved range (private anonymous memory) with `prot`.
bool commit(uint64_t addr, uint64_t size, Prot prot);

// Change the protection of committed pages. Pages that were never committed stay uncommitted (None stays None on
// POSIX: mprotect on PROT_NONE reserved-but-not-mapped memory would silently commit them; the callers' page class
// table keeps that distinction, as on Windows).
bool protect(uint64_t addr, uint64_t size, Prot prot);

// Decommit (return the pages to the OS; contents lost — callers treat decommit as free + None).
bool decommit(uint64_t addr, uint64_t size);

// ---- the heap: alias views ----
// The heap section: one pagefile-backed shared object with a primary view plus aliases of the same pages at
// different guest addresses (Horizon heap aliasing). On Windows this is a SEC_RESERVE file mapping; on POSIX a
// memfd (shm_open-less, anonymous). All calls are thread-safe.

// Create the section of `size` bytes and map the primary view at kHeapBase-equivalent `addr`.
// Returns false when it cannot honour the address (the caller falls back to a private heap, as on Windows).
bool section_create(uint64_t addr, uint64_t size);

// Map an alias view of the section, [offset, offset+size) of its pages, at exactly `addr`. `offset` must be
// kPage-aligned and within the section; `addr` must be free. Multiple aliases of one range are legal.
bool alias_map(uint64_t addr, uint64_t offset, uint64_t size);

// Unmap an alias view (not the primary view).
bool alias_unmap(uint64_t addr, uint64_t size);

// A host-chosen address somewhere out of the guest window: map [offset, offset+size) of the section anywhere
// (used for GPU imports). Returns nullptr when there is no section. Caller unmaps with host_unmap_anywhere.
void* alias_map_anywhere(uint64_t offset, uint64_t size);
bool unmap_anywhere(void* view, uint64_t size);

// Destroy the section and unmap every view (primary included). Call once, at shutdown.
void section_destroy();

// Is the current heap a real section (aliases possible), or the private fallback?
bool section_active();

// ---- write watch ----
// Arm: clear the write-tracking state for [addr, addr+size). Query: drain the set of pages written since.
// Used by the texture-cache invalidation path. Returns false when unsupported on this host (the caller then
// falls back to its conservative path; on Linux this uses soft-dirty or userfaultfd depending on availability).
bool write_watch_arm(uint64_t addr, uint64_t size);
bool write_watch_query(uint64_t addr, uint64_t size, uint64_t* pages, size_t max_pages, size_t* n_pages);

// ---- threads ----
uint64_t thread_id();       // unique per live thread within the process; not a handle
uint32_t core_count();

enum class Priority : uint8_t { Normal, BelowNormal, AboveNormal, Critical };
bool thread_set_priority(Priority p);   // affects the calling thread
void thread_set_name(const char* name);
void thread_yield();
void thread_sleep_ms(uint32_t ms);

// ---- time ----
// Monotonic nanoseconds since an arbitrary epoch, never backward, ~1 MHz or finer.
int64_t perf_counter_ns();
inline int64_t perf_ns() { return perf_counter_ns(); }   // short alias used by hot call sites
// Ticks per second of perf_counter_ns (never 0).
int64_t perf_counter_hz();
// Pause hint for short spinning loops (PAUSE on x86, yield on ARM); memory ordering is not implied.
inline void cpu_relax() {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield");
#else
    asm volatile("");
#endif
}

// ---- crash / SEH ----
// Runs `body(arg)`; returns what happened. On Windows this wraps __try/__except on a dedicated filter chain;
// on POSIX a SIGSEGV/SIGBUS handler with sigsetjmp/siglongjmp guards the call.
enum class GuardResult : uint8_t { Ok, Fault };
GuardResult guard(void* context, void (*body)(void*));

// The faulting address of the fault currently being handled inside guard() (0 when none).
uint64_t fault_address();

// Probe: is [addr, addr+size) free to reserve? True when a reservation would succeed at that exact address.
// Non-destructive aside from a transient reservation, never commits.
bool probe_free(uint64_t addr, uint64_t size);

// Commit `size` bytes of anonymous memory at any host address (host-chosen). Returns nullptr on failure.
// The result is released with alloc_anywhere_free.
void* alloc_anywhere(uint64_t size);
void alloc_anywhere_free(void* p, uint64_t size);

// The base address of the main executable image (for building near-offset thunks).
uint64_t image_base();

// CPU time the calling host thread has used, in nanoseconds (0 when unknown).
uint64_t thread_cpu_ns();
// The core the calling thread is currently on (-1 when unknown).
int current_core();

}  // namespace nxrt::plat
