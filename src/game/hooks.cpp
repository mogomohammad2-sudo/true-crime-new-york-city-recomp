#include "game_addresses.h"
#include "core/dev_env.h"
// Compatibility hooks for default.xbe (True Crime: New York City, XDK 5849).
// A strong definition replaces the recompiled function at that address.
// The cutscene clock and replay hooks are in timing.cpp.

#include <atomic>
#include <cstdlib>
#include <cstring>

#include "core/log.h"
#include "gpu/texture.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "xdk/d3d8.h"
#include "xdk/hle.h"

// 0x26381D: XAPI helper (HANDLE file), stdcall. References the file object,
// asks IoQueryVolumeInformation for the file system name and, for "FATX" or
// "GDFX", reads a position from the kernel's device object (FileObject+8),
// which host file objects do not have (read at 0x1F, 113 s). Its only caller,
// the game's stream scheduler 0x24BD7D, shifts the result by 11 (2 KiB sectors)
// and orders pending reads by distance from it: a drive head position. A PC has
// no head to save seeks for, so every request is equally near.
X86_FUNC(sub_0026381D) {
    (void)base;
    ::kernel::Return(ctx, 0, 1);
}

// 0x29366D: CDirectSoundStream 3D method (this, a, b, apply), after
// SetVelocity, through the stub 0x2938A6: in XDK order SetConeAngles(inside,
// outside, apply). Forwards to voice method 0x292FF6, which reads hardware
// voice state the host's software voices lack (read at 0xB4, 33 s in, once the
// world loads). The host mixer has no sound cones.
X86_FUNC(sub_0029366D) {
    (void)base;
    ::kernel::Return(ctx, 0, 4);
}

// 0x2BEDE0: D3DDevice_SetBackBufferScale(float x, float y), stdcall. Stores the
// scale at CDevice+0x96C/+0x970 (the 5849 layout's CDevice_BackBufferScale),
// then 0x2BA880 rebuilds the hardware render target state, which reads surfaces
// the host never made (read near null at 5.7 s). The game calls it with
// (1.0, 1.0) at 0x241293; the host renders at 1.0 already, so keep the stored
// values for the game to read back and skip the hardware part.
X86_FUNC(sub_002BEDE0) {
    constexpr uint32_t kDevice = TC_ADDR(0x2C8F50), kScale = 0x96C;
    uint32_t x, y;
    std::memcpy(&x, base + ctx.esp + 4, 4);
    std::memcpy(&y, base + ctx.esp + 8, 4);
    std::memcpy(base + kDevice + kScale, &x, 4);
    std::memcpy(base + kDevice + kScale + 4, &y, 4);
    // as the library: a scale other than 1 sets flag 0x4000, and its Swap then
    // draws the back buffer onto the front buffer (the host's Swap presents the
    // back buffer surface then); 1 by 1 clears it
    uint32_t flags;
    std::memcpy(&flags, base + kDevice + 8, 4);
    if (x != 0x3F800000u || y != 0x3F800000u)
        flags |= 0x4000;
    else
        flags &= ~0x4000u;
    std::memcpy(base + kDevice + 8, &flags, 4);
    LOG_FIRST(8, "tcnyc: SetBackBufferScale %08X %08X, flags %08X", x, y, flags);
    ::kernel::Return(ctx, 0, 2);
}

// 0x293541: CDirectSoundStream 3D method (this, value, apply), between
// SetMinDistance and SetPosition; the game calls it as (stream, 0, 1) through
// the stub at 0x29384F, i.e. SetMode(DS3DMODE_NORMAL, DS3D_DEFERRED). It
// forwards to the voice method 0x292F1F, which the buffer method 0x293273 (the
// config calls it IDirectSoundBuffer_SetI3DL2Source) also uses. The SDK has no
// host version, so the original ran against the host's software voices and read
// near null. The host mixer has no 3D modes: accept it and return DS_OK.
X86_FUNC(sub_00293541) {
    (void)base;
    ::kernel::Return(ctx, 0, 3);
}

// 0x24C020: stream request done (ecx = stream entry, arg = request), called
// from the read completion routine on the streaming thread. A request with a
// callback (+0x40 context, +0x44 function) is written into the next slot of a
// ring (producer 0x4D48A8; nodes: +0 next, +4 context, +8 function) that the
// main thread's stream tick 0x24BEA0 drains once a frame (consumer 0x4D48A4,
// clears +8). The producer never checks the slot: on the console DVD reads are
// slow enough that the ring never fills, but host reads finish at once, so a
// burst of completions laps the ring between two frames and overwrites
// callbacks not yet run. Their resources then stay "loading" forever (the world
// never becomes ready: no 3D behind the menu, endless loading screen). Waiting
// deadlocks (the main thread may be waiting on the streaming side), so the ring
// is made 1024 slots longer while it is empty.
X86_EXTERN_FUNC(__imp__sub_0024C020);
X86_FUNC(sub_0024C020) {
    static const bool ring_fix_disabled = DevEnv("XBE_NO_STREAM_RING_FIX") != nullptr;
    if (ring_fix_disabled) return __imp__sub_0024C020(ctx, base);
    auto rv = [&](uint32_t a) { return *reinterpret_cast<volatile uint32_t *>(base + a); };
    auto wv = [&](uint32_t a, uint32_t v) { *reinterpret_cast<volatile uint32_t *>(base + a) = v; };
    constexpr uint32_t kProducer = TC_ADDR(0x4D48A8), kConsumer = TC_ADDR(0x4D48A4), kExtra = 1024, kNode = 12;
    static std::atomic<bool> grown{false};
    uint32_t slot = rv(kProducer);
    // grow once, while the ring is empty: consumer on the producer's node and
    // that slot unused, so the consumer stops there and never walks the nodes
    // being linked in after it
    if (!grown && slot && rv(kConsumer) == slot && !rv(slot + 8)) {
        uint32_t size = 1;
        for (uint32_t n = rv(slot); n && n != slot && size < 100000; n = rv(n))
            size++;
        uint32_t nodes = mem::AllocSystem(kExtra * kNode, 16), old_next = rv(slot);
        if (!nodes) return __imp__sub_0024C020(ctx, base);  // no room: keep the game's ring
        for (uint32_t i = 0; i < kExtra; i++) {
            uint32_t n = nodes + i * kNode;
            wv(n + 4, 0);
            wv(n + 8, 0);
            wv(n, i + 1 < kExtra ? n + kNode : old_next);
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        wv(slot, nodes);
        grown = true;
        LOGR("tcnyc: stream callback ring grown from %u to %u slots", size, size + kExtra);
    }
    uint32_t req = rv(ctx.esp + 4);
    if (rv(req + 0x44) && slot && rv(slot + 8)) {
        static std::atomic<int> full{0};
        if (full++ < 20) LOGE("tcnyc: stream callback ring full at slot %08X, a callback is lost", slot);
    }
    __imp__sub_0024C020(ctx, base);
}

// The HUD menu loader leaves menuscript.tag in guest memory at object + 8.
// HUDTelephoneAnim starts at x = -64, but its 64-pixel icon is drawn with a
// one-pixel inset. Move only the hidden keyframe so its right edge lands at 0.
X86_EXTERN_FUNC(__imp__sub_00258EB0);
X86_FUNC(sub_00258EB0) {
    constexpr uint32_t kHudMenu = TC_ADDR(0x363D50);
    const uint32_t menu = ctx.ecx;
    __imp__sub_00258EB0(ctx, base);
    if (menu != kHudMenu) return;

    constexpr uint32_t kPhoneTag = 0xFD8, kHiddenKey = 0x87C40;
    const uint32_t data = X86_MEM32(menu + 8);
    if (!data || uint64_t(data) + kHiddenKey + 12 > 0x100000000ull ||
        !mem::IsCommitted(data + kPhoneTag) || !mem::IsCommitted(data + kHiddenKey) ||
        !mem::IsCommitted(data + kHiddenKey + 11)) return;

    if (X86_MEM32(data + kPhoneTag) == 0x4BBD4B3E &&  // HUDTelephoneAnim
        X86_MEM32(data + kHiddenKey) == 0x8CDC1683 &&  // x
        X86_MEM32(data + kHiddenKey + 4) == 0x10000 &&
        X86_MEM32(data + kHiddenKey + 8) == uint32_t(-64))
        X86_MEM32(data + kHiddenKey + 8) = uint32_t(-65);

    // Clear the baked "FS" / "1" / "2" placeholder bitmaps inside the three 104x60
    // LIN_A8R8G8B8 HUD slot buffers so an unrendered slot stays transparent.
    constexpr uint32_t kPlaceholderHdrs[] = {0x15BE0u, 0x1CE60u, 0x240E0u};
    constexpr uint32_t kLinA8R8G8B8 = 0x12u, kSlotW = 104u, kSlotH = 60u, kSlotBytes = 26880u;
    for (uint32_t hdr_off : kPlaceholderHdrs) {
        if (uint64_t(data) + hdr_off + 32 > 0x100000000ull ||
            !mem::IsCommitted(data + hdr_off) || !mem::IsCommitted(data + hdr_off + 31u))
            continue;
        if (X86_MEM32(data + hdr_off) != kLinA8R8G8B8 ||
            X86_MEM16(data + hdr_off + 4u) != kSlotW ||
            X86_MEM16(data + hdr_off + 6u) != kSlotH ||
            X86_MEM32(data + hdr_off + 24u) != kSlotBytes)
            continue;
        const uint32_t px_rel = X86_MEM32(data + hdr_off + 12u);
        if (px_rel < 36u || px_rel > 0x200u) continue;
        const uint64_t px64 = uint64_t(data) + hdr_off + px_rel;
        if (px64 + kSlotBytes > 0x100000000ull) continue;
        const uint32_t px = uint32_t(px64);
        if (mem::IsCommitted(px) && mem::IsCommitted(px + kSlotBytes - 1u))
            std::memset(base + px, 0, kSlotBytes);
    }
}

namespace {

thread_local bool g_compressed_icon_rendered = false;

void ZeroGuestSurfaceIfNonZero(uint8_t *base, uint32_t dst_tex, uint32_t &out_va, uint32_t &out_bytes) {
    out_va = 0;
    out_bytes = 0;
    if (!dst_tex || uint64_t(dst_tex) + 4u > 0x100000000ull || !mem::IsCommitted(dst_tex + 4u)) return;
    gpu::TextureDesc td{};
    if (!gpu::Describe(dst_tex + 4u, td)) return;
    const uint64_t bytes = gpu::LevelSize(td, 0);
    if (!td.data || bytes == 0 || bytes > 65536u ||
        uint64_t(td.data) + bytes > 0x100000000ull ||
        !mem::IsCommitted(td.data) || !mem::IsCommitted(td.data + uint32_t(bytes) - 1u))
        return;
    out_va = td.data;
    out_bytes = uint32_t(bytes);
    const uint8_t *p = base + td.data;
    bool nonzero = false;
    for (uint32_t i = 0; i < out_bytes; ++i) {
        if (p[i] != 0) {
            nonzero = true;
            break;
        }
    }
    if (nonzero) {
        std::memset(base + td.data, 0, out_bytes);
        gpu::MarkDirty(dst_tex + 4u);
    }
}

}  // namespace

// 0xBB930: renders one compressed HUD/menu icon into its 104x60 slot target.
X86_EXTERN_FUNC(__imp__sub_000BB930);
X86_FUNC(sub_000BB930) {
    g_compressed_icon_rendered = true;
    __imp__sub_000BB930(ctx, base);
}

// 0xC3750(kind, pickup_id, dst_tex): cdecl compressed icon dispatcher.
// Zeroes baked placeholder pixels before the first render, reverts premature
// slot caching if CompressedIcons.tag has not finished loading yet, and drops
// any stale GPU target when a pickup ID is not in the translation table.
X86_EXTERN_FUNC(__imp__sub_000C3750);
X86_FUNC(sub_000C3750) {
    const uint32_t ret_addr = X86_MEM32(ctx.esp);
    const uint32_t kind = X86_MEM32(ctx.esp + 4u);
    const uint32_t pickup_id = X86_MEM32(ctx.esp + 8u);
    const uint32_t dst_tex = X86_MEM32(ctx.esp + 12u);

    uint32_t surf_va = 0, surf_bytes = 0;
    ZeroGuestSurfaceIfNonZero(base, dst_tex, surf_va, surf_bytes);

    bool table_ready = true;
    if (kind == 1u) {
        const uint32_t count = X86_MEM32(TC_ADDR(0x00373574u));
        const uint32_t table = X86_MEM32(TC_ADDR(0x00373578u));
        table_ready = int32_t(count) > 0 && table != 0u;
    } else if (kind == 2u) {
        const uint32_t count = X86_MEM32(TC_ADDR(0x00373564u));
        const uint32_t table = X86_MEM32(TC_ADDR(0x00373568u));
        table_ready = int32_t(count) > 0 && table != 0u;
    }

    if (!table_ready) {
        if (ret_addr == TC_ADDR(0x0025A62Bu) && ctx.ebp != 0u &&
            mem::IsCommitted(ctx.ebp) && X86_MEM32(ctx.ebp) == pickup_id)
            X86_MEM32(ctx.ebp) = 0xFFFFFFFFu;
        if (surf_va && surf_bytes) d3d::InvalidateTargetMemory(surf_va, surf_bytes);
        ctx.esp += 4u;
        return;
    }

    g_compressed_icon_rendered = false;
    __imp__sub_000C3750(ctx, base);
    if (!g_compressed_icon_rendered) {
        if (surf_va && surf_bytes) d3d::InvalidateTargetMemory(surf_va, surf_bytes);
        LOG_FIRST(8, "tcnyc: unmapped compressed icon kind=%u pickup=%u", kind, pickup_id);
    }
}

// 0x13C8F0 is the effect slot activation virtual method. After it runs, an
// active slot must have a data pointer that is a committed guest address. This
// check only logs; it never changes the game. If it fires, activation derived a
// bad pointer from its data block; if it does not, the slot is overwritten later.
X86_EXTERN_FUNC(__imp__sub_0013C8F0);
X86_FUNC(sub_0013C8F0) {
    const uint32_t self = ctx.ecx;
    __imp__sub_0013C8F0(ctx, base);
    if (!mem::IsCommitted(self + 0x7Cu)) return;
    const uint32_t active = X86_MEM32(self + 0x70u);
    if (!active) return;
    const uint32_t data = X86_MEM32(self + 0x74u);
    if (data && mem::IsCommitted(data)) return;  // contiguous guest memory (0x8xxxxxxx) is valid too
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1, std::memory_order_relaxed) >= 8) return;
    const uint32_t block = X86_MEM32(self + 0x1Cu);
    const uint32_t o18 = mem::IsCommitted(block + 0x18u) ? X86_MEM32(block + 0x18u) : 0;
    const uint32_t o20 = mem::IsCommitted(block + 0x20u) ? X86_MEM32(block + 0x20u) : 0;
    LOGR("effect activate %08X block %08X +18 %08X +20 %08X -> +70 %08X +74 %08X", self, block, o18, o20, active,
         data);
}

// XBE_EFFECT_WATCH=1: put a hardware write watchpoint on effect slot 8 (+0x70),
// the slot that crashed, so the next run logs the instruction that overwrites it.
// The address is taken from the renderer the first time a batch builder runs; the
// watch itself is installed by a helper thread and never changes game state.
namespace {
void WatchEffectSlot8IfRequested() {
    static const bool requested = DevEnv("XBE_EFFECT_WATCH") != nullptr;
    if (!requested || kernel::GuestWatchActive()) return;
    if (!mem::IsCommitted(TC_ADDR(0x37F8FCu))) return;
    const uint32_t renderer = kernel::R32(TC_ADDR(0x37F8FCu));
    if (!renderer || !mem::IsCommitted(renderer + 0x55C0u)) return;
    const uint32_t slot = renderer + 0x55C0u + 8u * 0x80u;
    if (!mem::IsCommitted(slot + 0x7Cu)) return;
    kernel::InstallGuestWatch(slot + 0x70u, 8);
}
}  // namespace

X86_EXTERN_FUNC(__imp__sub_00141D40);
X86_FUNC(sub_00141D40) {
    WatchEffectSlot8IfRequested();
    __imp__sub_00141D40(ctx, base);
}

X86_EXTERN_FUNC(__imp__sub_00141660);
X86_FUNC(sub_00141660) {
    WatchEffectSlot8IfRequested();
    __imp__sub_00141660(ctx, base);
}
