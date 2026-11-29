#include "crash_linux.h"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <sys/mman.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "kernel/kernel.h"
#include "xdk/d3d8.h"

namespace fs = std::filesystem;

namespace {

fs::path g_test_dir;
std::atomic<uint32_t> g_present_count{0};
kernel::ThreadRef g_current_thread;
std::vector<kernel::ThreadRef> g_threads;
X86Context g_ctx{};

constexpr uint32_t kGuestMapSize = 0x200000u;
constexpr uint32_t kStackBottom = 0x040000u;
constexpr uint32_t kStackSize = 0x020000u;
constexpr uint32_t kStackTop = kStackBottom + kStackSize;
constexpr uint32_t kPreFaultStart = 0x100000u;
constexpr uint32_t kFaultPage = 0x104000u;
constexpr uint32_t kPostFaultStart = 0x105000u;
constexpr uint32_t kPostFaultEnd = 0x108000u;

bool IsTestPageCommitted(uint32_t va) {
    return (va >= kStackBottom && va < kStackTop) ||
           (va >= kPreFaultStart && va < kFaultPage) ||
           (va >= kPostFaultStart && va < kPostFaultEnd);
}

std::string ReadText(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), {});
}

fs::path FindFile(const fs::path& dir, const std::string& prefix, const std::string& suffix) {
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.size() >= prefix.size() + suffix.size() &&
            name.compare(0, prefix.size(), prefix) == 0 &&
            name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0) {
            return entry.path();
        }
    }
    return {};
}

bool SetupGuestMemory() {
    void* base = mmap(nullptr, kGuestMapSize, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) return false;
    kernel::g_base = static_cast<uint8_t*>(base);
    if (mprotect(kernel::g_base + kStackBottom, kStackSize, PROT_READ | PROT_WRITE) != 0) return false;
    if (mprotect(kernel::g_base + kPreFaultStart, kFaultPage - kPreFaultStart, PROT_READ | PROT_WRITE) != 0)
        return false;
    if (mprotect(kernel::g_base + kPostFaultStart, kPostFaultEnd - kPostFaultStart, PROT_READ | PROT_WRITE) != 0)
        return false;
    std::memset(kernel::g_base + kStackBottom, 0xA5, kStackSize);
    std::memset(kernel::g_base + kPreFaultStart, 0x5A, kFaultPage - kPreFaultStart);

    auto t = std::make_shared<kernel::Thread>();
    t->id = 0x14;
    t->stack_top = kStackTop;
    t->stack_size = kStackSize;
    std::memset(&g_ctx, 0, sizeof(g_ctx));
    g_ctx.esp = kStackTop - 0x1000u;
    g_ctx.ebp = kStackTop - 0x800u;
    t->ctx = &g_ctx;
    g_current_thread = t;
    g_threads.push_back(t);
    return true;
}

void InitChildPaths(const fs::path& dir) {
    g_test_dir = dir;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    logx::Init(dir / "logs", "tcnyc", false);
}

bool WaitForFileContaining(const fs::path& dir, const std::string& prefix, const std::string& suffix,
                           const std::string& needle, int timeout_ms, fs::path* found_out = nullptr) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        const fs::path f = FindFile(dir, prefix, suffix);
        if (!f.empty() && ReadText(f).find(needle) != std::string::npos) {
            if (found_out) *found_out = f;
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

int RunForked(const fs::path& dir, int (*child_fn)(const fs::path&), int* status_out) {
    std::fflush(nullptr);
    const pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        const int rc = child_fn(dir);
        std::fflush(nullptr);
        _exit(rc);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) return -1;
    *status_out = st;
    return 0;
}

int ChildGuestSegv(const fs::path& dir) {
    InitChildPaths(dir);
    if (!SetupGuestMemory()) return 10;
    linux_crash::Install();
    volatile uint32_t* bad = reinterpret_cast<volatile uint32_t*>(kernel::g_base + kFaultPage + 0x10u);
    std::atomic_signal_fence(std::memory_order_seq_cst);
    *bad = 0x12345678u;
    return 11;
}

int ChildAbort(const fs::path& dir) {
    InitChildPaths(dir);
    linux_crash::Install();
    std::abort();
    return 11;
}

int ChildWatchdogStall(const fs::path& dir) {
    InitChildPaths(dir);
    if (!SetupGuestMemory()) return 10;
    linux_crash::SetStallSecondsForTest(1);
    g_present_count.store(1, std::memory_order_relaxed);
    linux_crash::BlockQuit();
    linux_crash::Install();
    linux_crash::StartWatchdog();

    fs::path report;
    if (!WaitForFileContaining(dir / "CrashDumps", "hang-", ".txt", "linux threads: end of report", 5000, &report))
        return 20;
    if (ReadText(report).find("no frame presented for") == std::string::npos) return 21;

    g_present_count.store(2, std::memory_order_relaxed);
    if (!WaitForFileContaining(dir / "logs", "tcnyc", ".log", "linux: frames again after", 3000)) return 22;
    return 0;
}

bool TestGuestSegv(const fs::path& root) {
    const fs::path dir = root / "segv";
    int st = 0;
    if (RunForked(dir, ChildGuestSegv, &st) != 0) return false;
    if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGSEGV) return false;

    const std::string log_text = ReadText(FindFile(dir / "logs", "tcnyc", ".log"));
    const fs::path report = FindFile(dir / "CrashDumps", "crash-", ".txt");
    const fs::path fault_bin = FindFile(dir / "CrashDumps", "guest-", "-fault.bin");
    const fs::path stack_bin = FindFile(dir / "CrashDumps", "guest-", "-stack.bin");
    if (report.empty() || fault_bin.empty() || stack_bin.empty()) return false;

    std::error_code ec;
    if (fs::file_size(fault_bin, ec) == 0 || ec) return false;
    if (fs::file_size(stack_bin, ec) == 0 || ec) return false;

    const std::string report_text = ReadText(report);
    for (const std::string* text : {&log_text, &report_text}) {
        if (text->find("linux crash: signal 11 (SIGSEGV) (write)") == std::string::npos) return false;
        if (text->find("guest address 00104010") == std::string::npos) return false;
        if (text->find("build-id ") == std::string::npos || text->find("build-id unknown") != std::string::npos)
            return false;
        if (text->find("host 00 ") == std::string::npos) return false;
        if (text->find("guest thread 14") == std::string::npos) return false;
    }
    return true;
}

bool TestAbort(const fs::path& root) {
    const fs::path dir = root / "abort";
    int st = 0;
    if (RunForked(dir, ChildAbort, &st) != 0) return false;
    if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGABRT) return false;

    const std::string log_text = ReadText(FindFile(dir / "logs", "tcnyc", ".log"));
    const fs::path report = FindFile(dir / "CrashDumps", "crash-", ".txt");
    if (report.empty()) return false;
    const std::string report_text = ReadText(report);
    for (const std::string* text : {&log_text, &report_text}) {
        if (text->find("linux crash: signal 6 (SIGABRT)") == std::string::npos) return false;
        if (text->find("host 00 ") == std::string::npos) return false;
        if (text->find("not a guest thread") == std::string::npos) return false;
    }
    return true;
}

bool TestSigquitAndBlockedWorker(const fs::path& root) {
    const fs::path dir = root / "sigquit";
    int pipefd[2]{-1, -1};
    if (pipe(pipefd) != 0) return false;

    std::fflush(nullptr);
    const pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return false;
    }
    if (pid == 0) {
        close(pipefd[0]);
        InitChildPaths(dir);
        if (!SetupGuestMemory()) _exit(10);
        linux_crash::SetStallSecondsForTest(60);
        g_present_count.store(1, std::memory_order_relaxed);
        linux_crash::BlockQuit();
        linux_crash::Install();

        std::atomic<bool> stop{false};
        std::atomic<bool> blocked_ready{false};
        std::thread normal_worker([&] {
            pthread_setname_np(pthread_self(), "normal-worker");
            while (!stop.load(std::memory_order_relaxed)) {
                LOGE("concurrent worker log line");
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
        std::thread blocked_worker([&] {
            pthread_setname_np(pthread_self(), "blocked-worker");
            sigset_t set;
            sigemptyset(&set);
            sigaddset(&set, SIGRTMIN + 5);
            pthread_sigmask(SIG_BLOCK, &set, nullptr);
            blocked_ready.store(true, std::memory_order_release);
            while (!stop.load(std::memory_order_relaxed))
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
        });
        while (!blocked_ready.load(std::memory_order_acquire)) std::this_thread::yield();

        linux_crash::StartWatchdog();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        const char ready = 'R';
        if (write(pipefd[1], &ready, 1) != 1) _exit(21);
        close(pipefd[1]);

        const bool ok = WaitForFileContaining(dir / "CrashDumps", "hang-", ".txt", "linux threads: end of report", 5000);
        stop.store(true, std::memory_order_relaxed);
        normal_worker.join();
        blocked_worker.join();
        _exit(ok ? 0 : 20);
    }

    close(pipefd[1]);
    char ch = 0;
    const ssize_t n = read(pipefd[0], &ch, 1);
    close(pipefd[0]);
    if (n != 1) {
        kill(pid, SIGKILL);
        waitpid(pid, nullptr, 0);
        return false;
    }
    kill(pid, SIGQUIT);
    int st = 0;
    if (waitpid(pid, &st, 0) < 0) return false;
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) return false;

    const std::string log_text = ReadText(FindFile(dir / "logs", "tcnyc", ".log"));
    const fs::path report = FindFile(dir / "CrashDumps", "hang-", ".txt");
    if (report.empty()) return false;
    const std::string report_text = ReadText(report);
    if (log_text.find("concurrent worker log line") == std::string::npos ||
        report_text.find("concurrent worker log line") != std::string::npos)
        return false;
    for (const std::string* text : {&log_text, &report_text}) {
        if (text->find("linux threads (SIGQUIT)") == std::string::npos) return false;
        if (text->find("normal-worker") == std::string::npos) return false;
        if (text->find("blocked-worker: signal blocked") == std::string::npos) return false;
        if (text->find("host 00 ") == std::string::npos) return false;
        if (text->find("guest thread 14") == std::string::npos) return false;
    }
    return true;
}

bool TestWatchdogStall(const fs::path& root) {
    const fs::path dir = root / "stall";
    int st = 0;
    if (RunForked(dir, ChildWatchdogStall, &st) != 0) return false;
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) return false;
    return true;
}

}  // namespace

// Minimal host/kernel stubs for linking platform/linux/crash_linux.cpp directly.
namespace app {
const GameInfo kGame{
    L"Test", L"Test", L"Test", "tcnyc", "settings.toml", nullptr, nullptr, {}, {},
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
};
bool Suspended() { return false; }
fs::path ExeDir() { return g_test_dir; }
}  // namespace app

namespace d3d {
uint32_t PresentCount() { return g_present_count.load(std::memory_order_relaxed); }
}  // namespace d3d

namespace mem {
void DescribeFree(uint32_t va) { LOGE("  page %08X: test stub", va & ~0xFFFu); }
}  // namespace mem

namespace kernel {
uint8_t* g_base = nullptr;
Thread* Current() { return g_current_thread.get(); }
std::vector<ThreadRef> Threads() { return g_threads; }
void LogGuestStack(X86Context& ctx, int, const Thread*) {
    LOGE("  eax %08X esp %08X ebp %08X", ctx.eax, ctx.esp, ctx.ebp);
}
bool DumpGuestRegion(uint32_t va, uint32_t len, const fs::path& path) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    bool any = false;
    static const uint8_t zeros[mem::kPage] = {};
    for (uint32_t off = 0; off < len;) {
        const uint32_t a = va + off;
        const uint32_t page_left = mem::kPage - (a & (mem::kPage - 1));
        const uint32_t chunk = std::min<uint32_t>(len - off, page_left);
        if (g_base && IsTestPageCommitted(a)) {
            std::fwrite(g_base + a, 1, chunk, f);
            any = true;
        } else {
            std::fwrite(zeros, 1, chunk, f);
        }
        off += chunk;
    }
    std::fclose(f);
    return any;
}
}  // namespace kernel

int main() {
    const fs::path root = fs::temp_directory_path() / ("tcnyc-linux-crash-test-" + std::to_string(getpid()));
    std::error_code ec;
    fs::remove_all(root, ec);

    int failed = 0;
    if (!TestGuestSegv(root)) {
        std::fprintf(stderr, "TestGuestSegv failed\n");
        failed = 1;
    } else if (!TestAbort(root)) {
        std::fprintf(stderr, "TestAbort failed\n");
        failed = 2;
    } else if (!TestSigquitAndBlockedWorker(root)) {
        std::fprintf(stderr, "TestSigquitAndBlockedWorker failed\n");
        failed = 3;
    } else if (!TestWatchdogStall(root)) {
        std::fprintf(stderr, "TestWatchdogStall failed\n");
        failed = 4;
    }

    fs::remove_all(root, ec);
    return failed;
}
