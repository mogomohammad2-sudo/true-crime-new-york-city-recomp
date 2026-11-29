#pragma once
#include <cstdint>

namespace mem {

constexpr uint32_t kPage = 0x1000;
constexpr uint32_t kUserLow = 0x00010000;
constexpr uint32_t kUserHigh = 0x7FFE0000;
constexpr uint32_t kContiguousBase = 0x80000000;  // guest VA = kContiguousBase | physical
// Dev-kit Xbox consoles had 128 MB (retail had 64 MB). The extra window is transparent to the game: it is
// only reachable through the normal contiguous allocator and MmQueryStatistics total. A 128 MB window still
// needs the host reservation to extend past 4 GB so the write-combine view does not touch its edge.
// 192 MB: the largest size whose write-combine view (0xF0000000 + size) stays below the host thunks at
// 0xFD000000. Not a power of two, so physical addresses are converted by range, never by mask.
constexpr uint32_t kPhysicalSize = 192u << 20;
constexpr uint32_t kWriteCombineBase = 0xF0000000;
constexpr uint32_t kKernelDataBase = 0x80000000;   // first physical megabyte holds kernel variables
constexpr uint32_t kKernelDataSize = 0x00100000;
constexpr uint32_t kSystemBase = 0xB0000000;       // pool, system memory, thread blocks
constexpr uint32_t kSystemSize = 0x10000000;
constexpr uint32_t kStackBase = 0xD0000000;
constexpr uint32_t kStackSize = 0x10000000;

// NT allocation flags
constexpr uint32_t kMemCommit = 0x1000, kMemReserve = 0x2000, kMemDecommit = 0x4000, kMemRelease = 0x8000,
                   kMemTopDown = 0x100000, kMemNoZero = 0x800000;

bool Init();
uint8_t* Base();
bool Commit(uint32_t va, uint32_t size);
void Decommit(uint32_t va, uint32_t size);
void DescribeFree(uint32_t va);
void DumpContigLedger();
bool IsCommitted(uint32_t va);

// user virtual space, NTSTATUS results
uint32_t AllocateVirtual(uint32_t& base, uint32_t& size, uint32_t type, uint32_t protect);
uint32_t FreeVirtual(uint32_t& base, uint32_t& size, uint32_t type);
struct RegionInfo {
    uint32_t base, alloc_base, alloc_protect, size, state, protect, type;
};
bool QueryVirtual(uint32_t addr, RegionInfo& out);
bool ReserveImage(uint32_t base, uint32_t size);

uint32_t AllocContiguous(uint32_t size, uint32_t lowest, uint32_t highest, uint32_t align);
void FreeContiguous(uint32_t va);
using FreeCallback = void (*)(uint32_t va, uint32_t size);
void SetFreeCallback(FreeCallback cb);
// Called before a guest range is decommitted, while its pages are still readable. Used to drop guest pointers
// into the range (the scene graph's child nodes keep one to their record). Must not allocate guest memory.
using PreFreeCallback = void (*)(uint32_t va, uint32_t size);
void SetPreFreeCallback(PreFreeCallback cb);
uint32_t AllocationSize(uint32_t va);  // any allocator, 0 if unknown
uint64_t AllocationSizeMisses();       // lookups that missed the per-thread cache (perf log)
uint64_t LayoutChanges();              // allocations and frees that invalidated every cache (perf log)

uint32_t AllocSystem(uint32_t size, uint32_t align = 16);
void FreeSystem(uint32_t va);

uint32_t AllocStack(uint32_t size);  // returns the top, guard below the bottom
void FreeStack(uint32_t top);

uint32_t PhysicalFromVirtual(uint32_t va);
uint32_t VirtualFromPhysical(uint32_t pa);
// bumped by every commit, decommit and allocation: an answer about guest ranges is stale when it moves
uint64_t LayoutGeneration();

struct Stats {
    uint32_t total_pages, available_pages, virtual_committed, contiguous_used, system_used;
};
Stats Query();

}  // namespace mem
