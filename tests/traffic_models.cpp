#include "game_addresses.h"
#include "kernel/kernel.h"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <vector>

X86_EXTERN_FUNC(sub_0007DBD0);
X86_EXTERN_FUNC(sub_0001E370);

namespace {
constexpr uint32_t kWorldPtr = TC_ADDR(0x360E00);
constexpr uint32_t kWorld = 0x1000;
constexpr uint32_t kRecords = kWorld + 0x27A0;
constexpr uint32_t kBodies = kWorld + 0x28E0;
constexpr uint32_t kHeads = kWorld + 0x2958;
constexpr uint32_t kStack = 0x8000;
constexpr uint32_t kQueue = 0x9000;
constexpr uint32_t kTarget = 15;
constexpr uint32_t kBodyName = 0x5000;
constexpr uint32_t kHeadName = 0x5010;
constexpr uint32_t kBodyKey = 80;
constexpr uint32_t kHeadKey = 81;

std::vector<uint8_t> memory(kWorldPtr + 4);
uint8_t *const base = memory.data();
std::vector<uint32_t> clears;
uint32_t body_loads, head_loads, releases;
bool reject_head;

void Expect(bool condition, const char *message) {
    if (condition) return;
    std::cerr << message << '\n';
    std::exit(1);
}

uint32_t Record(uint32_t index) { return kRecords + index * 0x14; }

void Reset() {
    std::fill(memory.begin(), memory.end(), 0);
    X86_MEM32(kWorldPtr) = kWorld;
    for (uint32_t i = 0; i < 16; ++i) {
        X86_MEM8(Record(i) + 2) = 0xFF;
        X86_MEM8(kHeads + i * 0xC) = 0xFF;
    }
    for (uint32_t i = 0; i < 10; ++i) X86_MEM8(kBodies + i * 0xC) = 0xFF;
    clears.clear();
    body_loads = head_loads = releases = 0;
    reject_head = false;
}

void Own(uint32_t index, uint32_t body, uint32_t head) {
    X86_MEM16(Record(index)) = 2;
    X86_MEM8(Record(index) + 2) = uint8_t(body);
    X86_MEM32(Record(index) + 4) = 1u << head;
    X86_MEM16(Record(index) + 0xC) = 5;
    X86_MEM8(kBodies + body * 0xC) = uint8_t(body);
    X86_MEM8(kHeads + head * 0xC) = uint8_t(head);
    X86_MEM32(kBodies + body * 0xC + 4) |= 1u << index;
    X86_MEM32(kHeads + head * 0xC + 4) |= 1u << index;
}

void FillBodies() {
    for (uint32_t i = 0; i < 10; ++i) Own(i, i, 0);
}

void Add() {
    X86Context ctx{};
    ctx.ecx = kWorld;
    ctx.esp = kStack;
    const uint32_t words[] = {TC_ADDR(0x1E492), kTarget, 18, kBodyName, kHeadName, kBodyKey, kHeadKey, 6, 1};
    for (uint32_t i = 0; i < 9; ++i) X86_MEM32(kStack + i * 4) = words[i];
    sub_0007DBD0(ctx, base);
    Expect(ctx.esp == kStack + 36, "add must pop all eight arguments and its return address");
}
}  // namespace

namespace kernel {
uint32_t CallGuest(X86Context &ctx, uint32_t fn, const uint32_t *args, size_t count) {
    if (fn == TC_ADDR(0x83240)) {
        Expect(count == 2 && args[0] == 0 && args[1] == 1, "unexpected guest clear arguments");
        const uint32_t record = ctx.ecx;
        const uint32_t index = (record - kRecords) / 0x14;
        Expect((X86_MEM16(record) & 0x108u) == 0x108u, "missing native rotation flags");
        clears.push_back(index);
        const uint32_t body = kBodies + X86_MEM8(record + 2) * 0xC;
        X86_MEM32(body + 4) &= ~(1u << index);
        if (!X86_MEM32(body + 4)) X86_MEM8(body) = 0xFF;
        for (uint32_t i = 0; i < 16; ++i) {
            if (!(X86_MEM32(record + 4) & (1u << i))) continue;
            const uint32_t head = kHeads + i * 0xC;
            X86_MEM32(head + 4) &= ~(1u << index);
            if (!X86_MEM32(head + 4)) X86_MEM8(head) = 0xFF;
        }
        X86_MEM8(record + 2) = 0xFF;
        X86_MEM16(record) = 0;
        return 1;
    }
    if (fn == TC_ADDR(0xDBDE0)) {
        Expect(ctx.ecx == TC_ADDR(0x37493C) - 4 && count == 2 && args[0] == 0x1C && args[1] == 0,
               "unexpected body asset release arguments");
        ++releases;
        return 0;
    }

    const bool body = fn == TC_ADDR(0x7D780) || fn == TC_ADDR(0x7D820);
    const bool load = fn == TC_ADDR(0x7D820) || fn == TC_ADDR(0x7DA50);
    Expect(body || fn == TC_ADDR(0x7D9B0) || fn == TC_ADDR(0x7DA50), "unexpected guest function");
    Expect(ctx.ecx == kWorld && count == 3 && args[0] == (body ? kBodyKey : kHeadKey) &&
           args[1] == (body ? kBodyName : kHeadName) && args[2] == uint32_t(load),
           "model lookup or load used the wrong guest arguments");
    if (load) {
        ++(body ? body_loads : head_loads);
        if (!body && reject_head) return 0;
    }
    uint32_t free = 0;
    for (uint32_t i = 0; i < (body ? 10u : 16u); ++i) {
        const uint32_t slot = (body ? kBodies : kHeads) + i * 0xC;
        if (X86_MEM8(slot) == 0xFF) {
            if (!free) free = slot;
        } else if (X86_MEM32(slot + 8) == args[0]) {
            return slot;
        }
    }
    if (!load || !free) return 0;
    X86_MEM8(free) = 0;
    return free;
}
}  // namespace kernel

void logx::Write(Level, const char *, ...) {}
X86_FUNC(__imp__sub_000158F0) {}
X86_FUNC(__imp__sub_000823C0) {}
X86_FUNC(__imp__sub_0007DD80) {}
X86_FUNC(__imp__sub_00014170) {}
X86_FUNC(__imp__sub_00083240) {}
X86_FUNC(__imp__sub_0001E370) {
    // The guest queue marks the request as waiting for its assets after add.
    X86_MEM32(ctx.ecx + 0xC) = 3;
    ctx.esp += 4;
}

int main() {
    Reset();
    FillBodies();
    X86_MEM32(kBodies + 8) = kBodyKey;
    X86_MEM32(kHeads + 8) = kHeadKey;
    Add();
    Expect(clears.empty() && X86_MEM8(Record(kTarget) + 2) == 0 &&
           X86_MEM32(kBodies + 4) == (1u | (1u << kTarget)) &&
           X86_MEM32(Record(kTarget) + 4) == 1u && X86_MEM32(Record(kTarget) + 8) == 18 &&
           X86_MEM16(Record(kTarget) + 0xC) == 6, "resident request must reuse its models and publish the record");

    Reset();
    FillBodies();
    Own(10, 0, 0);
    for (uint32_t i = 1; i < 10; ++i) X86_MEM16(Record(i)) |= 0x200;
    X86_MEM32(kHeads + 8) = kHeadKey;
    X86_MEM32(Record(10) + 0x10) = 1;
    Add();
    Expect(clears.empty() && body_loads == 0 && head_loads == 0 &&
           X86_MEM8(Record(kTarget) + 2) == 0xFF, "cannot reclaim a shared slot with a live owner");

    X86Context queue{};
    queue.ecx = kQueue;
    queue.esp = kStack;
    X86_MEM32(kQueue + 8) = kTarget;
    sub_0001E370(queue, base);
    Expect(X86_MEM32(kQueue + 0xC) == 2, "queue must retry an unloaded model");

    X86_MEM32(Record(10) + 0x10) = 0;
    Add();
    Expect(clears == std::vector<uint32_t>{0, 10} && X86_MEM8(Record(kTarget) + 2) == 0 &&
           X86_MEM32(kHeads + 4) == (0x3FEu | (1u << kTarget)), "reclaim all owners of the shared body");
    queue.ecx = kQueue;
    sub_0001E370(queue, base);
    Expect(X86_MEM32(kQueue + 0xC) == 3, "loaded models must keep their queue state");

    Reset();
    for (uint32_t i = 0; i < 15; ++i) Own(i, 0, i);
    X86_MEM8(kHeads + 15 * 0xC) = 15;
    X86_MEM32(kHeads + 15 * 0xC + 4) = 1;
    X86_MEM32(Record(0) + 4) |= 1u << 15;
    Add();
    Expect(clears == std::vector<uint32_t>{0} && X86_MEM8(Record(kTarget) + 2) == 1 &&
           X86_MEM32(Record(kTarget) + 4) == 1u, "reclaim a head when the body pool has room");

    Reset();
    reject_head = true;
    Add();
    Expect(releases == 1 && X86_MEM8(kBodies) == 0xFF && X86_MEM8(Record(kTarget) + 2) == 0xFF,
           "head failure must release the unowned body and leave the target empty");

    Reset();
    Own(0, 0, 0);
    X86_MEM32(kBodies + 8) = kBodyKey;
    reject_head = true;
    Add();
    Expect(releases == 0 && X86_MEM32(kBodies + 4) == 1 && X86_MEM8(Record(kTarget) + 2) == 0xFF,
           "head failure must preserve an already-owned body");
}
