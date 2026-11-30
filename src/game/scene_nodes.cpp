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
// any record in the freed range. It also retires children whose own storage
// overlaps that range, including children that straddle a page boundary.

#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>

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
constexpr uint32_t kChildSize = 0xD0;
constexpr uint32_t kChildParent = 0xC0;   // child node + 0xC0 -> record
constexpr uint32_t kChildHandler = 0x10;  // child node + 0x10 -> message handler (0x74690 / 0x747B0)

// Index both addresses so either object can be retired before its pages are freed.
std::mutex g_nodes_lock;
std::multimap<uint32_t, uint32_t> g_nodes_by_record;
std::map<uint32_t, decltype(g_nodes_by_record)::iterator> g_nodes_by_child;
uint32_t g_handler = 0;  // learned from the first child, so the code works in every region

bool FieldCommitted(uint32_t object, uint32_t offset) {
    const uint64_t field = uint64_t(object) + offset;
    const uint64_t last = field + sizeof(uint32_t) - 1;
    return object && last <= UINT32_MAX && mem::IsCommitted(uint32_t(field)) && mem::IsCommitted(uint32_t(last));
}

bool ChildValid(uint8_t *base, uint32_t node, uint32_t record) {
    if (!FieldCommitted(node, kChildParent)) return false;
    if (X86_MEM32(node + kChildParent) != record) return false;
    // A child can straddle two pages. Its parent field may still be readable
    // after the page containing its handler has been decommitted.
    return !g_handler || (FieldCommitted(node, kChildHandler) && X86_MEM32(node + kChildHandler) == g_handler);
}

void RegisterNode(uint8_t *base, uint32_t record, uint32_t node) {
    std::lock_guard<std::mutex> lock(g_nodes_lock);
    if (!FieldCommitted(node, kChildParent) || !FieldCommitted(node, kChildHandler))
        return;
    if (X86_MEM32(node + kChildParent) != record) return;
    const uint32_t handler = X86_MEM32(node + kChildHandler);
    if (!handler) return;
    if (!g_handler) g_handler = handler;
    if (handler != g_handler) return;
    const auto existing = g_nodes_by_child.find(node);
    if (existing != g_nodes_by_child.end()) {
        if (existing->second->first == record) return;
        // The guest reused this child address for a different record.
        g_nodes_by_record.erase(existing->second);
        existing->second = g_nodes_by_record.emplace(record, node);
        return;
    }
    g_nodes_by_child.emplace(node, g_nodes_by_record.emplace(record, node));
}

// Called with g_nodes_lock held. The child's pages are still readable here.
void RetireChildRange(uint8_t *base, uint32_t va, uint64_t end) {
    const uint32_t scan = va >= kChildSize ? va - (kChildSize - 1) : 0;
    auto it = g_nodes_by_child.lower_bound(scan);
    while (it != g_nodes_by_child.end() && it->first < end) {
        const uint32_t node = it->first;
        const uint32_t record = it->second->first;
        if (FieldCommitted(record, kRecordChild) && X86_MEM32(record + kRecordChild) == node &&
            ChildValid(base, node, record)) {
            X86_MEM32(record + kRecordChild) = 0;
        }
        g_nodes_by_record.erase(it->second);
        it = g_nodes_by_child.erase(it);
    }
}

// Called with g_nodes_lock held. Detach children whose record overlaps the range.
int DetachRecordRange(uint8_t *base, uint32_t va, uint32_t size) {
    if (!size) return 0;
    const uint64_t end = uint64_t(va) + size;
    const uint32_t scan = va > kRecordSize - 1 ? va - (kRecordSize - 1) : 0;
    int detached = 0;
    auto it = g_nodes_by_record.lower_bound(scan);
    while (it != g_nodes_by_record.end() && it->first < end) {
        const uint32_t record = it->first;
        const uint32_t node = it->second;
        if (ChildValid(base, node, record)) {
            X86_MEM32(node + kChildParent) = 0;
            ++detached;
        }
        g_nodes_by_child.erase(node);
        it = g_nodes_by_record.erase(it);
    }
    return detached;
}

void DetachChildren(uint8_t *base) {
    const int32_t count = int32_t(X86_MEM32(kTableCount));
    const uint32_t table = X86_MEM32(kTableBase);
    if (count <= 0 || !table || !mem::IsCommitted(table)) return;
    for (int32_t i = 0; i < count; i++) {
        const uint32_t record = table + uint32_t(i) * kRecordSize;
        if (!FieldCommitted(record, kRecordChild)) break;
        const uint32_t child = X86_MEM32(record + kRecordChild);
        if (FieldCommitted(child, kChildParent) && X86_MEM32(child + kChildParent) == record)
            X86_MEM32(child + kChildParent) = 0;
        X86_MEM32(record + kRecordChild) = 0;
    }
}

// Both detach paths: the registry covers children the record no longer links (and pages the table loop
// cannot read), the loop also clears the record's forward link for children that were never registered.
void DetachTable(uint8_t *base) {
    std::lock_guard<std::mutex> lock(g_nodes_lock);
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
    if (!base || !size) return;
    int detached;
    {
        std::lock_guard<std::mutex> lock(g_nodes_lock);
        RetireChildRange(base, va, uint64_t(va) + size);
        detached = DetachRecordRange(base, va, size);
    }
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
    if (FieldCommitted(record, kRecordChild))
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
