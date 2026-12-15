// SPDX-License-Identifier: GPL-3.0-or-later
// Thin host-primitive aliases for os/sync.cpp and friends: on Windows SRWLOCK/CONDITION_VARIABLE pass through,
// on POSIX they are pthread implementations with the same call shapes. Not general-purpose API: see os/plat.h
// for the runtime's real platform layer.
#pragma once

#if defined(_WIN32)

#include <windows.h>

namespace nxrt::os {

using srwlock_t = SRWLOCK;
using host_cv_t = CONDITION_VARIABLE;
using host_tid_t = DWORD;

inline void srw_init(srwlock_t* l) { InitializeSRWLock(l); }
inline void srw_ex(srwlock_t* l) { AcquireSRWLockExclusive(l); }
inline bool srw_try_ex(srwlock_t* l) { return TryAcquireSRWLockExclusive(l) != 0; }
inline void srw_ex_done(srwlock_t* l) { ReleaseSRWLockExclusive(l); }
inline void srw_sh(srwlock_t* l) { AcquireSRWLockShared(l); }
inline void srw_sh_done(srwlock_t* l) { ReleaseSRWLockShared(l); }
inline void host_cv_init(host_cv_t* cv) { InitializeConditionVariable(cv); }
inline void host_cv_wake_one(host_cv_t* cv) { WakeConditionVariable(cv); }
inline void host_cv_wake_all(host_cv_t* cv) { WakeAllConditionVariable(cv); }
inline void host_cv_wait(host_cv_t* cv, srwlock_t* l, uint32_t ms_or_infinite) {
    SleepConditionVariableSRW(cv, l, ms_or_infinite, 0);
}
inline host_tid_t host_tid() { return GetCurrentThreadId(); }
// Millisecond sleep; ms == 0 yields.
inline void host_sleep_ms(uint32_t ms) { Sleep(ms); }
// Microsecond sleep, best effort (smallest step above ~1 ms on Windows; clock_nanosleep on POSIX).
inline void host_sleep_us(uint64_t us) { Sleep(static_cast<DWORD>(us < 1000 ? 1 : (us + 999) / 1000)); }

// Milliseconds since boot (GetTickCount64 / CLOCK_MONOTONIC), for coarse timers and rate limits. Defined out of line
// below (needs plat.h, included after this header by the users that want it).
uint64_t host_tick_ms();

// Guest process asked to exit: leave through the normal exit path (flushes logs, runs destructors).
[[noreturn]] inline void host_exit(int code) { ExitProcess(code); }
// Guest broke: raise through the crash handler so it prints the guest context, then terminate.
[[noreturn]] inline void host_break() {
    RaiseException(0xE0000003, EXCEPTION_NONCONTINUABLE, 0, nullptr);
    TerminateProcess(GetCurrentProcess(), 2);
}

}  // namespace nxrt::os

#else

#include <pthread.h>
#include <sched.h>
#include <sys/time.h>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <functional>

namespace nxrt::os {

inline uint64_t host_tick_ms() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000ull + static_cast<uint64_t>(ts.tv_nsec) / 1000000ull;
}

// pthread_rwlock_t covers SRWLOCK's shared/exclusive model; recursion is not supported by either.
// Each lock carries a companion mutex so the condition-variable wait helpers can block on it the way
// SleepConditionVariableSRW blocks on an SRWLOCK: the waiter releases the rwlock, sleeps on the cv, and
// re-takes the rwlock exclusive when woken.
struct srwlock_t {
    pthread_rwlock_t impl;
    pthread_mutex_t cv_mu;   // companion for host_cv_wait; unlocked unless a cv wait is in flight
    srwlock_t() {
        pthread_rwlock_init(&impl, nullptr);
        pthread_mutex_init(&cv_mu, nullptr);
    }
    ~srwlock_t() {
        pthread_rwlock_destroy(&impl);
        pthread_mutex_destroy(&cv_mu);
    }
    srwlock_t(const srwlock_t&) = delete;
    srwlock_t& operator=(const srwlock_t&) = delete;
};

struct host_cv_t {
    pthread_cond_t impl;
    host_cv_t() { pthread_cond_init(&impl, nullptr); }
    ~host_cv_t() { pthread_cond_destroy(&impl); }
    host_cv_t(const host_cv_t&) = delete;
    host_cv_t& operator=(const host_cv_t&) = delete;
};

using host_tid_t = uint64_t;

inline void srw_init(srwlock_t* l) { /* ctor already did */ (void)l; }
inline void srw_ex(srwlock_t* l) { pthread_rwlock_wrlock(&l->impl); }
inline bool srw_try_ex(srwlock_t* l) { return pthread_rwlock_trywrlock(&l->impl) == 0; }
inline void srw_ex_done(srwlock_t* l) { pthread_rwlock_unlock(&l->impl); }
inline void srw_sh(srwlock_t* l) { pthread_rwlock_rdlock(&l->impl); }
inline void srw_sh_done(srwlock_t* l) { pthread_rwlock_unlock(&l->impl); }
inline void host_cv_init(host_cv_t* cv) { /* ctor already did */ (void)cv; }
inline void host_cv_wake_one(host_cv_t* cv) { pthread_cond_signal(&cv->impl); }
inline void host_cv_wake_all(host_cv_t* cv) { pthread_cond_broadcast(&cv->impl); }

// CLOCK_MONOTONIC condvar so a wall-clock jump never breaks a timed wait. ms_or_infinite: 0xFFFFFFFF = forever.
constexpr uint32_t kInfiniteWait = 0xFFFFFFFFu;

inline void host_cv_wait(host_cv_t* cv, srwlock_t* l, uint32_t ms_or_infinite) {
    // Release the rwlock, sleep on the cv against the companion mutex, re-take exclusive on wake. Same observable
    // contract as SleepConditionVariableSRW: lk is given up while blocked and held exclusive on return.
    pthread_mutex_lock(&l->cv_mu);
    pthread_rwlock_unlock(&l->impl);
    if (ms_or_infinite == kInfiniteWait) {
        pthread_cond_wait(&cv->impl, &l->cv_mu);
    } else {
        timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        ts.tv_sec += ms_or_infinite / 1000u;
        ts.tv_nsec += static_cast<long>(ms_or_infinite % 1000u) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&cv->impl, &l->cv_mu, &ts);
    }
    pthread_mutex_unlock(&l->cv_mu);
    pthread_rwlock_wrlock(&l->impl);
}

inline host_tid_t host_tid() { return static_cast<host_tid_t>(pthread_self()); }

inline void host_sleep_ms(uint32_t ms) {
    if (ms == 0) {
        sched_yield();
        return;
    }
    timespec ts{ms / 1000u, static_cast<long>(ms % 1000u) * 1000000L};
    nanosleep(&ts, nullptr);
}

// Microsecond sleep, best effort (clock_nanosleep is the accurate wait; plain nanosleep may overshoot by a scheduler slice).
inline void host_sleep_us(uint64_t us) {
    timespec ts{static_cast<time_t>(us / 1000000u), static_cast<long>(us % 1000000u) * 1000L};
    nanosleep(&ts, nullptr);
}

// Guest process asked to exit: normal exit on POSIX too (logs already flushed by the caller).
[[noreturn]] inline void host_exit(int code) { std::_Exit(code); }
// Guest broke: abort so the crash handler (SIGABRT trap) prints the guest context, then the process dies.
[[noreturn]] inline void host_break() { std::abort(); }

}  // namespace nxrt::os

#endif
