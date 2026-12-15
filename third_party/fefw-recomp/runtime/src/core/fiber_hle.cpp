// SPDX-License-Identifier: GPL-3.0-or-later
// nn::os fibers on the host: Monolith's job system runs its workers as cooperative fibers, and the SDK's own
// context switch (nn::os::detail::DispatchFiberContext) saves and restores the guest stack and registers inside guest
// code, which a statically recompiled function cannot do (the restored x30 would return into lifted C++ frames).
//
// So the four fiber entry points are replaced by host implementations. On Windows they use Win32 fibers
// (ConvertThreadToFiber / CreateFiber / SwitchToFiber); on POSIX the same shape is built on ucontext
// (makecontext/swapcontext), which provides the same cooperative stack switching. Each guest FiberType* owns one host
// fiber with its own stack and a saved Ctx; a switch copies the guest context out of the current fiber and back in when
// that fiber is resumed. The guest's own stack buffer is used as the SP of the fiber function (the game passes it to
// InitializeFiber), so guest pushes and calls behave as they would on the console.
#include "nxrt/abi.h"
#include "nxrt/dispatch.h"
#include "nxrt/kernel.h"
#include "nxrt/log.h"
#include "nxrt/memory.h"
#include "nxrt/module.h"

#include "../os/host_prims.h"
#ifndef _WIN32
#include <ucontext.h>
#endif

#include <atomic>
#include <cstdlib>
#include <mutex>
#include <unordered_map>

namespace nxrt {
namespace {

using FiberStart = void* (*)(void*);

struct HostFiber {
#ifdef _WIN32
    void* win = nullptr;      // the Windows fiber
#else
    ucontext_t uc{};          // the ucontext fiber (storage in uctx_alloc keeps it alive)
    std::vector<uint8_t> uctx_alloc;   // makecontext stack backing (owned here, not the guest's buffer, which may shrink scope)
    bool uc_valid = false;
#endif
    uint64_t guest = 0;       // the guest FiberType* this fiber answers to
    uint64_t fn = 0;          // guest entry (InitializeFiber's function pointer)
    uint64_t arg = 0;
    uint64_t stack_top = 0;   // guest stack the entry runs on
    Ctx ctx{};                // guest context saved while another fiber runs
    HostFiber* caller = nullptr;   // fiber that switched here (returned to when the entry ends)
    bool started = false;
    bool done = false;
};

std::mutex g_lock;
std::unordered_map<uint64_t, HostFiber*> g_by_guest;   // guest FiberType* -> host fiber
thread_local HostFiber* t_current = nullptr;           // the fiber running on this host thread
thread_local HostFiber* t_root = nullptr;              // the thread's original fiber (SwitchToFiber(nullptr) target)
thread_local HostFiber* t_prev = nullptr;              // POSIX: the fiber that swapped out when the current one was entered
thread_local ucontext_t t_return_ctx{};                // POSIX: where a finished fiber goes back to (its thread's trampoline)
thread_local bool t_return_valid = false;

#ifdef _WIN32
VOID CALLBACK fiber_entry(void* param);

HostFiber* create_host_fiber(HostFiber* self) {
    self->win = ::CreateFiber(0, fiber_entry, self);
    return self;
}
#else
void fiber_entry_posix(void);

HostFiber* create_host_fiber(HostFiber* self) {
    // ucontext: 64 KiB of its own stack for the trampoline (dispatch_call runs guest code on the guest stack passed
    // in ctx.x[31], so the host stack here only carries the C++ frames of the fiber entry itself).
    self->uctx_alloc.assign(64 * 1024, 0);
    getcontext(&self->uc);
    self->uc.uc_stack.ss_sp = self->uctx_alloc.data();
    self->uc.uc_stack.ss_size = self->uctx_alloc.size();
    self->uc.uc_link = nullptr;
    makecontext(&self->uc, reinterpret_cast<void (*)()>(fiber_entry_posix), 0);
    self->uc_valid = true;
    return self;
}

// The current fiber's ucontext, or the thread's own context when no fiber is active yet.
static ucontext_t& current_uc(HostFiber* f) { return f->uc; }

// The calling thread converts itself: capture its own context as the root fiber.
HostFiber* convert_current_thread(Ctx* c) {
    auto* f = new HostFiber();
    f->uc_valid = false;   // the thread's real stack is the "fiber": swapcontext from a real context back into another
    f->started = true;
    f->ctx = *c;
    const uint64_t box = mem::alloc_kernel(0x100, 16);
    if (box) {
        *reinterpret_cast<uint64_t*>(static_cast<uintptr_t>(box)) = box;   // self pointer, harmless
        f->guest = box;
    } else {
        f->guest = 0xF1BE000000000000ull | static_cast<uint64_t>(os::host_tid() & 0xffff);
    }
    {
        std::lock_guard<std::mutex> lk(g_lock);
        g_by_guest[f->guest] = f;
    }
    t_current = f;
    if (!t_root) t_root = f;
    return f;
}
#endif

// The thread's current fiber. The first fiber operation of a guest thread converts the host thread into a fiber and
// gives it a guest FiberType* of its own (the game gets it from GetCurrentFiber and switches back to it).
HostFiber* current_or_convert(Ctx* c) {
    if (t_current) return t_current;
#ifdef _WIN32
    auto* f = new HostFiber();
    f->win = ::ConvertThreadToFiber(nullptr);
    if (!f->win) f->win = ::GetCurrentFiber();
    f->started = true;
    f->ctx = *c;
    // A fake FiberType object in guest memory, so the pointer the game stores and passes back is a guest address.
    const uint64_t box = mem::alloc_kernel(0x100, 16);
    if (box) {
        *reinterpret_cast<uint64_t*>(static_cast<uintptr_t>(box)) = box;   // self pointer, harmless
        f->guest = box;
    } else {
        f->guest = 0xF1BE000000000000ull | static_cast<uint64_t>(GetCurrentThreadId() & 0xffff);
    }
    {
        std::lock_guard<std::mutex> lk(g_lock);
        g_by_guest[f->guest] = f;
    }
    t_current = f;
    if (!t_root) t_root = f;
    return f;
#else
    return convert_current_thread(c);
#endif
}

#ifdef _WIN32
VOID CALLBACK fiber_entry(void* param) {
#else
// ucontext entry: called on the fiber's own stack. t_prev names the fiber that swapped here.
void fiber_entry_posix() {
    HostFiber* f = t_prev;
    t_prev = nullptr;
    if (!f) return;   // cannot happen: makecontext always goes through a swap that sets t_prev
#endif
#ifdef _WIN32
    auto* f = static_cast<HostFiber*>(param);
#endif
    t_current = f;
    Ctx* c = kernel::current_ctx();
    *c = f->ctx;
    c->x[0] = f->arg;
    c->x[31] = f->stack_top;
    c->x[30] = 0;
    c->ex_addr = ~0ull;
    NXLOG_I("fiber", "fiber 0x%llx starts (entry 0x%llx, arg 0x%llx, sp 0x%llx)", (unsigned long long)f->guest,
            (unsigned long long)f->fn, (unsigned long long)f->arg, (unsigned long long)f->stack_top);
    dispatch_call(c, f->fn);
    // The entry returned: the guest value is the next fiber to switch to (null: back to the caller and finish).
    const uint64_t next = c->x[0];
    f->done = true;
    f->ctx = *c;
    NXLOG_I("fiber", "fiber 0x%llx returned 0x%llx", (unsigned long long)f->guest, (unsigned long long)next);
    HostFiber* back = f->caller;
    if (next) {
        HostFiber* tgt = nullptr;
        {
            std::lock_guard<std::mutex> lk(g_lock);
            auto it = g_by_guest.find(next);
            if (it != g_by_guest.end()) tgt = it->second;
        }
#ifdef _WIN32
        if (tgt && tgt->win) {
            tgt->caller = back;
            ::SwitchToFiber(tgt->win);
        }
    }
    if (back && back->win) ::SwitchToFiber(back->win);
    for (;;) ::SwitchToFiber(::GetCurrentFiber());   // nothing left to run here
#else
        if (tgt && tgt->uc_valid) {
            tgt->caller = back;
            t_prev = tgt;
            swapcontext(&f->uc, &tgt->uc);
            t_current = f;   // came back here somehow; keep the bookkeeping consistent
        }
    }
    if (back && back->uc_valid) {
        back->caller = nullptr;
        t_prev = back;
        swapcontext(&f->uc, &back->uc);
    }
    for (;;) {   // nothing left to run here: bounce back to the last fiber that switched away from us
        if (f->caller && f->caller->uc_valid) {
            t_prev = f->caller;
            swapcontext(&f->uc, &f->caller->uc);
        } else {
            return;   // truly nothing: unwind the trampoline stack (uctx_alloc frees with the object)
        }
    }
#endif
}

// nn::os::InitializeFiber(FiberType* fiber, FiberType* (*fn)(void*), void* arg, void* stack, size_t size, int prio)
void hle_initialize_fiber(Ctx* c) {
    const uint64_t guest = c->x[0], fn = c->x[1], arg = c->x[2], stack = c->x[3], size = c->x[4];
    auto* f = new HostFiber();
    f->guest = guest;
    f->fn = fn;
    f->arg = arg;
    f->stack_top = (stack + size) & ~static_cast<uint64_t>(15);
    f->ctx = *c;                       // the same thread: TPIDRRO/TPIDR and FPCR come from the creating thread
    f->ctx.x[30] = 0;
    f->ctx.ex_addr = ~0ull;
    create_host_fiber(f);
    {
        std::lock_guard<std::mutex> lk(g_lock);
        g_by_guest[guest] = f;
    }
    NXLOG_I("fiber", "InitializeFiber(0x%llx, entry 0x%llx, stack 0x%llx+0x%llx)", (unsigned long long)guest,
            (unsigned long long)fn, (unsigned long long)stack, (unsigned long long)size);
    c->x[0] = 0;
}

// nn::os::FinalizeFiber(FiberType* fiber)
void hle_finalize_fiber(Ctx* c) {
    HostFiber* f = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_lock);
        auto it = g_by_guest.find(c->x[0]);
        if (it != g_by_guest.end()) {
            f = it->second;
            g_by_guest.erase(it);
        }
    }
    if (f && f != t_current) {
#ifdef _WIN32
        if (f->win && !f->started) ::DeleteFiber(f->win);
#endif
        // POSIX: the ucontext and its stack live in the HostFiber; deleting it here is enough.
        delete f;
    }
    c->x[0] = 0;
}

// nn::os::SwitchToFiber(FiberType* fiber)
void hle_switch_to_fiber(Ctx* c) {
    HostFiber* cur = current_or_convert(c);
    HostFiber* tgt = nullptr;
    if (c->x[0] == 0) {
        tgt = t_root;                    // SwitchToFiber(nullptr): back to the thread's root fiber
    } else {
        std::lock_guard<std::mutex> lk(g_lock);
        auto it = g_by_guest.find(c->x[0]);
        if (it != g_by_guest.end()) tgt = it->second;
    }
    if (!tgt) {
        NXLOG_W("fiber", "SwitchToFiber(0x%llx): unknown fiber", (unsigned long long)c->x[0]);
        c->x[0] = 0;
        return;
    }
    cur->ctx = *c;
    if (tgt == cur) { c->x[0] = 0; return; }
    tgt->caller = cur;
    NXLOG_D("fiber", "switch 0x%llx -> 0x%llx", (unsigned long long)cur->guest, (unsigned long long)tgt->guest);
    // t_current must follow the switch: GetCurrentFiber reads it, and the game skips a switch whose target is the fiber it
    // thinks it is on. Leaving it on the fiber we switched to made every later switch a no-op (the build microthread
    // never ran again, so the launcher never built its applet).
#ifdef _WIN32
    t_current = tgt;
    ::SwitchToFiber(tgt->win);
    t_current = cur;                 // resumed here: this fiber is current again
#else
    if (!tgt->uc_valid) { c->x[0] = 0; return; }   // the root "fiber" (the thread itself) is never a swap target
    t_current = tgt;
    t_prev = tgt;                    // fiber_entry_posix reads this as its "self"
    ucontext_t from{};
    getcontext(&from);               // from is filled by swapcontext itself
    swapcontext(&cur->uc, &tgt->uc); // cur->uc now holds this thread's state, resumed when someone swaps back
    t_current = cur;                 // resumed here: this fiber is current again
#endif
    *c = cur->ctx;
    c->x[0] = 0;
}

// nn::os::GetCurrentFiber()
void hle_get_current_fiber(Ctx* c) {
    HostFiber* cur = current_or_convert(c);
    c->x[0] = cur ? cur->guest : 0;
    if (std::getenv("NXRT_FIBER_TRACE")) {
        static std::atomic<unsigned> n{0};
        const unsigned k = ++n;
        if (k <= 20 || (k % 5000) == 0)
            NXLOG_I("fiber", "GetCurrentFiber #%u -> 0x%llx (this fiber 0x%llx)", k, (unsigned long long)c->x[0],
                    (unsigned long long)(cur ? cur->guest : 0));
    }
}

}  // namespace

void install_fiber_hle() {
    struct { const char* name; HleFn fn; } const items[] = {
        {"_ZN2nn2os15InitializeFiberEPNS0_9FiberTypeEPFS2_PvES3_S3_mi", hle_initialize_fiber},
        {"_ZN2nn2os13FinalizeFiberEPNS0_9FiberTypeE", hle_finalize_fiber},
        {"_ZN2nn2os13SwitchToFiberEPNS0_9FiberTypeE", hle_switch_to_fiber},
        {"_ZN2nn2os15GetCurrentFiberEv", hle_get_current_fiber},
    };
    for (auto& it : items) {
        hle_register(it.name, it.fn);
        module_override_symbol(it.name);
    }
    NXLOG_I("fiber", "nn::os fibers answered on the host (%zu entry points)", sizeof items / sizeof items[0]);
}

// Bring-up: every guest fiber the host knows, with the LR/SP it will resume at (a suspended fiber's LR is the guest
// address it stopped in). Answers "which fiber is asleep and where" without a debugger.
void fiber_dump(void (*cb)(void* user, uint64_t guest, uint64_t fn, uint64_t lr, uint64_t sp, int state), void* user) {
    std::lock_guard<std::mutex> lk(g_lock);
    for (auto& [guest, f] : g_by_guest) {
        if (!f) continue;
        const int state = f->done ? 2 : f->started ? 1 : 0;   // 0 not started, 1 suspended, 2 finished
        cb(user, guest, f->fn, f->ctx.x[30], f->ctx.x[31], state);
    }
}

}  // namespace nxrt



