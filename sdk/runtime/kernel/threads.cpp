#include <algorithm>
#include "core/dev_env.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>

#include "kernel/kernel.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <csignal>
#include <pthread.h>
#include <sys/resource.h>
#endif

namespace kernel {

namespace {

thread_local ThreadRef t_current;
std::mutex g_threads_lock;
std::vector<ThreadRef> g_threads;
std::atomic<uint32_t> g_next_id{0x10};

// guest structures per thread
constexpr uint32_t kKpcrSize = 0x400;
constexpr uint32_t kEthreadSize = 0x200;

bool SetupGuestBlocks(Thread& t, uint32_t stack_size, uint32_t tls_size) {
    stack_size = std::max<uint32_t>(stack_size, 0x10000);
    // Reject implausible requests before any addition can wrap.
    if (stack_size > (64u << 20) || tls_size > (4u << 20)) return false;
    if (uint64_t(stack_size) + tls_size + 0x1000u > 0xFFFFFFFFull) return false;
    tls_size = (tls_size + 3) & ~3u;
    t.stack_top = mem::AllocStack(stack_size + tls_size + 0x1000);
    t.stack_size = stack_size;
    t.kpcr = mem::AllocSystem(kKpcrSize, 64);
    t.ethread = mem::AllocSystem(kEthreadSize, 64);
    if (!t.stack_top || !t.kpcr || !t.ethread) return false;
    // TLS sits at the top of the stack: StackBase + tls_index * 4 must equal TlsData
    t.tls = t.stack_top - tls_size;
    uint32_t k = t.kpcr;
    W32(k + 0x00, 0xFFFFFFFF);                  // NtTib.ExceptionList
    W32(k + 0x04, t.stack_top);                 // NtTib.StackBase
    W32(k + 0x08, t.stack_top - stack_size);    // NtTib.StackLimit
    W32(k + 0x18, k);                           // NtTib.Self
    W32(k + 0x1C, k);                           // SelfPcr
    W32(k + 0x20, k + 0x28);                    // Prcb
    G<uint8_t>(k + 0x24) = 0;                   // Irql
    W32(k + 0x28, t.ethread);                   // PrcbData.CurrentThread
    uint32_t e = t.ethread;
    G<uint8_t>(e + 0) = 6;                      // dispatcher type ThreadObject
    G<uint8_t>(e + 2) = uint8_t(kEthreadSize / 4);  // Header.Size in dwords
    W32(e + 0x1C, t.stack_top);                 // KTHREAD.StackBase
    W32(e + 0x20, t.stack_top - stack_size);    // KTHREAD.StackLimit
    W32(e + 0x28, t.tls);                       // KTHREAD.TlsData
    W32(e + 0x12C, t.id);                       // ETHREAD.UniqueThread
    return true;
}

// After a thread exits its stack and KPCR are dead. Keep the ETHREAD: guest handles may still
// reference the thread object (the same lifetime Windows gives it).
void ReleaseGuestStack(Thread& t) {
    if (t.stack_top) {
        mem::FreeStack(t.stack_top);
        t.stack_top = 0;
        t.stack_size = 0;
        t.tls = 0;
    }
    if (t.kpcr) {
        mem::FreeSystem(t.kpcr);
        t.kpcr = 0;
    }
}

void InitContext(Thread& t, X86Context& ctx) {
    std::memset(&ctx, 0, sizeof(ctx));
    ctx.esp = (t.tls & ~15u) - 16;
    ctx.fs_base = t.kpcr;
    ctx.fcw = 0x27F;  // x87 53 bit precision, exceptions masked
    ctx.mxcsr = 0x1F80;  // SSE exceptions masked, round to nearest
    ctx.thread_handle = 0;
    t.ctx = &ctx;
}

void Register(const ThreadRef& t) {
    std::lock_guard<std::mutex> lock(g_threads_lock);
    g_threads.push_back(t);
}

void Unregister(Thread* t) {
    std::lock_guard<std::mutex> lock(g_threads_lock);
    g_threads.erase(std::remove_if(g_threads.begin(), g_threads.end(), [t](const ThreadRef& r) { return r.get() == t; }),
                    g_threads.end());
}

void MarkExited(Thread& t, uint32_t code) {
    t.exit_code = code;
    std::lock_guard<std::mutex> lock(DispatchLock());
    SetSignal(t, 1);
    SignalChanged();
}

void NameHostThread(const char* name) {
#ifdef _WIN32
    wchar_t w[64];
    size_t i = 0;
    for (; name[i] && i < 63; i++) w[i] = wchar_t(name[i]);
    w[i] = 0;
    using Fn = HRESULT(WINAPI*)(HANDLE, PCWSTR);
    static Fn set = reinterpret_cast<Fn>(reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription")));
    if (set) set(GetCurrentThread(), w);
#else
    pthread_setname_np(pthread_self(), name);
#endif
}

#ifdef _WIN32
// Win32 ExitThread skips C++ cleanup, so it releases the entry closure explicitly.
thread_local std::function<void()>* t_host_closure = nullptr;
#endif

// recompiled code nests host frames as deep as the guest's calls, give it room
bool Spawn(std::function<void()> fn) {
    auto* f = new std::function<void()>(std::move(fn));
#ifdef _WIN32
    auto entry = [](void* p) -> DWORD {
        std::unique_ptr<std::function<void()>> g(static_cast<std::function<void()>*>(p));
        t_host_closure = static_cast<std::function<void()>*>(p);
        (*g)();
        t_host_closure = nullptr;
        return 0;
    };
    HANDLE h = ::CreateThread(nullptr, 64u << 20, entry, f, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr);
    if (!h) {
        delete f;
        return false;
    }
    ::CloseHandle(h);
#else
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64u << 20);
    pthread_t th;
    const int rc = pthread_create(&th, &attr, [](void* p) -> void* {
        // Give each guest thread its own signal stack so a host stack overflow still logs a crash report.
        struct AltStackGuard {
            std::unique_ptr<char[]> mem;
            bool active = false;
            AltStackGuard() : mem(new char[128 * 1024]) {
                stack_t ss{};
                ss.ss_sp = mem.get();
                ss.ss_size = 128 * 1024;
                active = sigaltstack(&ss, nullptr) == 0;
            }
            ~AltStackGuard() {
                if (active) {
                    stack_t off{};
                    off.ss_flags = SS_DISABLE;
                    sigaltstack(&off, nullptr);
                }
            }
        } alt_stack;
        std::unique_ptr<std::function<void()>> g(static_cast<std::function<void()>*>(p));
        (*g)();
        return nullptr;
    }, f);
    if (rc != 0) {
        delete f;
    } else {
        pthread_detach(th);
    }
    pthread_attr_destroy(&attr);
    if (rc != 0) return false;
#endif
    return true;
}

}  // namespace

// The title sets its own threads' priorities (0..31, higher wins) and expects them honoured: it lowers
// its streaming and AI workers so they cannot preempt the frame. Nothing carried that to the host until
// now, which on a 4-core handheld turns a background load into a dropped frame.
void SetHostPriority(int guest_priority) {
#ifdef _WIN32
    int p = THREAD_PRIORITY_NORMAL;
    if (guest_priority >= 26) p = THREAD_PRIORITY_HIGHEST;
    else if (guest_priority >= 20) p = THREAD_PRIORITY_ABOVE_NORMAL;
    else if (guest_priority >= 12) p = THREAD_PRIORITY_NORMAL;
    else if (guest_priority >= 6) p = THREAD_PRIORITY_BELOW_NORMAL;
    else p = THREAD_PRIORITY_LOWEST;
    ::SetThreadPriority(GetCurrentThread(), p);
    // the title's priority is a contract; Windows' dynamic boost would quietly undo it
    ::SetThreadPriorityBoost(GetCurrentThread(), TRUE);
#else
    // Nice values only go down without privileges, which is the direction that matters here.
    const int nice = guest_priority >= 20 ? 0 : guest_priority >= 12 ? 2 : guest_priority >= 6 ? 6 : 10;
    setpriority(PRIO_PROCESS, 0, nice);
#endif
}

Thread* Current() { return t_current.get(); }
ThreadRef CurrentRef() { return t_current; }
X86Context& CurrentContext() { return *t_current->ctx; }

// XBE_SERIAL_GUEST=1: emulate the Xbox's single CPU by letting only one guest thread execute guest code at a time.
// The lock is released for the whole of every HLE function, so kernel waits, file I/O and blocking calls still let
// other guest threads run (those calls are where the Xbox scheduler would switch threads anyway).
namespace {
std::mutex g_guest_run_lock;
thread_local int t_guest_run_depth = 0;
std::atomic<uint32_t> g_guest_run_holder{0};
std::atomic<int64_t> g_guest_run_since{0};
std::once_flag g_guest_watchdog_once;

int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void GuestRunWatchdog() {
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(5));
        const int64_t since = g_guest_run_since.load();
        if (!since) continue;
        const int64_t ms = NowMs() - since;
        if (ms >= 5000)
            LOGR("guest run lock held %lld ms by thread %X (serial guest mode)", (long long)ms, g_guest_run_holder.load());
    }
}
}  // namespace

bool GuestRunSerial() {
    static const bool on = [] {
        const char* v = DevEnv("XBE_SERIAL_GUEST");
        return v && *v && *v != '0';
    }();
    if (on) std::call_once(g_guest_watchdog_once, [] { std::thread(GuestRunWatchdog).detach(); });
    return on;
}

void GuestRunAcquire() {
    if (!GuestRunSerial()) return;
    if (t_guest_run_depth++ == 0) {
        g_guest_run_lock.lock();
        g_guest_run_holder = t_current ? t_current->id : 0;
        g_guest_run_since = NowMs();
    }
}

void GuestRunRelease() {
    if (!GuestRunSerial()) return;
    if (t_guest_run_depth > 0 && --t_guest_run_depth == 0) {
        g_guest_run_since = 0;
        g_guest_run_lock.unlock();
    }
}

HleRunScope::HleRunScope() : saved(0) {
    if (!GuestRunSerial() || t_guest_run_depth == 0) return;
    saved = t_guest_run_depth;
    t_guest_run_depth = 0;
    g_guest_run_since = 0;
    g_guest_run_lock.unlock();
}

HleRunScope::~HleRunScope() {
    if (!saved) return;
    g_guest_run_lock.lock();
    g_guest_run_holder = t_current ? t_current->id : 0;
    g_guest_run_since = NowMs();
    t_guest_run_depth = saved;
}

// Hardware write watchpoint (diagnostic). Debug registers are per host thread, so the watch is applied to
// every guest thread from a helper thread; threads started later apply it themselves.
namespace {
std::atomic<uint32_t> g_watch_addr{0};
std::atomic<uint32_t> g_watch_len{0};

void ApplyWatchToHostThread(const ThreadRef& thread, uint32_t guest_addr, uint32_t len) {
    const uint32_t host_tid = thread->host_tid.load();
#ifdef _WIN32
    if (!host_tid || !guest_addr) return;
    HANDLE h = OpenThread(SYNCHRONIZE | THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, host_tid);
    if (!h) return;
    if (WaitForSingleObject(h, 0) != WAIT_TIMEOUT || SuspendThread(h) == DWORD(-1)) {
        ::CloseHandle(h);
        return;
    }
    // The thread may have exited and its ID been reused before OpenThread. Its published
    // ID is cleared before exit, and a suspended thread cannot race this final ownership check.
    if (thread->host_tid.load() != host_tid) {
        ResumeThread(h);
        ::CloseHandle(h);
        return;
    }
    CONTEXT c{};
    c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
    if (GetThreadContext(h, &c)) {
        c.Dr0 = reinterpret_cast<uintptr_t>(g_base) + guest_addr;
        c.Dr6 = 0;
        c.Dr7 |= 0x1ull;                                   // L0: local enable for DR0
        c.Dr7 = (c.Dr7 & ~0x30000ull) | 0x10000ull;        // RW0 = write
        const uint64_t length = len >= 8 ? 2 : len >= 4 ? 3 : len >= 2 ? 1 : 0;
        c.Dr7 = (c.Dr7 & ~0xC0000ull) | (length << 18);    // LEN0
        SetThreadContext(h, &c);
    }
    ResumeThread(h);
    ::CloseHandle(h);
#endif
}

uint32_t HostThreadId() {
#ifdef _WIN32
    return uint32_t(GetCurrentThreadId());
#else
    return 0;
#endif
}
}  // namespace

bool GuestWatchActive() { return g_watch_addr.load() != 0; }
uint32_t GuestWatchAddress() { return g_watch_addr.load(); }

void InstallGuestWatch(uint32_t guest_addr, uint32_t len) {
#ifdef _WIN32
    if (!guest_addr || g_watch_addr.load() != 0) return;
    g_watch_addr = guest_addr;
    g_watch_len = len;
    std::thread([guest_addr, len] {
        // let the calling thread leave this function before it is suspended
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        for (const ThreadRef& t : Threads()) {
            ApplyWatchToHostThread(t, guest_addr, len);
        }
        LOGR("watch: hardware write watchpoint on guest %08X (%u bytes)", guest_addr, len);
    }).detach();
#endif
}

std::vector<ThreadRef> Threads() {
    std::lock_guard<std::mutex> lock(g_threads_lock);
    return g_threads;
}

struct StartInfo {
    uint32_t system_routine, start_routine, start_context;
};
static std::unordered_map<Thread*, StartInfo> g_start;
static std::mutex g_start_lock;

ThreadRef CreateThread(uint32_t stack_size, uint32_t tls_size, uint32_t system_routine, uint32_t start_routine,
                       uint32_t start_context, bool suspended) {
    auto t = std::make_shared<Thread>();
    t->id = g_next_id.fetch_add(4);
    if (!SetupGuestBlocks(*t, stack_size, tls_size)) {
        if (t->stack_top) mem::FreeStack(t->stack_top);
        if (t->kpcr) mem::FreeSystem(t->kpcr);
        if (t->ethread) mem::FreeSystem(t->ethread);
        return nullptr;
    }
    Bind(t, t->ethread);
    if (suspended) t->suspend = 1;
    std::lock_guard<std::mutex> lock(g_start_lock);
    g_start[t.get()] = {system_routine, start_routine, start_context};
    return t;
}

bool StartThread(ThreadRef t) {
    Register(t);
    const bool started = Spawn([t] {
        t_current = t;
        t->host_tid = HostThreadId();
        if (GuestWatchActive()) {
            const uint32_t addr = g_watch_addr.load(), len = g_watch_len.load();
            std::thread([t, addr, len] { ApplyWatchToHostThread(t, addr, len); }).detach();
        }
        char name[32];
        std::snprintf(name, sizeof(name), "guest %X", t->id);
        NameHostThread(name);
        if (t->priority) SetHostPriority(t->priority);
        X86Context ctx;
        InitContext(*t, ctx);
        {
            std::unique_lock<std::mutex> lock(t->apc_lock);
            t->resume_cv.wait(lock, [&] { return t->suspend.load() <= 0; });
        }
        StartInfo si;
        {
            std::lock_guard<std::mutex> lock(g_start_lock);
            si = g_start[t.get()];
            g_start.erase(t.get());
        }
        LOGI("thread %X starts at %08X (%08X, %08X)", t->id, si.system_routine ? si.system_routine : si.start_routine,
             si.start_routine, si.start_context);
        uint32_t code;
        if (si.system_routine)
            code = CallGuest(ctx, si.system_routine, {si.start_routine, si.start_context});
        else
            code = CallGuest(ctx, si.start_routine, {si.start_context});
        LOGI("thread %X returned %08X", t->id, code);
        MarkExited(*t, code);
        ReleaseGuestStack(*t);
        Unregister(t.get());
        t->host_tid.store(0);
        t_current.reset();
    });
    if (!started) {
        LOGE("thread %X could not start", t->id);
        Unregister(t.get());
        if (t->ethread) Unbind(t->ethread);
        ReleaseGuestStack(*t);
        if (t->ethread) {
            mem::FreeSystem(t->ethread);
            t->ethread = 0;
        }
        return false;
    }
    return true;
}

void StartHostThread(const char* name, std::function<void(X86Context&)> fn) {
    auto t = std::make_shared<Thread>();
    t->id = g_next_id.fetch_add(4);
    if (!SetupGuestBlocks(*t, 0x20000, 0x100)) {
        if (t->stack_top) mem::FreeStack(t->stack_top);
        if (t->kpcr) mem::FreeSystem(t->kpcr);
        if (t->ethread) mem::FreeSystem(t->ethread);
        return;
    }
    Bind(t, t->ethread);
    std::string n = name;
    if (!Spawn([t, fn, n] {
        t_current = t;
        t->host_tid = HostThreadId();
        if (GuestWatchActive()) {
            const uint32_t addr = g_watch_addr.load(), len = g_watch_len.load();
            std::thread([t, addr, len] { ApplyWatchToHostThread(t, addr, len); }).detach();
        }
        NameHostThread(n.c_str());
        X86Context ctx;
        InitContext(*t, ctx);
        fn(ctx);
        ReleaseGuestStack(*t);
        t->host_tid.store(0);
        t_current.reset();
    })) {
        LOGE("host thread %s could not start", name);
        Unbind(t->ethread);
        ReleaseGuestStack(*t);
        if (t->ethread) {
            mem::FreeSystem(t->ethread);
            t->ethread = 0;
        }
    }
}

void ExitThread(uint32_t code) {
    Thread* t = Current();
    if (t) {
        LOGI("thread %X exits with %08X", t->id, code);
        MarkExited(*t, code);
        ReleaseGuestStack(*t);
        t->host_tid.store(0);
        Unregister(t);
    }
    t_current.reset();
#ifdef _WIN32
    if (t_host_closure) {
        delete t_host_closure;
        t_host_closure = nullptr;
    }
    ::ExitThread(code);
#else
    pthread_exit(nullptr);
#endif
}

void Resume(Thread& t) {
    std::lock_guard<std::mutex> lock(t.apc_lock);
    if (t.suspend > 0) t.suspend--;
    t.resume_cv.notify_all();
}

uint32_t Suspend(Thread& t) {
    uint32_t prev = uint32_t(t.suspend++);
    if (&t == Current()) SuspendPoint();
    return prev;
}

void SuspendPoint() {
    Thread* t = Current();
    if (!t || t->suspend.load() <= 0) return;
    std::unique_lock<std::mutex> lock(t->apc_lock);
    t->resume_cv.wait(lock, [&] { return t->suspend.load() <= 0; });
}

void QueueApc(Thread& t, uint32_t routine, uint32_t a1, uint32_t a2, uint32_t a3) {
    {
        std::lock_guard<std::mutex> lock(t.apc_lock);
        t.apcs.push_back({routine, a1, a2, a3});
    }
    std::lock_guard<std::mutex> lock(DispatchLock());
    SignalChanged();
}

bool RunApcs(Thread& t) {
    bool ran = false;
    for (;;) {
        std::array<uint32_t, 4> a;
        {
            std::lock_guard<std::mutex> lock(t.apc_lock);
            if (t.apcs.empty()) break;
            a = t.apcs.front();
            t.apcs.pop_front();
        }
        // An APC interrupts the thread rather than making a title-level function
        // call. Restore its complete processor state on normal return, including
        // live x87/SIMD values, flags and control registers. CallGuest deliberately
        // saves only the general registers for ordinary host-to-guest calls.
        const X86Context interrupted = *t.ctx;
        CallGuest(*t.ctx, a[0], {a[1], a[2], a[3]});
        *t.ctx = interrupted;
        ran = true;
    }
    return ran;
}

}  // namespace kernel
