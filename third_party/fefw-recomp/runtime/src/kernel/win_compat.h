// SPDX-License-Identifier: GPL-3.0-or-later
// Minimal Win32 shims so the kernel SVC/diag translation units compile on both targets. Files include this
// instead of <windows.h> directly; on Windows it is windows.h, on POSIX the handful of calls these files
// actually make are replaced (ms clock, probe-read, u64 parse). Anything bigger belongs in os/plat.h.
#pragma once

#ifdef _WIN32
#include <windows.h>
#else

#include <chrono>
#include <cstdlib>
#include <sys/uio.h>
#include <unistd.h>

// GetTickCount64(): wall-ish milliseconds since boot, monotonic enough for log timings.
inline unsigned long long GetTickCount64() {
    return static_cast<unsigned long long>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

// IsBadReadPtr(p, n) != 0 means unreadable. Probe first and last byte via process_vm_readv on our own pid.
inline int IsBadReadPtr(const void* p, unsigned long long n) {
    if (!p || n == 0) return 1;
    const auto bad = [](const void* q) {
        char sink;
        iovec local{&sink, 1}, remote{const_cast<void*>(q), 1};
        return ::process_vm_readv(::getpid(), &local, 1, &remote, 1, 0) != 1;
    };
    return bad(p) || bad(static_cast<const char*>(p) + n - 1);
}

// _strtoui64 == strtoull on LP64 (same signature and value range).
#define _strtoui64 strtoull

#endif
