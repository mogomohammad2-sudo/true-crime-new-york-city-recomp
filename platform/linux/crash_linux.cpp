// Linux crash and hang reports. Windows writes a minidump (sdk/runtime/app/main.cpp); Linux had no handler
// at all, so a fault or a freeze ended the log mid-line with nothing to go on. This adds:
//
// - fatal signals (SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP): the signal, the host registers and
//   backtrace as module+offset (symbolise against the unstripped build with the logged build-id), the faulting
//   guest thread's registers and stack, and the guest pages around the fault in CrashDumps/ beside the
//   executable, plus a durable CrashDumps/crash-<stamp>.txt report. Then the default action runs, so the exit
//   status and any core dump are unchanged.
// - a hang watchdog: when no frame has been presented for kStallSeconds (and the Deck is not suspended), every
//   guest thread's stack and every host thread's backtrace go to the log and CrashDumps/hang-<stamp>.txt.
// - SIGQUIT (pkill -QUIT TrueCrimeNYC): the same thread report on demand, and the game keeps running.
//
// Everything goes to the normal log (logs/tcnyc.log) and CrashDumps/; error lines are flushed as they are written.

#include "crash_linux.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <string>
#include <thread>

#include <dirent.h>
#include <dlfcn.h>
#include <elf.h>
#include <execinfo.h>
#include <link.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

#include "app/app.h"
#include "core/log.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "xdk/d3d8.h"

namespace app {
bool Suspended();  // app_sdl.cpp: the Deck is suspended
}

namespace {

constexpr int kMaxFrames = 48;

#ifdef TCNYC_VERSION
constexpr const char *kVersion = TCNYC_VERSION;
#else
constexpr const char *kVersion = "unknown";
#endif
#if defined(TCNYC_PAL_EU)
constexpr const char *kRegion = "PAL-EU";
#elif defined(TCNYC_PAL)
constexpr const char *kRegion = "PAL";
#else
constexpr const char *kRegion = "NTSC";
#endif
#if defined(TCNYC_DEV_TOOLS)
constexpr const char *kBuildKind = "dev";
#else
constexpr const char *kBuildKind = "release";
#endif

std::filesystem::path g_crash_dir;
std::atomic<int> g_stall_seconds{10};
std::atomic<bool> g_watchdog_started{false};
std::atomic<long> g_fatal_tid{0};

const char *SignalName(int sig) {
    switch (sig) {
        case SIGSEGV: return "SIGSEGV";
        case SIGBUS: return "SIGBUS";
        case SIGILL: return "SIGILL";
        case SIGFPE: return "SIGFPE";
        case SIGABRT: return "SIGABRT";
        case SIGTRAP: return "SIGTRAP";
        default: return "signal";
    }
}

[[noreturn]] void TerminateDefault(int sig) {
    std::signal(sig, SIG_DFL);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, sig);
    pthread_sigmask(SIG_UNBLOCK, &set, nullptr);
    raise(sig);
    _exit(128 + sig);
}

// "TrueCrimeNYC+0x1234 (symbol+0x10)" for a host address
std::string Where(const void *address) {
    char out[512];
    Dl_info info{};
    if (address && dladdr(address, &info) && info.dli_fname) {
        const char *slash = std::strrchr(info.dli_fname, '/');
        const char *module = slash ? slash + 1 : info.dli_fname;
        const auto offset = uintptr_t(address) - uintptr_t(info.dli_fbase);
        if (info.dli_sname)
            std::snprintf(out, sizeof(out), "%s+0x%zx (%s+0x%zx)", module, size_t(offset), info.dli_sname,
                          size_t(uintptr_t(address) - uintptr_t(info.dli_saddr)));
        else
            std::snprintf(out, sizeof(out), "%s+0x%zx", module, size_t(offset));
    } else {
        std::snprintf(out, sizeof(out), "%p", address);
    }
    return out;
}

std::string Stamp() {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    localtime_r(&now, &tm);
    char text[32];
    std::strftime(text, sizeof(text), "%Y.%m.%d_%H.%M.%S", &tm);
    return text;
}

std::FILE *OpenReportFile(const char *prefix, const std::string &stamp) {
    if (g_crash_dir.empty()) return nullptr;
    std::error_code ec;
    std::filesystem::create_directories(g_crash_dir, ec);
    const auto path = g_crash_dir / (std::string(prefix) + stamp + ".txt");
    return std::fopen(path.c_str(), "w");
}

// the guest pages a fault report needs: around the faulting address and the faulting thread's stack
void DumpGuestPages(const kernel::Thread &thread, const void *fault, const std::string &stamp) {
    if (g_crash_dir.empty()) return;
    std::error_code ec;
    std::filesystem::create_directories(g_crash_dir, ec);
    const std::string base = (g_crash_dir / ("guest-" + stamp)).string();
    auto dump = [&](const char *suffix, uint32_t va, uint32_t len) {
        const std::filesystem::path path = base + suffix;
        if (kernel::DumpGuestRegion(va, len, path)) {
            LOGE("  guest dump %s at %08X (%u bytes)", path.c_str(), va, len);
        } else {
            std::error_code rm_ec;
            std::filesystem::remove(path, rm_ec);
        }
    };
    const uintptr_t g = uintptr_t(kernel::g_base);
    if (fault && g && uintptr_t(fault) >= g && uintptr_t(fault) - g < 0x100000000ull) {
        const uint32_t guest = uint32_t(uintptr_t(fault) - g);
        if (guest >= 0x4000u) {
            const uint32_t start = (guest & ~0xFFFu) - 0x3000u;
            const uint32_t len = uint32_t(std::min<uint64_t>(0x6000ull, 0x100000000ull - start));
            dump("-fault.bin", start, len);
        }
    }
    const uint32_t esp_page = thread.ctx->esp & ~0xFFFu;
    // x86 stacks grow downward, so live caller frames sit above esp.
    if (thread.stack_top && thread.stack_size && thread.stack_top >= thread.stack_size &&
        thread.ctx->esp >= thread.stack_top - thread.stack_size && thread.ctx->esp <= thread.stack_top) {
        const uint32_t bottom = thread.stack_top - thread.stack_size;
        const uint32_t start = esp_page > bottom + 0x4000u ? esp_page - 0x4000u : bottom;
        const uint32_t end = uint32_t(std::min<uint64_t>(thread.stack_top, uint64_t(esp_page) + 0x20000ull));
        if (end > start) dump("-stack.bin", start, end - start);
    } else if (esp_page >= 0x4000u) {
        const uint32_t start = esp_page - 0x4000u;
        const uint32_t len = uint32_t(std::min<uint64_t>(0x24000ull, 0x100000000ull - start));
        dump("-stack.bin", start, len);
    }
}

void LogHostBacktrace(void *const *frames, int count) {
    for (int i = 0; i < count; ++i) LOGE("  host %02d %s", i, Where(frames[i]).c_str());
}

void OnFatal(int sig, siginfo_t *info, void *context) {
    const long self = long(syscall(SYS_gettid));
    long expected = 0;
    if (!g_fatal_tid.compare_exchange_strong(expected, self, std::memory_order_acq_rel)) {
        if (expected == self) TerminateDefault(sig);  // recursive fault while reporting on this thread
        // Another thread crashed first: let it finish flushing the report before the process dies.
        for (int i = 0; i < 200; ++i) {
            const timespec pause{0, 10 * 1000 * 1000};
            nanosleep(&pause, nullptr);
        }
        TerminateDefault(sig);
    }
    logx::EnterCrashMode();
    const std::string stamp = Stamp();
    std::FILE *report = OpenReportFile("crash-", stamp);
    if (report) logx::SetCrashMirror(report);
    LOGE("linux crash: version %s (%s %s), build-id %s", kVersion, kRegion, kBuildKind, linux_crash::BuildId());
    const auto *uc = static_cast<const ucontext_t *>(context);
#if defined(__x86_64__)
    const void *pc = uc ? reinterpret_cast<const void *>(uc->uc_mcontext.gregs[REG_RIP]) : nullptr;
#else
    const void *pc = nullptr;
#endif
    // si_code <= 0: sent by kill/raise/abort, so si_addr is not an address (abort() is the game's own guest trap
    // or a failed check, whose message is just above in the log)
    const bool sent = !info || info->si_code <= 0;
    const void *fault = sent ? nullptr : info->si_addr;
    const char *access = "";
#if defined(__x86_64__)
    if (!sent && uc && (sig == SIGSEGV || sig == SIGBUS)) {
        const greg_t err = uc->uc_mcontext.gregs[REG_ERR];
        access = (err & 0x10) ? " (exec)" : ((err & 0x2) ? " (write)" : " (read)");
    }
#endif
    if (sent)
        LOGE("linux crash: signal %d (%s), sent by pid %ld, at %s, host thread %ld", sig, SignalName(sig),
             info ? long(info->si_pid) : 0L, Where(pc).c_str(), self);
    else
        LOGE("linux crash: signal %d (%s)%s, code %d, at %s, fault address %p, host thread %ld", sig, SignalName(sig),
             access, info->si_code, Where(pc).c_str(), fault, self);
#if defined(__x86_64__)
    if (uc) {
        const auto &r = uc->uc_mcontext.gregs;
        LOGE("  host rip %016llx rsp %016llx rbp %016llx rax %016llx rbx %016llx rcx %016llx",
             (unsigned long long)r[REG_RIP], (unsigned long long)r[REG_RSP], (unsigned long long)r[REG_RBP],
             (unsigned long long)r[REG_RAX], (unsigned long long)r[REG_RBX], (unsigned long long)r[REG_RCX]);
        LOGE("  host rdx %016llx rsi %016llx rdi %016llx r8  %016llx r9  %016llx r10 %016llx",
             (unsigned long long)r[REG_RDX], (unsigned long long)r[REG_RSI], (unsigned long long)r[REG_RDI],
             (unsigned long long)r[REG_R8], (unsigned long long)r[REG_R9], (unsigned long long)r[REG_R10]);
        LOGE("  host r11 %016llx r12 %016llx r13 %016llx r14 %016llx r15 %016llx err %llx",
             (unsigned long long)r[REG_R11], (unsigned long long)r[REG_R12], (unsigned long long)r[REG_R13],
             (unsigned long long)r[REG_R14], (unsigned long long)r[REG_R15], (unsigned long long)r[REG_ERR]);
    }
#endif
    const uintptr_t g = uintptr_t(kernel::g_base);
    const bool guest_address = !sent && (sig == SIGSEGV || sig == SIGBUS) && g && uintptr_t(fault) >= g &&
                               uintptr_t(fault) - g < 0x100000000ull;
    if (guest_address) {
        const uint32_t guest = uint32_t(uintptr_t(fault) - g);
        LOGE("  guest address %08X", guest);
        mem::DescribeFree(guest);
    }
    void *frames[kMaxFrames];
    LogHostBacktrace(frames, backtrace(frames, kMaxFrames));
    if (kernel::Thread *t = kernel::Current(); t && t->ctx) {
        LOGE("  guest thread %X", t->id);
        kernel::LogGuestStack(*t->ctx, 256, t);
        DumpGuestPages(*t, guest_address ? fault : nullptr, stamp);
    } else {
        LOGE("  not a guest thread");
    }
    LOGE("linux crash: please attach logs/%s.log and CrashDumps/ (including crash-%s.txt)", app::kGame.log,
         stamp.c_str());
    if (report) {
        logx::ClearCrashMirrorIf(report);
        std::fflush(report);
        std::fclose(report);
    }
    TerminateDefault(sig);
}

// ---- thread reports (hang watchdog and SIGQUIT) ----

// one host thread's backtrace, taken in that thread by ReportSignal() and formatted by the watchdog
struct Slot {
    std::atomic<long> target_tid{0};
    std::atomic<int> state{0};  // 0 idle, 1 waiting, 2 writing, 3 done
    int count = 0;
    void *frames[kMaxFrames];
};
Slot g_slot;

int ReportSignal() {
    static const int sig = SIGRTMIN + 5;  // the samplers own SIGPROF and SIGRTMIN + 2
    return sig;
}

void OnReport(int, siginfo_t *, void *) {
    const int saved = errno;
    const long self = long(syscall(SYS_gettid));
    if (self == g_slot.target_tid.load(std::memory_order_acquire)) {
        int expected = 1;
        if (g_slot.state.compare_exchange_strong(expected, 2, std::memory_order_acq_rel)) {
            g_slot.count = backtrace(g_slot.frames, kMaxFrames);
            g_slot.state.store(3, std::memory_order_release);
        }
    }
    errno = saved;
}

std::string ThreadName(const char *tid) {
    char path[320], name[64] = "";
    std::snprintf(path, sizeof(path), "/proc/self/task/%s/comm", tid);
    if (FILE *f = std::fopen(path, "r")) {
        if (std::fgets(name, sizeof(name), f)) name[std::strcspn(name, "\n")] = 0;
        std::fclose(f);
    }
    return name;
}

bool SignalBlockedInThread(const char *tid, int sig) {
    if (sig <= 0 || sig > 64) return false;
    char path[320];
    std::snprintf(path, sizeof(path), "/proc/self/task/%s/status", tid);
    FILE *f = std::fopen(path, "r");
    if (!f) return false;
    char line[256];
    bool blocked = false;
    while (std::fgets(line, sizeof(line), f)) {
        if (std::strncmp(line, "SigBlk:", 7) == 0) {
            const uint64_t mask = std::strtoull(line + 7, nullptr, 16);
            blocked = (mask & (1ull << (sig - 1))) != 0;
            break;
        }
    }
    std::fclose(f);
    return blocked;
}

std::string ThreadWchan(const char *tid) {
    char path[320], wchan[128] = "";
    std::snprintf(path, sizeof(path), "/proc/self/task/%s/wchan", tid);
    if (FILE *f = std::fopen(path, "r")) {
        if (std::fgets(wchan, sizeof(wchan), f)) wchan[std::strcspn(wchan, "\r\n")] = 0;
        std::fclose(f);
    }
    return wchan;
}

void ReportThreads(const char *why) {
    if (g_fatal_tid.load(std::memory_order_acquire) != 0) return;
    const std::string stamp = Stamp();
    std::FILE *report = OpenReportFile("hang-", stamp);
    if (report) logx::SetCrashMirror(report);
    LOGE("linux threads (%s): version %s (%s %s), build-id %s", why, kVersion, kRegion, kBuildKind,
         linux_crash::BuildId());
    for (const auto &t : kernel::Threads()) {
        if (g_fatal_tid.load(std::memory_order_acquire) != 0) break;
        if (t->ctx) {
            LOGE("guest thread %X", t->id);
            kernel::LogGuestStack(*t->ctx, 48, t.get());
        }
    }
    const long self = long(syscall(SYS_gettid));
    const int report_sig = ReportSignal();
    if (DIR *dir = opendir("/proc/self/task")) {
        while (const dirent *entry = readdir(dir)) {
            if (g_fatal_tid.load(std::memory_order_acquire) != 0) break;
            if (entry->d_name[0] == '.') continue;
            const long tid = std::strtol(entry->d_name, nullptr, 10);
            if (tid <= 0 || tid == self) continue;
            const std::string name = ThreadName(entry->d_name);
            if (SignalBlockedInThread(entry->d_name, report_sig)) {
                const std::string wchan = ThreadWchan(entry->d_name);
                if (!wchan.empty() && wchan != "0")
                    LOGE("host thread %ld %s: signal blocked (wchan %s)", tid, name.c_str(), wchan.c_str());
                else
                    LOGE("host thread %ld %s: signal blocked", tid, name.c_str());
                continue;
            }
            if (g_slot.state.load(std::memory_order_acquire) == 2) break;
            g_slot.target_tid.store(tid, std::memory_order_release);
            g_slot.count = 0;
            g_slot.state.store(1, std::memory_order_release);
            if (syscall(SYS_tgkill, getpid(), tid, report_sig) != 0) {
                int expected = 1;
                g_slot.state.compare_exchange_strong(expected, 0, std::memory_order_acq_rel);
                g_slot.target_tid.store(0, std::memory_order_release);
                continue;
            }
            for (int i = 0; i < 50 && g_slot.state.load(std::memory_order_acquire) != 3; ++i)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            if (g_slot.state.load(std::memory_order_acquire) != 3) {
                int expected = 1;
                if (!g_slot.state.compare_exchange_strong(expected, 0, std::memory_order_acq_rel) && expected == 2) {
                    for (int i = 0; i < 100 && g_slot.state.load(std::memory_order_acquire) != 3; ++i)
                        std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
            }
            const int st = g_slot.state.load(std::memory_order_acquire);
            if (st == 3) {
                LOGE("host thread %ld %s", tid, name.c_str());
                // skip the report handler and the signal trampoline
                const int skip = g_slot.count > 2 ? 2 : 0;
                LogHostBacktrace(g_slot.frames + skip, g_slot.count - skip);
                g_slot.target_tid.store(0, std::memory_order_release);
                g_slot.state.store(0, std::memory_order_release);
            } else {
                const std::string wchan = ThreadWchan(entry->d_name);
                if (!wchan.empty() && wchan != "0")
                    LOGE("host thread %ld %s: no answer (wchan %s)", tid, name.c_str(), wchan.c_str());
                else
                    LOGE("host thread %ld %s: no answer (blocked in the kernel with signals held?)", tid,
                         name.c_str());
                g_slot.target_tid.store(0, std::memory_order_release);
                if (st == 2) break;  // handler still writing after 150 ms; do not reuse g_slot
                g_slot.state.store(0, std::memory_order_release);
            }
        }
        closedir(dir);
    }
    LOGE("linux threads: end of report (saved CrashDumps/hang-%s.txt)", stamp.c_str());
    if (report) {
        logx::ClearCrashMirrorIf(report);
        std::fflush(report);
        std::fclose(report);
    }
}

void Watchdog() {
    pthread_setname_np(pthread_self(), "watchdog");
    sigset_t quit;
    sigemptyset(&quit);
    sigaddset(&quit, SIGQUIT);
    uint32_t last_present = d3d::PresentCount();
    auto last_progress = std::chrono::steady_clock::now();
    bool reported = false;
    while (g_fatal_tid.load(std::memory_order_acquire) == 0) {
        const timespec second{1, 0};
        if (sigtimedwait(&quit, nullptr, &second) == SIGQUIT) ReportThreads("SIGQUIT");
        if (g_fatal_tid.load(std::memory_order_acquire) != 0) break;
        const auto now = std::chrono::steady_clock::now();
        const uint32_t present = d3d::PresentCount();
        if (present != last_present || app::Suspended() || present == 0) {
            if (reported) {
                const int elapsed = int(std::chrono::duration_cast<std::chrono::seconds>(now - last_progress).count());
                LOGR("linux: frames again after %d s", elapsed);
            }
            last_present = present;
            last_progress = now;
            reported = false;
            continue;
        }
        const int stall = int(std::chrono::duration_cast<std::chrono::seconds>(now - last_progress).count());
        const int threshold = std::max(1, g_stall_seconds.load(std::memory_order_relaxed));
        if (stall >= threshold && !reported) {
            reported = true;
            char why[64];
            std::snprintf(why, sizeof(why), "no frame presented for %d s", stall);
            ReportThreads(why);
        }
    }
}

}  // namespace

namespace app {
void InstallCrashHandler() { linux_crash::Install(); }
}  // namespace app

namespace linux_crash {

const char *BuildId() {
    static const char *id = []() -> const char * {
        static char buf[129] = "unknown";
        dl_iterate_phdr(
            [](struct dl_phdr_info *info, size_t, void *data) -> int {
                if (!info || !info->dlpi_name || info->dlpi_name[0] != '\0') return 0;
                char *out = static_cast<char *>(data);
                for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i) {
                    const ElfW(Phdr) &ph = info->dlpi_phdr[i];
                    if (ph.p_type != PT_NOTE) continue;
                    const auto *ptr = reinterpret_cast<const uint8_t *>(info->dlpi_addr + ph.p_vaddr);
                    const uint8_t *end = ptr + ph.p_memsz;
                    while (ptr + sizeof(ElfW(Nhdr)) <= end) {
                        ElfW(Nhdr) nhdr;
                        std::memcpy(&nhdr, ptr, sizeof(nhdr));
                        const size_t name_off = sizeof(nhdr);
                        const size_t desc_off = name_off + ((nhdr.n_namesz + 3u) & ~size_t(3u));
                        const size_t next_off = desc_off + ((nhdr.n_descsz + 3u) & ~size_t(3u));
                        if (next_off > size_t(end - ptr)) break;
                        if (nhdr.n_type == NT_GNU_BUILD_ID && nhdr.n_namesz == 4 &&
                            std::memcmp(ptr + name_off, "GNU\0", 4) == 0 && nhdr.n_descsz > 0) {
                            const size_t n = std::min<size_t>(nhdr.n_descsz, 64);
                            const uint8_t *desc = ptr + desc_off;
                            static constexpr char kHex[] = "0123456789abcdef";
                            for (size_t j = 0; j < n; ++j) {
                                out[j * 2] = kHex[desc[j] >> 4];
                                out[j * 2 + 1] = kHex[desc[j] & 0xF];
                            }
                            out[n * 2] = '\0';
                            return 1;
                        }
                        ptr += next_off;
                    }
                }
                return 0;
            },
            buf);
        return buf;
    }();
    return id;
}

// Before any thread starts: SIGQUIT stays blocked in every thread so only the watchdog takes it.
void BlockQuit() {
    sigset_t quit;
    sigemptyset(&quit);
    sigaddset(&quit, SIGQUIT);
    pthread_sigmask(SIG_BLOCK, &quit, nullptr);
}

void Install() {
    g_crash_dir = app::ExeDir() / "CrashDumps";
    (void)BuildId();
    (void)ReportSignal();
    static bool warmed = false;
    if (!warmed) {
        warmed = true;
        // backtrace() loads libgcc on first use; do that now, not inside a signal handler
        void *warm[2];
        backtrace(warm, 2);
        // the main thread's handler runs on its own stack, so a stack overflow there is still reported
        static char alt[128 * 1024];
        stack_t ss{};
        ss.ss_sp = alt;
        ss.ss_size = sizeof(alt);
        sigaltstack(&ss, nullptr);
    }
    struct sigaction sa {};
    sa.sa_sigaction = OnFatal;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    for (int sig : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP}) sigaction(sig, &sa, nullptr);
    struct sigaction report {};
    report.sa_sigaction = OnReport;
    report.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&report.sa_mask);
    sigaction(ReportSignal(), &report, nullptr);
}

// once the game runs: the hang watchdog and the SIGQUIT report
void StartWatchdog() {
    if (!g_watchdog_started.exchange(true, std::memory_order_acq_rel)) std::thread(Watchdog).detach();
}

void SetStallSecondsForTest(int seconds) { g_stall_seconds.store(seconds, std::memory_order_relaxed); }

}  // namespace linux_crash
