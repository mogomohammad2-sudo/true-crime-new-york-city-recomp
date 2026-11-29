#include "game_addresses.h"
// Keep the named-object table and its child nodes consistent across rebuilds.
//
// The game keeps a heap table of 0xB4-byte named-object records (base
// 0x351544, count 0x351558).  Each record may own a 0xD0-byte transform node
// at +0xA8; that node points back at its record through +0xC0 and is also
// registered as a message receiver.  On a level change the table is rebuilt
// (sub_000703D0 overwrites the globals with a freshly allocated table) and the
// world reset clears only the forward link (sub_00068300 sets [record+0xA8]
// to 0).  The nodes keep their back-pointer to the old record, which the
// allocator then reuses or frees: a later pad/message dispatch dereferences
// the dead record (the 2026-11-03 crash in sub_00074600).
//
// Detach both ends when either function runs, so a node never outlives its
// record.  The node's own callback handles a null parent by design, so it
// keeps working until the object that owns it is rebuilt.
//
// A table can also be freed by the guest heap without either reset function
// running, and the heap can release only some of its pages (issue #23, the
// Chelsea race: the record's page was already uncommitted when the handler
// read [record+0xA4]).  The child is registered when sub_000746B0 builds it,
// and every guest decommit asks the memory manager to detach the children of
// any record in the freed range while the pages are still readable.

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <vector>

#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"
#include "level_generation.h"
#include "kernel/memory.h"

namespace {

constexpr uint32_t kTableBase = TC_ADDR(0x351544);  // allocated by sub_000703D0
constexpr uint32_t kTableCount = TC_ADDR(0x351558); // records in the table
constexpr uint32_t kRecordSize = 0xB4;
constexpr uint32_t kRecordChild = 0xA8;   // record + 0xA8 -> child node
constexpr uint32_t kChildParent = 0xC0;   // child node + 0xC0 -> record
constexpr uint32_t kChildHandler = 0x10;  // child node + 0x10 -> message handler (0x74690 / 0x747B0)

// Every live child by record. A record normally owns one child, but a child can survive its record while a
// new one is built for the record's reused memory, so keep every association that still identifies a child.
std::mutex g_nodes_lock;
std::map<uint32_t, std::vector<uint32_t>> g_nodes;
uint32_t g_handler = 0;  // learned from the first child, so the code works in every region

bool ChildValid(uint8_t *base, uint32_t node, uint32_t record) {
    if (!node || !mem::IsCommitted(node + kChildParent)) return false;
    if (X86_MEM32(node + kChildParent) != record) return false;
    return !g_handler || X86_MEM32(node + kChildHandler) == g_handler;
}

void RegisterNode(uint8_t *base, uint32_t record, uint32_t node) {
    if (!record || !node || !mem::IsCommitted(record + kRecordChild) || !mem::IsCommitted(node + kChildParent))
        return;
    if (X86_MEM32(node + kChildParent) != record) return;
    const uint32_t handler = X86_MEM32(node + kChildHandler);
    if (!handler) return;
    std::lock_guard<std::mutex> lock(g_nodes_lock);
    if (!g_handler) g_handler = handler;
    if (handler != g_handler) return;
    auto &nodes = g_nodes[record];
    bool present = false;
    for (auto it = nodes.begin(); it != nodes.end();) {
        if (*it == node) {
            present = true;
            ++it;
        } else if (!ChildValid(base, *it, record)) {
            it = nodes.erase(it);
        } else {
            ++it;
        }
    }
    if (!present) nodes.push_back(node);
}

// Detach every child whose record overlaps the range that is about to be freed. Returns how many it dropped.
int DetachRecordRange(uint8_t *base, uint32_t va, uint32_t size) {
    if (!size) return 0;
    const uint64_t end = uint64_t(va) + size;
    const uint32_t scan = va > kRecordSize - 1 ? va - (kRecordSize - 1) : 0;
    int detached = 0;
    std::lock_guard<std::mutex> lock(g_nodes_lock);
    auto it = g_nodes.lower_bound(scan);
    while (it != g_nodes.end() && it->first < end) {
        const uint32_t record = it->first;
        if (uint64_t(record) + kRecordSize <= va) {
            ++it;
            continue;
        }
        for (uint32_t node : it->second) {
            // the node itself is in the freed range: it is going away, nothing to detach
            if (node >= va && uint64_t(node) < end) continue;
            if (!ChildValid(base, node, record)) continue;
            X86_MEM32(node + kChildParent) = 0;
            ++detached;
        }
        it = g_nodes.erase(it);
    }
    return detached;
}

void DetachChildren(uint8_t *base) {
    const int32_t count = int32_t(X86_MEM32(kTableCount));
    const uint32_t table = X86_MEM32(kTableBase);
    if (count <= 0 || !table || !mem::IsCommitted(table)) return;
    for (int32_t i = 0; i < count; i++) {
        const uint32_t record = table + uint32_t(i) * kRecordSize;
        if (!mem::IsCommitted(record + kRecordChild)) break;
        const uint32_t child = X86_MEM32(record + kRecordChild);
        if (child && mem::IsCommitted(child + kChildParent) && X86_MEM32(child + kChildParent) == record)
            X86_MEM32(child + kChildParent) = 0;
        X86_MEM32(record + kRecordChild) = 0;
    }
}

// Both detach paths: the registry covers children the record no longer links (and pages the table loop
// cannot read), the loop also clears the record's forward link for children that were never registered.
void DetachTable(uint8_t *base) {
    const int32_t count = int32_t(X86_MEM32(kTableCount));
    const uint32_t table = X86_MEM32(kTableBase);
    // the registry only reads the children, so this works even when the record page is already gone
    if (count > 0 && table && uint64_t(count) * kRecordSize <= 0xFFFFFFFFull)
        DetachRecordRange(base, table, uint32_t(uint64_t(count) * kRecordSize));
    DetachChildren(base);
}

// The heap frees its pages through NtFreeVirtualMemory. Catch the range before it disappears.
void OnGuestMemoryFreed(uint32_t va, uint32_t size) {
    uint8_t *base = mem::Base();
    if (!base) return;
    const int detached = DetachRecordRange(base, va, size);
    static std::atomic<int> logged{0};
    if (detached && logged.fetch_add(1, std::memory_order_relaxed) < 8)
        LOGR("scene: detached %d node(s) from records freed at %08X+%X", detached, va, size);
}

const bool g_installed = [] {
    mem::SetPreFreeCallback(OnGuestMemoryFreed);
    return true;
}();

} // namespace

namespace game {
std::atomic<uint32_t> g_level_generation{0};
}

// child scene node constructor: remember which record the 0xD0 node belongs to. It returns the node in
// [record+0xA8], whether it allocated one or the record already had it. cdecl: read the record before the
// call, because the body's `ret` pops the return address and leaves esp on the first argument.
X86_EXTERN_FUNC(__imp__sub_000746B0);
X86_FUNC(sub_000746B0) {
    const uint32_t record = X86_MEM32(ctx.esp + 4);
    __imp__sub_000746B0(ctx, base);
    if (record && mem::IsCommitted(record + kRecordChild))
        RegisterNode(base, record, X86_MEM32(record + kRecordChild));
}

// world reset: clears [record+0xA8] for every record
X86_EXTERN_FUNC(__imp__sub_00068300);
X86_FUNC(sub_00068300) {
    DetachTable(base);
    game::g_level_generation.fetch_add(1, std::memory_order_relaxed);
    __imp__sub_00068300(ctx, base);
}

// level load: allocates the new table and overwrites base/count
X86_EXTERN_FUNC(__imp__sub_000703D0);
X86_FUNC(sub_000703D0) {
    DetachTable(base);
    game::g_level_generation.fetch_add(1, std::memory_order_relaxed);
    __imp__sub_000703D0(ctx, base);
}
