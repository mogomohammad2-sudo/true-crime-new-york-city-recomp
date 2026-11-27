#pragma once
#include <algorithm>
#include <cstdint>

#include "gpu/texture.h"
#include "kernel/memory.h"

namespace gpu {

// Shared target-lifetime policy for both GPU backends (D3D12 and Vulkan).
// Small cached UI targets (e.g. the 104x60 top-right HUD weapon slot whose guest memory
// still holds the static "FS" placeholder) must stay alive while idle until their guest
// memory is actually freed or reused, rather than aging out on a frame timer.
inline constexpr uint64_t kSmallTargetPixels = 128 * 128;
inline constexpr size_t kMaxIdleSmallTargets = 256;
inline constexpr uint32_t kTargetSigWholeMax = 65536;

// Extract the 8-bit XDK D3DFORMAT value from D3DPixelContainer::Format (bits 8..15).
inline constexpr uint32_t SurfaceFormatByte(uint32_t raw_format_word) {
    return (raw_format_word >> 8) & 0xFFu;
}

inline constexpr bool IsSmallTarget(uint32_t gw, uint32_t gh) {
    return uint64_t(gw) * gh <= kSmallTargetPixels;
}

// Physical RAM is mapped at both kContiguousBase (0x80000000) and kWriteCombineBase (0xF0000000).
// Normalize physical aliases to kContiguousBase while leaving virtual addresses untouched.
inline constexpr uint32_t NormalizeGuestVa(uint32_t va) {
    if (va >= mem::kWriteCombineBase && va < mem::kWriteCombineBase + mem::kPhysicalSize) {
        return mem::kContiguousBase + (va - mem::kWriteCombineBase);
    }
    return va;
}

inline constexpr bool GuestRangesOverlap(uint32_t a_base, uint32_t a_size, uint32_t b_base, uint32_t b_size) {
    if (!a_base || !b_base || !b_size) return false;
    const uint64_t a0 = NormalizeGuestVa(a_base);
    const uint64_t a1 = a0 + (a_size ? uint64_t(a_size) : 1ull);
    const uint64_t b0 = NormalizeGuestVa(b_base);
    const uint64_t b1 = b0 + uint64_t(b_size);
    return a0 < b1 && b0 < a1;
}

// True when a target created for target_guest_format_byte is being sampled through a format of
// another texel bit width (indicating the address was reused for an ordinary texture).
// Titles legitimately sample targets through same-width aliases (e.g. X8R8G8B8 vs A8R8G8B8, or
// swizzled vs linear), so matching bits-per-texel stays valid.
inline bool TargetFormatReused(uint32_t sample_format_byte, uint32_t target_guest_format_byte) {
    if (target_guest_format_byte >= 256u || sample_format_byte >= 256u) return false;
    return Format(sample_format_byte).bits != Format(target_guest_format_byte).bits;
}

// Small idle targets are evicted only if their guest memory was decommitted or its bytes changed
// (when small enough for an exact whole-surface signature), never because of idle frame age.
inline constexpr bool ShouldEvictIdleSmallTarget(bool depth, bool committed, uint32_t mem_bytes,
                                                 uint64_t recorded_sig, uint64_t current_sig) {
    if (!committed) return true;
    if (!depth && mem_bytes > 0 && mem_bytes <= kTargetSigWholeMax && current_sig != recorded_sig) return true;
    return false;
}

inline bool ShouldRejectStaleSampledTarget(bool stale, bool depth, uint32_t sample_format,
                                           uint32_t target_guest_format, uint32_t mem_bytes,
                                           uint64_t recorded_sig, uint64_t current_sig) {
    if (!stale) return false;
    if (TargetFormatReused(sample_format, target_guest_format)) return true;
    if (!depth && mem_bytes > 0 && mem_bytes <= kTargetSigWholeMax && current_sig != recorded_sig) return true;
    return false;
}

}  // namespace gpu
