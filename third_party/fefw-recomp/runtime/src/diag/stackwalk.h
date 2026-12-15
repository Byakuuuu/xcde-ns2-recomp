// SPDX-License-Identifier: GPL-3.0-or-later
// Internal: host stack capture without allocation (safe to call while another thread is suspended).
#pragma once
#include <cstdint>
#ifdef _WIN32
#include <windows.h>
#else
// Minimal CONTEXT stand-in for POSIX: the frame-pointer chain walk reads rbp/rsp shaped values.
struct PlatContext {
    uint64_t rip = 0;
    uint64_t rsp = 0;
    uint64_t rbp = 0;
};
using CONTEXT = PlatContext;
#endif

#include <cstddef>
#include <cstdint>

namespace nxrt::detail {

#ifdef _WIN32
// Walks the host stack described by *ctx with RtlLookupFunctionEntry/RtlVirtualUnwind. Writes up to `max` return
// addresses (the first is ctx->Rip). Does not modify *ctx. Never allocates.
#else
// Walks the host stack described by *ctx with the frame-pointer chain (rbp links), falling back to raw scanning.
// Writes up to `max` return addresses (the first is ctx->rip). Does not modify *ctx. Never allocates.
#endif
size_t capture_stack(const CONTEXT* ctx, uint64_t* frames, size_t max);

}  // namespace nxrt::detail
