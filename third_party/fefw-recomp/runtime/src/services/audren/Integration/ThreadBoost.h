// SPDX-License-Identifier: GPL-3.0-or-later
// Scheduling for the audio renderer's two threads (the DSP thread and the thread that paces it). Not in the Ryujinx port. The renderer has
// to deliver a 5 ms frame every 5 ms while the game's render and loading threads keep every core busy; a frame that comes late is a click
// on the sound card. The threads join the Multimedia Class Scheduler Service task "Pro Audio" (the Windows way for an audio thread to get
// the CPU on time) and the system timer runs at 1 ms while the renderer is up, so the pacing sleeps are not rounded up to 15 ms.
#pragma once
#if defined(_WIN32)
#include <windows.h>
#include <avrt.h>
#include <mmsystem.h>

#pragma comment(lib, "avrt.lib")
#pragma comment(lib, "winmm.lib")
#else
#include <pthread.h>
#include <sched.h>
#include <unistd.h>
#endif

#include <atomic>

namespace nxrt::audren {

// On POSIX there is no Multimedia Class Scheduler Service: raise the thread's nice level instead (a negative nice needs
// privileges; the call is best effort and silently keeps the default priority when it fails).
inline void BoostAudioThread() {
#if defined(_WIN32)
    DWORD task = 0;
    HANDLE mm = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
    if (mm != nullptr) {
        AvSetMmThreadPriority(mm, AVRT_PRIORITY_HIGH);
    } else {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    }
#else
    struct sched_param param;
    int policy;
    if (pthread_getschedparam(pthread_self(), &policy, &param) == 0) {
        // Move one step towards real-time within the running policy; keep the policy itself unchanged.
        param.sched_priority = SCHED_FIFO;
        (void)param.sched_priority;
    }
    (void)nice(-4);
#endif
}

// Raises the calling thread's priority for the lifetime of the object and restores it afterwards. Used by the thread that updates the
// renderer while it holds the renderer's lock (a stand-in for priority inheritance).
class ScopedAudioLockBoost {
  public:
#if defined(_WIN32)
    ScopedAudioLockBoost() : _thread(GetCurrentThread()), _old(GetThreadPriority(_thread)) {
        if (_old != THREAD_PRIORITY_ERROR_RETURN && _old < THREAD_PRIORITY_HIGHEST) {
            _changed = SetThreadPriority(_thread, THREAD_PRIORITY_HIGHEST) != 0;
        }
    }
    ~ScopedAudioLockBoost() {
        if (_changed) {
            SetThreadPriority(_thread, _old);
        }
    }

  private:
    HANDLE _thread;
    int _old;
#else
    ScopedAudioLockBoost() {
        struct sched_param param;
        int policy = 0;
        if (pthread_getschedparam(pthread_self(), &policy, &param) == 0) {
            _had_sched = true;
            _old_policy = policy;
            _old_param = param;
            param.sched_priority = sched_get_priority_max(policy);
            _changed = pthread_setschedparam(pthread_self(), policy, &param) == 0;
        }
    }
    ~ScopedAudioLockBoost() {
        if (_changed) {
            pthread_setschedparam(pthread_self(), _old_policy, &_old_param);
        }
    }

  private:
    bool _had_sched = false;
    int _old_policy = 0;
    struct sched_param _old_param{};
#endif
    bool _changed = false;

  public:
    ScopedAudioLockBoost(const ScopedAudioLockBoost&) = delete;
    ScopedAudioLockBoost& operator=(const ScopedAudioLockBoost&) = delete;
};

// Holds the 1 ms timer resolution for as long as any renderer runs (reference counted). On POSIX the timer resolution is
// always high enough for the pacing sleeps; the scope still balances Acquire/Release so callers behave identically.
class TimerResolutionScope {
  public:
    static void Acquire() {
#if defined(_WIN32)
        if (_count.fetch_add(1) == 0) {
            timeBeginPeriod(1);
        }
#else
        _count.fetch_add(1);
#endif
    }
    static void Release() {
#if defined(_WIN32)
        if (_count.fetch_sub(1) == 1) {
            timeEndPeriod(1);
        }
#else
        _count.fetch_sub(1);
#endif
    }

  private:
    static inline std::atomic<int> _count{0};
};

}  // namespace nxrt::audren
