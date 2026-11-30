#include "game_addresses.h"
#include "kernel/kernel.h"

#include <cstdlib>
#include <iostream>

namespace kernel {
uint8_t *g_base = nullptr;
Thread *Current() { return nullptr; }
}

X86_FUNC(__imp__sub_000746B0) {
    (void)base;
    ctx.esp += 4;
}
X86_FUNC(__imp__sub_00068300) {
    (void)ctx;
    (void)base;
}
X86_FUNC(__imp__sub_000703D0) {
    (void)ctx;
    (void)base;
}
X86_EXTERN_FUNC(sub_000746B0);
X86_EXTERN_FUNC(sub_000703D0);

namespace {
constexpr uint32_t kPage = 0x1000;
constexpr uint32_t kTableBase = TC_ADDR(0x351544);
constexpr uint32_t kTableCount = TC_ADDR(0x351558);
constexpr uint32_t kRecordChild = 0xA8;
constexpr uint32_t kChildParent = 0xC0;
constexpr uint32_t kChildHandler = 0x10;

void Expect(bool condition, const char *message) {
    if (condition) return;
    std::cerr << message << '\n';
    std::exit(1);
}

void RegisterChild(uint8_t *base, uint32_t stack, uint32_t record, uint32_t child) {
    X86_MEM32(record + kRecordChild) = child;
    X86_MEM32(child + kChildParent) = record;
    X86_MEM32(child + kChildHandler) = 0x74690;
    X86_MEM32(stack + 4) = record;
    X86Context ctx{};
    ctx.esp = stack;
    sub_000746B0(ctx, base);
}

void DecommitPage(uint32_t address) {
    uint32_t page = address & ~(kPage - 1);
    uint32_t size = kPage;
    Expect(mem::FreeVirtual(page, size, mem::kMemDecommit) == 0, "decommit guest page");
}
}

int main() {
    Expect(mem::Init(), "initialize guest memory");
    uint8_t *base = mem::Base();
    kernel::g_base = base;
    uint32_t allocation = 0;
    uint32_t size = 12 * kPage;
    Expect(mem::AllocateVirtual(allocation, size, mem::kMemReserve | mem::kMemCommit, 4) == 0,
           "allocate guest memory");
    Expect(mem::Commit(kTableBase & ~(kPage - 1), kPage), "commit scene table globals");
    const uint32_t stack = allocation + 11 * kPage;

    const uint32_t record = allocation + kPage;
    const uint32_t split_child = allocation + 3 * kPage - 0x40;
    RegisterChild(base, stack, record, split_child);
    DecommitPage(split_child);
    Expect(!mem::IsCommitted(split_child + kChildHandler) && mem::IsCommitted(split_child + kChildParent),
           "reproduce the crash where only the handler page is freed");
    const uint32_t forward_after_free = X86_MEM32(record + kRecordChild);

    X86_MEM32(kTableBase) = record;
    X86_MEM32(kTableCount) = 1;
    X86Context ctx{};
    sub_000703D0(ctx, base);
    Expect(forward_after_free == 0, "child decommit must clear the record's forward link");
    Expect(X86_MEM32(split_child + kChildParent) == record,
           "world reset must leave the retired child's surviving page alone");

    const uint32_t second_split_child = allocation + 6 * kPage - 0x40;
    const uint32_t live_child = allocation + 7 * kPage;
    RegisterChild(base, stack, record, second_split_child);
    RegisterChild(base, stack, record, live_child);
    DecommitPage(second_split_child);
    Expect(X86_MEM32(record + kRecordChild) == live_child, "retiring an old child must preserve its replacement");
    X86_MEM32(record + kRecordChild) = 0;
    sub_000703D0(ctx, base);
    Expect(X86_MEM32(live_child + kChildParent) == 0, "world reset must detach a live child through the registry");

    const uint32_t new_record = allocation + 8 * kPage;
    RegisterChild(base, stack, record, live_child);
    RegisterChild(base, stack, new_record, live_child);
    DecommitPage(record);
    Expect(X86_MEM32(live_child + kChildParent) == new_record, "old record decommit must preserve child ownership");
    DecommitPage(new_record);
    Expect(X86_MEM32(live_child + kChildParent) == 0, "current record decommit must detach the child");

    size = 0;
    Expect(mem::FreeVirtual(allocation, size, mem::kMemRelease) == 0, "release guest allocation");
}
