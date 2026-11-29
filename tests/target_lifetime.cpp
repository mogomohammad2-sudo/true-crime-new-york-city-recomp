#include <cstdio>
#include <cstdint>
#include <vector>

#include "gpu/target_lifetime.h"
#include "gpu/texture.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

namespace kernel {
uint8_t* g_base = nullptr;
Thread* Current() { return nullptr; }
}  // namespace kernel

namespace {

int g_failures = 0;

void ExpectTrue(bool cond, const char* label) {
    if (!cond) {
        std::fprintf(stderr, "FAIL %s\n", label);
        g_failures++;
    }
}

void ExpectEqU32(uint32_t actual, uint32_t expected, const char* label) {
    if (actual != expected) {
        std::fprintf(stderr, "FAIL %s: got 0x%X expected 0x%X\n", label, actual, expected);
        g_failures++;
    }
}

void TestSurfaceFormatByte() {
    // Raw 32-bit Xbox D3DPixelContainer::Format words: (0x00010021 | (fmt << 8))
    ExpectEqU32(gpu::SurfaceFormatByte(0x00011021u), 0x10u, "fmt_lin_a1r5g5b5");
    ExpectEqU32(gpu::SurfaceFormatByte(0x00011221u), 0x12u, "fmt_lin_a8r8g8b8");
    ExpectEqU32(gpu::SurfaceFormatByte(0x00011D21u), 0x1Du, "fmt_lin_a4r4g4b4");
    ExpectEqU32(gpu::Format(gpu::SurfaceFormatByte(0x00011021u)).bits, 16u, "fmt_lin_a1r5g5b5_bits");
    ExpectEqU32(gpu::Format(gpu::SurfaceFormatByte(0x00011221u)).bits, 32u, "fmt_lin_a8r8g8b8_bits");

    // Passing the raw 32-bit word directly to Format() falls back to kUnknown (32 bits),
    // which was the bug that rejected 16-bit 104x60 HUD targets after 8 idle frames.
    ExpectEqU32(gpu::Format(0x00011021u).bits, 32u, "raw_word_is_unknown_32");
}

void TestTargetFormatReused() {
    // Same-bpp aliases must NOT be treated as address reuse.
    ExpectTrue(!gpu::TargetFormatReused(0x10u, 0x10u), "same_16bit_lin_a1r5g5b5");
    ExpectTrue(!gpu::TargetFormatReused(0x10u, 0x1Du), "alias_16bit_a1r5g5b5_vs_a4r4g4b4");
    ExpectTrue(!gpu::TargetFormatReused(0x12u, 0x1Eu), "alias_32bit_a8r8g8b8_vs_x8r8g8b8");
    ExpectTrue(!gpu::TargetFormatReused(0x06u, 0x12u), "alias_32bit_swizzled_vs_linear");

    // Different texel widths indicate genuine sub-allocator reuse.
    ExpectTrue(gpu::TargetFormatReused(0x10u, 0x12u), "reused_16bit_over_32bit");
    ExpectTrue(gpu::TargetFormatReused(0x12u, 0x10u), "reused_32bit_over_16bit");
    ExpectTrue(gpu::TargetFormatReused(0x00u, 0x12u), "reused_8bit_over_32bit");

    // Unknown target format never triggers format-mismatch rejection.
    ExpectTrue(!gpu::TargetFormatReused(0x10u, ~0u), "unknown_target_format");
}

void TestSmallTargetLifetimeAndRejection() {
    // 104x60 HUD icon is small; 160x120 glow target is NOT small (preserves TAA HUD protection).
    ExpectTrue(gpu::IsSmallTarget(104, 60), "hud_104x60_is_small");
    ExpectTrue(gpu::IsSmallTarget(128, 128), "128x128_is_small");
    ExpectTrue(!gpu::IsSmallTarget(160, 120), "glow_160x120_not_small");
    ExpectTrue(!gpu::IsSmallTarget(640, 480), "scene_640x480_not_small");

    constexpr uint32_t kHudBytes16 = 256u * 60u;  // 104*2 aligned to 64 = 256 pitch
    constexpr uint64_t kFsSig = 0x123456789ABCDEF0ull;

    // Idle 16-bit 104x60 target sampled as 16-bit with unchanged guest "FS" bytes: MUST stay alive.
    ExpectTrue(!gpu::ShouldEvictIdleSmallTarget(false, true, kHudBytes16, kFsSig, kFsSig),
               "idle_small_target_kept_forever_while_committed_and_unchanged");
    ExpectTrue(!gpu::ShouldRejectStaleSampledTarget(true, false, 0x10u, 0x10u, kHudBytes16, kFsSig, kFsSig),
               "stale_16bit_hud_target_not_rejected");

    // Same-bpp alias (e.g. A1R5G5B5 target sampled as A4R4G4B4) with unchanged signature: kept.
    ExpectTrue(!gpu::ShouldRejectStaleSampledTarget(true, false, 0x1Du, 0x10u, kHudBytes16, kFsSig, kFsSig),
               "stale_16bit_alias_not_rejected");

    // Non-stale target is never rejected even if guest bytes or format differ.
    ExpectTrue(!gpu::ShouldRejectStaleSampledTarget(false, false, 0x12u, 0x10u, kHudBytes16, kFsSig, kFsSig ^ 1u),
               "non_stale_never_rejected");

    // Stale target whose guest RAM bytes changed (sub-allocator reuse): MUST be evicted/rejected.
    ExpectTrue(gpu::ShouldEvictIdleSmallTarget(false, true, kHudBytes16, kFsSig, kFsSig ^ 1u),
               "idle_small_target_evicted_on_byte_change");
    ExpectTrue(gpu::ShouldRejectStaleSampledTarget(true, false, 0x10u, 0x10u, kHudBytes16, kFsSig, kFsSig ^ 1u),
               "stale_hud_target_rejected_on_byte_change");

    // Stale target whose guest memory was decommitted: MUST be evicted.
    ExpectTrue(gpu::ShouldEvictIdleSmallTarget(false, false, kHudBytes16, kFsSig, kFsSig),
               "idle_small_target_evicted_when_uncommitted");

    // Depth targets are not rejected by colour MemSig comparison.
    ExpectTrue(!gpu::ShouldEvictIdleSmallTarget(true, true, kHudBytes16, kFsSig, kFsSig ^ 1u),
               "depth_target_not_evicted_by_sig");
    ExpectTrue(!gpu::ShouldRejectStaleSampledTarget(true, true, 0x2Eu, 0x2Eu, kHudBytes16, kFsSig, kFsSig ^ 1u),
               "depth_target_not_rejected_by_sig");
}

void TestGuestRangesOverlap() {
    ExpectTrue(gpu::GuestRangesOverlap(0x81000000u, 0x4000u, 0x81002000u, 0x2000u), "overlap_partial");
    ExpectTrue(gpu::GuestRangesOverlap(0x81000000u, 0x4000u, 0x81000000u, 0x4000u), "overlap_exact");
    ExpectTrue(!gpu::GuestRangesOverlap(0x81000000u, 0x4000u, 0x81004000u, 0x4000u), "adjacent_right");
    ExpectTrue(!gpu::GuestRangesOverlap(0x81004000u, 0x4000u, 0x81000000u, 0x4000u), "adjacent_left");

    // Physical alias: 0xF0000000 write-combine window aliases 0x80000000 contiguous window.
    ExpectTrue(gpu::GuestRangesOverlap(0xF1000000u, 0x4000u, 0x81001000u, 0x1000u), "wc_vs_contig_overlap");
    ExpectTrue(!gpu::GuestRangesOverlap(0xF1000000u, 0x4000u, 0x81004000u, 0x1000u), "wc_vs_contig_adjacent");

    // Zero-size target (address-only probe) overlaps enclosing range; zero-size free never overlaps.
    ExpectTrue(gpu::GuestRangesOverlap(0x81001000u, 0u, 0x81000000u, 0x4000u), "zero_target_size_point");
    ExpectTrue(!gpu::GuestRangesOverlap(0x81001000u, 0x1000u, 0x81001000u, 0u), "zero_free_size");

    // High-address wrap safety.
    ExpectTrue(gpu::GuestRangesOverlap(0xFFFFF000u, 0x2000u, 0xFFFFF800u, 0x1000u), "high_addr_no_wrap");
}

struct FreedRange {
    uint32_t va;
    uint32_t size;
};
std::vector<FreedRange> g_freed;
int g_pre_free_calls = 0;
bool g_pre_free_readable = false;

void OnTestFree(uint32_t va, uint32_t size) {
    g_freed.push_back({va, size});
    // Must not deadlock with mem::g_lock if the callback queries allocator state.
    (void)mem::AllocationSize(va);
}

void OnTestPreFree(uint32_t va, uint32_t size) {
    g_pre_free_calls++;
    // The range must still be readable when this runs; scene_nodes reads the records here.
    g_pre_free_readable = kernel::g_base && size >= 4 && mem::IsCommitted(va) &&
                          *reinterpret_cast<const uint32_t*>(kernel::g_base + va) == 0x5A5A1234u;
}

void TestMemoryFreeCallback() {
    if (!mem::Init()) {
        std::fprintf(stderr, "FAIL mem_init\n");
        g_failures++;
        return;
    }
    kernel::g_base = mem::Base();
    mem::SetFreeCallback(OnTestFree);
    mem::SetPreFreeCallback(OnTestPreFree);

    g_freed.clear();
    const uint32_t contig = mem::AllocContiguous(0x4000u, 0, 0xFFFFFFFFu, 0x1000u);
    ExpectTrue(contig != 0, "alloc_contig");
    mem::FreeContiguous(contig);
    ExpectTrue(g_freed.size() == 1 && g_freed[0].va == contig && g_freed[0].size == 0x4000u,
               "free_contig_callback");

    g_freed.clear();
    uint32_t vbase = 0;
    uint32_t vsize = 0x10000u;
    const uint32_t st = mem::AllocateVirtual(vbase, vsize, mem::kMemReserve | mem::kMemCommit, 4);
    ExpectEqU32(st, 0u, "alloc_virtual");
    uint32_t rel_base = vbase;
    uint32_t rel_size = 0;
    const uint32_t fst = mem::FreeVirtual(rel_base, rel_size, mem::kMemRelease);
    ExpectEqU32(fst, 0u, "free_virtual_release");
    ExpectTrue(g_freed.size() == 1 && g_freed[0].va == vbase && g_freed[0].size == vsize,
               "free_virtual_callback");

    // The pre-free callback must run before the pages go away, while their contents are still readable.
    uint32_t pbase = 0, psize = 0x8000u;
    ExpectEqU32(mem::AllocateVirtual(pbase, psize, mem::kMemReserve | mem::kMemCommit, 4), 0u,
                "alloc_virtual_pre_free");
    *reinterpret_cast<uint32_t*>(kernel::g_base + pbase) = 0x5A5A1234u;
    g_pre_free_calls = 0;
    g_pre_free_readable = false;
    uint32_t dbase = pbase, dsize = 0x4000u;
    ExpectEqU32(mem::FreeVirtual(dbase, dsize, mem::kMemDecommit), 0u, "decommit_virtual");
    ExpectTrue(g_pre_free_calls == 1 && g_pre_free_readable, "pre_free_readable_before_decommit");
    ExpectTrue(!mem::IsCommitted(pbase), "pre_free_page_decommitted");
    uint32_t rel_base2 = pbase, rel_size2 = 0;
    (void)mem::FreeVirtual(rel_base2, rel_size2, mem::kMemRelease);

    mem::SetPreFreeCallback(nullptr);
    mem::SetFreeCallback(nullptr);
}

}  // namespace

int main() {
    TestSurfaceFormatByte();
    TestTargetFormatReused();
    TestSmallTargetLifetimeAndRejection();
    TestGuestRangesOverlap();
    TestMemoryFreeCallback();
    return g_failures ? 1 : 0;
}
