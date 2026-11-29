#include "game_addresses.h"

#include <cstdint>
#include <cstdio>
#include <cstring>

#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "cpu/x86_ops.h"

namespace kernel {
uint8_t* g_base = nullptr;
Thread* Current() { return nullptr; }
}  // namespace kernel

// The three recompiled bodies the hooks in scene_nodes.cpp forward to.
X86_FUNC(__imp__sub_000746B0) {
    (void)base;
    ctx.eax = 0xDEADBEEFu;  // the real constructor returns the node; the hook must preserve it
    ctx.esp += 4;           // cdecl `ret`, like the recompiled body: esp ends on the first argument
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
X86_EXTERN_FUNC(sub_00068300);

namespace {

int g_failures = 0;

void ExpectTrue(bool cond, const char* label) {
    if (!cond) {
        std::fprintf(stderr, "FAIL %s\n", label);
        g_failures++;
    }
}

uint32_t Load(uint32_t va) {
    uint32_t v = 0;
    std::memcpy(&v, mem::Base() + va, sizeof(v));
    return v;
}

void Store(uint32_t va, uint32_t v) {
    std::memcpy(mem::Base() + va, &v, sizeof(v));
}

uint32_t g_stack = 0;

uint32_t MakeChild(uint32_t record, uint32_t node) {
    Store(record + 0xA8, node);  // record -> child
    Store(node + 0x10, 0x12345678u);  // handler; the hook learns it from the first child
    Store(node + 0xC0, record);  // child -> record
    X86Context ctx{};
    ctx.esp = g_stack;
    Store(g_stack, 0);          // return address
    Store(g_stack + 4, record); // constructor argument
    sub_000746B0(ctx, mem::Base());
    return ctx.eax;
}

uint32_t DecommitPage(uint32_t va) {
    uint32_t base = va & ~0xFFFu, size = 0x1000u;
    return mem::FreeVirtual(base, size, mem::kMemDecommit);
}

}  // namespace

int main() {
    if (!mem::Init()) {
        std::fprintf(stderr, "FAIL mem_init\n");
        return 1;
    }
    kernel::g_base = mem::Base();

    uint32_t region = 0, size = 0x20000u;
    if (mem::AllocateVirtual(region, size, mem::kMemReserve | mem::kMemCommit, 4) != 0) {
        std::fprintf(stderr, "FAIL alloc_region\n");
        return 1;
    }
    g_stack = region + 0x18000u;

    // A record page freed while its child is alive must drop the child's back-pointer.
    const uint32_t record = region + 0x1000u;
    const uint32_t node = region + 0x2000u;
    ExpectTrue(MakeChild(record, node) == 0xDEADBEEFu, "constructor_result_preserved");
    ExpectTrue(Load(node + 0xC0) == record, "child_registered");
    ExpectTrue(DecommitPage(record) == 0, "decommit_record_page");
    ExpectTrue(Load(node + 0xC0) == 0, "child_detached_on_record_free");

    // A child freed before its record must be dropped from the registry without touching the record.
    const uint32_t record2 = region + 0x3000u;
    const uint32_t node2 = region + 0x4000u;
    MakeChild(record2, node2);
    ExpectTrue(Load(record2 + 0xA8) == node2, "record2_forward_link_before_free");
    ExpectTrue(DecommitPage(node2) == 0, "decommit_node_page");
    ExpectTrue(DecommitPage(record2) == 0, "decommit_record2_page");

    // An unrelated free must leave the association alone.
    const uint32_t record3 = region + 0x5000u;
    const uint32_t node3 = region + 0x6000u;
    MakeChild(record3, node3);
    ExpectTrue(DecommitPage(region + 0x9000u) == 0, "decommit_unrelated_page");
    ExpectTrue(Load(node3 + 0xC0) == record3, "child_survives_unrelated_free");

    // The reset hook detaches through the table globals even when the record's forward link is not the child
    // (the case the original DetachChildren loop cannot see).
    if (!mem::Commit(0x351000u, 0x2000u)) {
        std::fprintf(stderr, "FAIL commit_table_globals\n");
        return 1;
    }
    const uint32_t table_record = region + 0x7000u;
    const uint32_t table_node = region + 0x8000u;
    MakeChild(table_record, table_node);
    Store(TC_ADDR(0x351544), table_record);
    Store(TC_ADDR(0x351558), 1);
    Store(table_record + 0xA8, 0);  // forward link already cleared by an earlier world reset
    X86Context ctx{};
    sub_00068300(ctx, mem::Base());
    ExpectTrue(Load(table_node + 0xC0) == 0, "reset_detaches_unlinked_child");
    Store(TC_ADDR(0x351544), 0);
    Store(TC_ADDR(0x351558), 0);

    uint32_t rel_base = region, rel_size = 0;
    (void)mem::FreeVirtual(rel_base, rel_size, mem::kMemRelease);
    return g_failures ? 1 : 0;
}
