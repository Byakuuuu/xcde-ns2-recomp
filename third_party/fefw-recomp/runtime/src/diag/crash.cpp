// SPDX-License-Identifier: GPL-3.0-or-later
// Crash handler (declared in nxrt/diag.h): an unhandled-exception filter that writes the "HOST EXCEPTION" report, plus a
// vectored handler that catches stack overflow on a fresh helper thread. Guest traps (0xE0000001 / 0xE0000002) arrive at
// the unhandled filter like any other exception. The layout of the report follows crash_build_report() in diag.h.
// Idea from smo-recomp runtime/core/hostrt.c crash_filter; written here from scratch.
#include "nxrt/diag.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <csignal>
#include <pthread.h>
#include <signal.h>
#include <sys/ucontext.h>
#include <unistd.h>
#include "../os/host_prims.h"
#include "../os/plat.h"

// POSIX stand-ins: a crash is a synchronous signal (SEGV/BUS/FPE/ILL); a Linux sa_sigaction handler gives a ucontext
// with the same registers the Windows CONTEXT holds. GUEST TRAP / BREAK arrive as raised "signals" only on Windows:
// on POSIX the raise sites call diag_report_guest() directly (kept below under _WIN32 where the SEH path needs them).
struct PlatCrashCtx {
    uint64_t rip = 0;
    uint64_t rsp = 0;
    uint64_t rbp = 0;
    int sig = 0;
    uint64_t fault_addr = 0;   // si_addr when the signal provides it
    const char* what = nullptr;   // "reading"/"writing"/"accessing"
};
#endif

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#include "nxrt/abi.h"
#include "nxrt/config.h"
#include "nxrt/dispatch.h"
#include "nxrt/gauge.h"
#include "nxrt/log.h"
#include "nxrt/symbols.h"
#include "stackwalk.h"

namespace nxrt {
namespace {

constexpr size_t kMaxHostFrames = 32;
constexpr int kMaxGuestFrames = 24;
#ifdef _WIN32
constexpr DWORD kOverflowWaitMs = 30000;
constexpr DWORD kTrapCode = 0xE0000001u;
constexpr DWORD kUntranslatedCode = 0xE0000002u;
constexpr DWORD kGuestBreakCode = 0xE0000003u;   // svcBreak / svcReturnFromException (svc_thread.cpp)
#endif

std::mutex g_install_mu;
bool g_installed = false;
#ifdef _WIN32
LPTOP_LEVEL_EXCEPTION_FILTER g_prev_filter = nullptr;
void* g_veh = nullptr;
#endif

// Options copied at install time and read by the handler.
bool g_path_given = false;  // false: default "<exe>_crash.txt" next to the exe; true with "" : no file
std::string g_path;
bool g_terminate = true;
uint32_t g_exit_code = 4;
void (*g_on_report)(const char*, void*) = nullptr;
void* g_user = nullptr;

std::atomic<bool> g_in_handler{false};          // set while the handler runs: a second exception terminates
std::atomic<bool> g_overflow_reported{false};   // the vectored handler already reported this stack overflow
std::atomic<uint32_t> g_reports{0};

// Stack overflow: the faulting thread has no stack left, so its record and context are copied into these statics and a
// helper thread builds the report from them.
#ifdef _WIN32
EXCEPTION_RECORD g_ov_rec{};
CONTEXT g_ov_ctx{};
DWORD g_ov_tid = 0;
#else
uint64_t g_ov_ip = 0, g_ov_fp = 0, g_ov_sp = 0;
pid_t g_ov_tid = 0;
#endif

#if defined(__clang__) || defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
void appendf(std::string& out, const char* fmt, ...) {
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    int n = std::vsnprintf(buf, sizeof buf, fmt, ap);
    if (n >= 0 && static_cast<size_t>(n) < sizeof buf) {
        out.append(buf, static_cast<size_t>(n));
    } else if (n > 0) {
        std::string big(static_cast<size_t>(n) + 1, '\0');
        std::vsnprintf(big.data(), big.size(), fmt, ap2);
        out.append(big.data(), static_cast<size_t>(n));
    }
    va_end(ap);
    va_end(ap2);
}

// True when every byte of [addr, addr+n) is committed, readable and not a guard page. Never faults.
#ifdef _WIN32
bool readable(uint64_t addr, uint64_t n) {
    if (n == 0) return true;
    uint64_t p = addr;
    const uint64_t end = addr + n;
    if (end < addr) return false;
    const DWORD kReadable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                            PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    while (p < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(p)), &mbi, sizeof mbi)) return false;
        if (mbi.State != MEM_COMMIT) return false;
        if (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
        if (!(mbi.Protect & kReadable)) return false;
        const uint64_t next = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mbi.BaseAddress)) + mbi.RegionSize;
        if (next <= p) return false;
        p = next;
    }
    return true;
}
#else
bool readable(uint64_t addr, uint64_t n) {
    if (n == 0) return true;
    if (addr < 0x10000 || addr + n < addr) return false;
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f) return false;   // without maps, assume nothing is readable (the report loses its dumps but survives)
    char line[512];
    bool found_start = false;
    while (fgets(line, sizeof line, f)) {
        unsigned long long a = 0, b = 0;
        char perms[8] = {};
        if (sscanf(line, "%llx-%llx %7s", &a, &b, perms) < 3) continue;
        if (b <= addr) continue;
        if (a > addr) break;                      // the range containing addr started before addr: not found
        if (perms[0] != 'r') break;
        found_start = true;
        if (addr + n <= b) break;                 // the rest of the range covers all of [addr, addr+n)
        n -= b - addr;                            // continue into the next mapping (contiguous read is rare, but legal)
        addr = b;
    }
    fclose(f);
    return found_start && addr + n <= (found_start ? addr + n : 0);
}
#endif

// <exe path without extension>_crash.txt
std::string default_report_path() {
#ifdef _WIN32
    char exe[1024] = {};
    DWORD n = GetModuleFileNameA(nullptr, exe, sizeof exe);
    std::string p(exe, n < sizeof exe ? n : sizeof exe - 1);
#else
    char exe[4096] = {};
    const ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    std::string p(n > 0 ? std::string(exe, static_cast<size_t>(n)) : std::string());
    if (p.empty()) return {};
#endif
    size_t slash = p.find_last_of("\\/");
    size_t dot = p.find_last_of('.');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) p.erase(dot);
    return p + "_crash.txt";
}

bool write_file(const std::string& path, const std::string& text) {
#ifdef _WIN32
    HANDLE h = CreateFileA(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD done = 0;
    BOOL ok = WriteFile(h, text.data(), static_cast<DWORD>(text.size()), &done, nullptr);
    CloseHandle(h);
    return ok && done == text.size();
#else
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return false;
    const size_t done = fwrite(text.data(), 1, text.size(), f);
    const bool ok = done == text.size() && fflush(f) == 0;
    fclose(f);
    return ok;
#endif
}

// Builds the whole report text for an exception raised on thread `tid`.
#ifdef _WIN32
std::string build_report(const EXCEPTION_RECORD* rec, const CONTEXT* cx, DWORD tid) {
    const uint64_t rip = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(rec->ExceptionAddress));
#else
std::string build_report(const PlatCrashCtx* rec, const PlatCrashCtx* cx, pid_t tid) {
    const uint64_t rip = rec->rip;
#endif
    g_reports.fetch_add(1, std::memory_order_relaxed);
    std::string out;
    const std::vector<ThreadRecord> threads = diag_threads();

    // The faulting thread: its registered name and Ctx. The current thread uses its thread-local Ctx; another thread
    // (stack-overflow helper) uses the Ctx its registry record holds.
    std::string tname = "unregistered";
    bool named = false;
    ::Ctx* gctx = nullptr;
    for (const auto& t : threads) {
        if (t.host_tid != tid) continue;
        if (!named) {
            tname = t.name.empty() ? std::string("(unnamed)") : t.name;
            named = true;
        }
        if (!gctx && t.ctx) gctx = t.ctx;
    }
#ifdef _WIN32
    if (tid == GetCurrentThreadId()) gctx = diag_thread_ctx();
#endif
    if (gctx && !readable(reinterpret_cast<uint64_t>(gctx), sizeof(::Ctx))) gctx = nullptr;

    // Header.
#ifdef _WIN32
    const char* code_name = nullptr;
    if (rec->ExceptionCode == kTrapCode) code_name = "GUEST TRAP";
    else if (rec->ExceptionCode == kUntranslatedCode) code_name = "UNTRANSLATED INSTRUCTION";
    else if (rec->ExceptionCode == kGuestBreakCode) code_name = "GUEST BREAK (svcBreak)";
    if (code_name) {
        appendf(out, "HOST EXCEPTION 0x%08lX (%s) at host address 0x%llx on thread %s (tid %lu)\n",
                static_cast<unsigned long>(rec->ExceptionCode), code_name, static_cast<unsigned long long>(rip),
                tname.c_str(), static_cast<unsigned long>(tid));
    } else {
        appendf(out, "HOST EXCEPTION 0x%08lX at host address 0x%llx on thread %s (tid %lu)\n",
                static_cast<unsigned long>(rec->ExceptionCode), static_cast<unsigned long long>(rip), tname.c_str(),
                static_cast<unsigned long>(tid));
    }
    appendf(out, "  in %s\n", symbols_describe(rip).c_str());
    if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && rec->NumberParameters >= 2) {
        const ULONG_PTR kind = rec->ExceptionInformation[0];
        const char* what = kind == 0 ? "reading" : kind == 1 ? "writing" : kind == 8 ? "executing" : "accessing";
        appendf(out, "  %s address 0x%llx\n", what, static_cast<unsigned long long>(rec->ExceptionInformation[1]));
    }
#else
    appendf(out, "HOST SIGNAL %d (%s) at host address 0x%llx on thread %s (tid %d)\n", rec->sig, rec->what ? rec->what : "fault",
            static_cast<unsigned long long>(rip), tname.c_str(), static_cast<int>(tid));
    appendf(out, "  in %s\n", symbols_describe(rip).c_str());
    if (rec->fault_addr)
        appendf(out, "  accessing address 0x%llx\n", static_cast<unsigned long long>(rec->fault_addr));
#endif

    // Last guest function: the lifted function whose host code contains the faulting instruction.
    if (const uint64_t g = guest_function_of(rip))
        appendf(out, "last guest function entered: f_%llx\n", static_cast<unsigned long long>(g));
    else
        out += "last guest function entered: (unknown: fault address is not inside lifted code)\n";

    // Guest registers.
    if (!gctx) {
        out += "guest registers: (no guest context on this thread)\n";
    } else {
        out += "guest registers:\n";
        for (int n = 0; n <= 30; ++n) {
            out += (n % 3 == 0) ? (n == 0 ? "  " : "\n  ") : "   ";
            appendf(out, "x%-2d %016llx", n, static_cast<unsigned long long>(reg(gctx, n)));
        }
        out += "\n";
        appendf(out, "  sp %016llx   tpidr %016llx   tpidrro %016llx\n", static_cast<unsigned long long>(sp(gctx)),
                static_cast<unsigned long long>(tpidr_el0(gctx)), static_cast<unsigned long long>(tpidrro_el0(gctx)));

        // [debug] dump_ptrs = <bytes> (HANDOVER 77.3): hex dump the guest memory every register points at. A guest assertion
        // that indexes a table by a value nothing else in the report explains cannot be read back otherwise.
        int64_t dlen = config_get_int("debug", "dump_ptrs", 0);
        if (dlen > 1024) dlen = 1024;
        // [debug] dump_at = 0x<addr>[>N][,0x<addr>[>N]...]: hex dump those guest addresses as well (the address a
        // register points into, or an entry of the table it indexes). ">N" follows the u64 pointer at the address N times
        // first, so a two-level chain (singleton -> object -> table bytes) can be read in one report.
        const std::string at = config_get_str("debug", "dump_at", "");
        for (size_t p = 0; p < at.size() && dlen >= 16;) {
            size_t q = at.find(',', p);
            if (q == std::string::npos) q = at.size();
            const std::string item = at.substr(p, q - p);
            p = q + 1;
            uint64_t a = std::strtoull(item.c_str(), nullptr, 0);
            const size_t arrow = item.find('>');
            const int hops = arrow == std::string::npos ? 0 : std::atoi(item.c_str() + arrow + 1);
            for (int h = 0; h < hops && a; ++h) {
                if (!readable(a, 8)) { a = 0; break; }
                a = *reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(a));
            }
            if (!a || !readable(a, static_cast<size_t>(dlen))) continue;
            appendf(out, "mem[at 0x%llx%s] (%lld bytes):\n", static_cast<unsigned long long>(a),
                    hops ? " (followed)" : "", static_cast<long long>(dlen));
            for (int64_t off = 0; off + 16 <= dlen; off += 16) {
                appendf(out, "  %04llx:", static_cast<unsigned long long>(off));
                for (int k = 0; k < 16; ++k)
                    appendf(out, " %02x", *reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(a + off + k)));
                out += "\n";
            }
        }
        for (int n = 0; n <= 30 && dlen >= 16; ++n) {
            const uint64_t v = reg(gctx, n);
            if (v < 0x10000 || (v & 15) || !readable(v, static_cast<size_t>(dlen))) continue;
            appendf(out, "mem[x%d] at 0x%llx (%lld bytes):\n", n, static_cast<unsigned long long>(v), static_cast<long long>(dlen));
            for (int64_t off = 0; off + 16 <= dlen; off += 16) {
                appendf(out, "  %04llx:", static_cast<unsigned long long>(off));
                for (int k = 0; k < 16; ++k)
                    appendf(out, " %02x", *reinterpret_cast<const uint8_t*>(static_cast<uintptr_t>(v + off + k)));
                out += "\n";
            }
        }
    }

    // Guest frame chain: lr of the Ctx, then the return address of every frame reachable through x29.
    if (!gctx) {
        out += "guest frame chain (x29): (none)\n";
    } else {
        appendf(out, "guest frame chain (x29): lr=0x%llx", static_cast<unsigned long long>(lr(gctx)));
        uint64_t f = fp(gctx);
        for (int i = 0; i < kMaxGuestFrames && f && readable(f, 16); ++i) {
            const uint64_t next = *reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(f));
            const uint64_t ret = *reinterpret_cast<const uint64_t*>(static_cast<uintptr_t>(f + 8));
            if (ret) appendf(out, " <- 0x%llx", static_cast<unsigned long long>(ret));
            if (next <= f) break;  // frames must go up the stack; anything else is a broken chain
            f = next;
        }
        out += "\n";
    }

    // Host call stack, symbolised.
    uint64_t frames[kMaxHostFrames] = {};
#ifdef _WIN32
    const size_t nframes = detail::capture_stack(cx, frames, kMaxHostFrames);
#else
    // POSIX: reconstruct a CONTEXT-shaped view from the PlatCrashCtx for the fp-chain walker.
    ::CONTEXT cview;
    cview.rip = cx->rip;
    cview.rsp = cx->rsp;
    cview.rbp = cx->rbp;
    const size_t nframes = detail::capture_stack(&cview, frames, kMaxHostFrames);
#endif
    out += "host call stack (innermost first):\n";
    if (!nframes) out += "  (none)\n";
    for (size_t i = 0; i < nframes; ++i) appendf(out, "  %s\n", symbols_describe(frames[i]).c_str());

    // Guest call stack: the lifted functions among the host frames, consecutive repeats dropped.
    out += "guest call stack (innermost first):";
    uint64_t last = 0;
    bool any = false;
    for (size_t i = 0; i < nframes; ++i) {
        const uint64_t g = guest_function_of(frames[i]);
        if (!g || g == last) continue;
        out += " ";
        out += symbols_describe_guest(g);   // "subsdk0!movie::MediaDecoder::Stop+0x12", or f_<VA>
        last = g;
        any = true;
    }
    if (!any) out += " (none)";
    out += "\n";

    // Threads of the registry.
    out += "threads:\n";
    if (threads.empty()) out += "  (none)\n";
    for (const auto& t : threads) {
        char lrbuf[32] = "-";
        if (t.ctx && readable(reinterpret_cast<uint64_t>(t.ctx), sizeof(::Ctx)))
            std::snprintf(lrbuf, sizeof lrbuf, "0x%llx", static_cast<unsigned long long>(lr(t.ctx)));
        appendf(out, "  %s tid=%u guest_tid=%llu lr=%s\n", t.name.empty() ? "(unnamed)" : t.name.c_str(),
                static_cast<unsigned long>(t.host_tid), static_cast<unsigned long long>(t.guest_tid), lrbuf);
    }

    // Recent files, oldest first.
    const std::vector<std::string> files = diag_recent_files();
    out += "last files opened (oldest first):\n";
    if (files.empty()) out += "  (none)\n";
    for (const auto& f : files) appendf(out, "  %s\n", f.c_str());

    // The last 30 s of frame times: what the game was doing before it went wrong.
    out += frame_times_summary(30.0);
    // Registered non-blocking GPU/replay reports (draw_ring, NVN backend state).
    out += diag_extra_reports();
    return out;
}

// Log block, report file, stderr, then the on_report callback. Terminating is the caller's decision.
void emit(const std::string& text) {
    for (size_t pos = 0; pos < text.size();) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) eol = text.size();
        NXLOG_E("crash", "%.*s", static_cast<int>(eol - pos), text.data() + pos);
        pos = eol + 1;
    }
    log_flush();
    const std::string path = g_path_given ? g_path : default_report_path();
    if (!path.empty()) write_file(path, text);
    std::fwrite(text.data(), 1, text.size(), stderr);
    std::fflush(stderr);
    if (g_on_report) g_on_report(text.c_str(), g_user);
}

[[noreturn]] void second_exception() {
    std::fputs("nxrt: second exception inside the crash handler, terminating\n", stderr);
    std::fflush(stderr);
#ifdef _WIN32
    TerminateProcess(GetCurrentProcess(), g_exit_code);
    for (;;) Sleep(1000);
#else
    std::_Exit(static_cast<int>(g_exit_code));
#endif
}

#ifdef _WIN32
LONG WINAPI crash_filter(EXCEPTION_POINTERS* ep) {
    if (ep && ep->ExceptionRecord && ep->ExceptionRecord->ExceptionCode == EXCEPTION_STACK_OVERFLOW &&
        g_overflow_reported.exchange(false))
        return EXCEPTION_CONTINUE_SEARCH;  // the vectored handler already wrote this report
    if (g_in_handler.exchange(true)) second_exception();
    if (!ep || !ep->ExceptionRecord || !ep->ContextRecord) {
        g_in_handler = false;
        return EXCEPTION_CONTINUE_SEARCH;
    }
    emit(build_report(ep->ExceptionRecord, ep->ContextRecord, GetCurrentThreadId()));
    if (g_terminate) TerminateProcess(GetCurrentProcess(), g_exit_code);
    g_in_handler = false;
    return EXCEPTION_CONTINUE_SEARCH;
}

DWORD WINAPI overflow_thread(LPVOID) {
    emit(build_report(&g_ov_rec, &g_ov_ctx, g_ov_tid));
    if (g_terminate) TerminateProcess(GetCurrentProcess(), g_exit_code);
    return 0;
}

LONG WINAPI crash_vectored(EXCEPTION_POINTERS* ep) {
    if (!ep || !ep->ExceptionRecord || !ep->ContextRecord) return EXCEPTION_CONTINUE_SEARCH;
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_STACK_OVERFLOW) return EXCEPTION_CONTINUE_SEARCH;
    if (g_in_handler.exchange(true)) second_exception();
    g_ov_rec = *ep->ExceptionRecord;
    g_ov_ctx = *ep->ContextRecord;
    g_ov_tid = GetCurrentThreadId();
    HANDLE th = CreateThread(nullptr, 0, overflow_thread, nullptr, 0, nullptr);
    if (th) {
        WaitForSingleObject(th, kOverflowWaitMs);
        CloseHandle(th);
        g_overflow_reported = true;
    }
    g_in_handler = false;
    return EXCEPTION_CONTINUE_SEARCH;
}

#else   // POSIX: a sa_sigaction handler on SIGSEGV/SIGBUS/SIGFPE/SIGILL/SIGABRT builds the report in-process.

// The signal context (ucontext) turned into a PlatCrashCtx for build_report/capture_stack.
PlatCrashCtx make_ctx(int sig, siginfo_t* si, ucontext_t* uc) {
    PlatCrashCtx c;
    c.sig = sig;
    c.rip = uc->uc_mcontext.gregs[REG_RIP];
    c.rsp = uc->uc_mcontext.gregs[REG_RSP];
    c.rbp = uc->uc_mcontext.gregs[REG_RBP];
    if (si && (sig == SIGSEGV || sig == SIGBUS)) {
        c.fault_addr = reinterpret_cast<uint64_t>(si->si_addr);
        c.what = si->si_code == SEGV_ACCERR ? "writing" : "reading";   // si_code does not distinguish read faults; the wording matches the Windows report loosely
    }
    return c;
}

void posix_crash_handler(int sig, siginfo_t* si, void* ucv) {
    if (g_in_handler.exchange(true)) {
        // second signal inside the handler: restore the default disposition and die
        signal(sig, SIG_DFL);
        raise(sig);
        return;
    }
    ucontext_t* uc = static_cast<ucontext_t*>(ucv);
    PlatCrashCtx c = make_ctx(sig, si, uc);
    emit(build_report(&c, &c, gettid()));
    std::_Exit(static_cast<int>(g_exit_code));   // the faulted context cannot be resumed; a clean exit code marks the crash
}

}  // namespace

#endif

#ifdef _WIN32
void crash_install(const CrashOptions& opt) {
    std::lock_guard<std::mutex> lk(g_install_mu);
    g_path_given = opt.report_path != nullptr;
    g_path = opt.report_path ? opt.report_path : "";
    g_terminate = opt.terminate;
    g_exit_code = opt.exit_code;
    g_on_report = opt.on_report;
    g_user = opt.user;
    if (g_installed) return;
    g_prev_filter = SetUnhandledExceptionFilter(crash_filter);
    ULONG guarantee = 64 * 1024;  // stack reserved for the handlers if the thread overflows
    SetThreadStackGuarantee(&guarantee);
    g_veh = AddVectoredExceptionHandler(0, crash_vectored);
    g_installed = true;
}

void crash_uninstall() {
    std::lock_guard<std::mutex> lk(g_install_mu);
    if (!g_installed) return;
    SetUnhandledExceptionFilter(g_prev_filter);
    if (g_veh) RemoveVectoredExceptionHandler(g_veh);
    g_veh = nullptr;
    g_installed = false;
}

std::string crash_build_report(void* exception_pointers) {
    auto* ep = static_cast<EXCEPTION_POINTERS*>(exception_pointers);
    if (!ep || !ep->ExceptionRecord || !ep->ContextRecord) return "HOST EXCEPTION: no exception information\n";
    return build_report(ep->ExceptionRecord, ep->ContextRecord, GetCurrentThreadId());
}
#else
void crash_install(const CrashOptions& opt) {
    std::lock_guard<std::mutex> lk(g_install_mu);
    g_path_given = opt.report_path != nullptr;
    g_path = opt.report_path ? opt.report_path : "";
    g_terminate = opt.terminate;
    g_exit_code = opt.exit_code;
    g_on_report = opt.on_report;
    g_user = opt.user;
    if (g_installed) return;
    struct sigaction sa{};
    sa.sa_sigaction = posix_crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    for (int s : {SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT}) sigaction(s, &sa, nullptr);
    g_installed = true;
}

void crash_uninstall() {
    std::lock_guard<std::mutex> lk(g_install_mu);
    if (!g_installed) return;
    signal(SIGSEGV, SIG_DFL);
    signal(SIGBUS, SIG_DFL);
    signal(SIGFPE, SIG_DFL);
    signal(SIGILL, SIG_DFL);
    signal(SIGABRT, SIG_DFL);
    g_installed = false;
}

std::string crash_build_report(void* exception_pointers) {
    auto* c = static_cast<PlatCrashCtx*>(exception_pointers);
    if (!c) return "HOST EXCEPTION: no exception information\n";
    return build_report(c, c, gettid());
}
#endif

std::string crash_report_path() { return g_path_given ? g_path : default_report_path(); }

uint32_t crash_exceptions_reported() { return g_reports.load(std::memory_order_relaxed); }

}  // namespace nxrt
