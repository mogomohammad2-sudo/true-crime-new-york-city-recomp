#include "game_addresses.h"
// Field of view for the gameplay camera.
//
// The renderer (global object 0x36FE80) builds its perspective projection in
// 0x245BB0 (finite far plane, 0x22CFD0) or 0x245CE0 (infinite far plane,
// 0x22D0D0). Both are thiscall with one float, k: the camera's focal scale,
// cot(fov / 2). The matrix's x and y scales are k times renderer +0x08 and
// +0x10 (0.75 and 1.333 at 16:9), so the horizontal field of view is
// 2 * atan(1 / (k * [+0x08])). Aiming raises k (1.6 to 2.414), which zooms in.
//
// The gameplay camera passes its own k (camera +0x184) from two sites, 0x7E1B5
// and 0xA7553; menus, loading screens and previews pass constants or use other
// renderer objects and keep their framing. fov_percent scales tan(fov / 2),
// that is divides k, at those two sites only, so aiming still zooms relative
// to it. XBE_TRACE_CAMERA=1 logs each change.

#include <algorithm>
#include "core/dev_env.h"
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iterator>

#include "app/app.h"
#include "common/graphics_choices.h"
#include "common/graphics_menu.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "kernel/kernel.h"
#include "xdk/d3d8.h"
#include "xdk/hle.h"
void DrawRingInDistantPass(uint8_t *base, X86Context &ctx);  // city_stream.cpp

namespace {

constexpr uint32_t kRenderer = TC_ADDR(0x36FE80);
// return addresses of the gameplay camera's projection calls
constexpr uint32_t kGameplayProjection[] = {TC_ADDR(0x0007E1BA), TC_ADDR(0x000A7558)};
// renderer fields: x and y scale per unit k, near and far planes
constexpr uint32_t kScaleX = 0x08, kScaleY = 0x10, kNear = 0x1C, kFar = 0x20;

bool Tracing() {
    static const bool on = DevEnv("XBE_TRACE_CAMERA") != nullptr;
    return on;
}

float F32(uint8_t *base, uint32_t address) {
    float f;
    std::memcpy(&f, base + address, 4);
    return f;
}

// the field of view for a projection scale (cot of the half angle)
float Degrees(float scale) { return scale > 0 ? std::atan(1.0f / scale) * 360.0f / 3.14159265358979f : 0.0f; }

// a projection call on the shared renderer from one of the gameplay camera's sites
bool GameplayProjection(X86Context &ctx, uint8_t *base) {
    const uint32_t ret = X86_MEM32(ctx.esp);
    return ctx.ecx == kRenderer && std::ranges::find(kGameplayProjection, ret) != std::end(kGameplayProjection);
}

// Applies fov_percent to the k argument of a projection call from the gameplay camera.
void AdjustProjection(X86Context &ctx, uint8_t *base, const char *which, bool gameplay) {
    const uint32_t self = ctx.ecx, ret = X86_MEM32(ctx.esp), arg = ctx.esp + 4;
    if (self != kRenderer) return;
    const float k = F32(base, arg), scale_x = F32(base, self + kScaleX), scale_y = F32(base, self + kScaleY);
    if (gameplay) game::g_camera_fov_degrees.store(Degrees(k * scale_x));
    if (Tracing()) {
        static thread_local uint32_t last[2] = {};
        const uint32_t now[2] = {ret, X86_MEM32(arg)};
        if (std::memcmp(now, last, sizeof(now))) {
            std::memcpy(last, now, sizeof(now));
            LOGR("camera: %s from %08X k=%g near %g far %g -> fov %.1f x %.1f deg%s", which, ret, k,
                 F32(base, self + kNear), F32(base, self + kFar), Degrees(k * scale_x), Degrees(k * scale_y),
                 gameplay ? " (gameplay)" : "");
        }
    }
    const uint32_t percent = [] {
        app::SettingsLock lock;
        return game::choices::ClampFovPercent(game::g_fov_percent);
    }();
    if (!gameplay || percent == 100) return;
    const float scaled = k * 100.0f / float(percent);
    std::memcpy(base + arg, &scaled, 4); // the caller's pushed argument
}

// Temporarily widen the gameplay projection to the frame's aspect ratio. Other users of the renderer's
// horizontal scale, including the HUD and picture-in-picture, see the guest value.
void RunProjection(X86Context &ctx, uint8_t *base, const char *which, void (*original)(X86Context &, uint8_t *)) {
    const bool gameplay = GameplayProjection(ctx, base);
    const float previous = gameplay ? F32(base, kRenderer + kScaleX) : 0.0f;
    constexpr float kWideAspect = 16.0f / 9.0f;
    // 0.75 is the game's x scale for a 16:9 picture; other set-ups keep the game's own
    const bool adjust = gameplay && previous == 0.75f;
    if (adjust) {
        const float scale = previous * kWideAspect / app::AspectRatio();
        std::memcpy(base + kRenderer + kScaleX, &scale, sizeof(scale));
    }
    AdjustProjection(ctx, base, which, gameplay);
    if (gameplay) {  // TAA's reprojection: the projection's scales as this call builds them
        const float k = F32(base, ctx.esp + 4);
        std::lock_guard lock(gpu::g_camera_mutex);
        gpu::g_camera_now.xs = k * F32(base, kRenderer + kScaleX);
        gpu::g_camera_now.ys = k * F32(base, kRenderer + kScaleY);
        gpu::g_camera_now.near_z = F32(base, kRenderer + kNear);
        // the infinite projection (0x245CE0) has no far plane
        gpu::g_camera_now.far_z = std::strcmp(which, "infinite projection") == 0 ? 0.0f : F32(base, kRenderer + kFar);
    }
    original(ctx, base);
    if (adjust) std::memcpy(base + kRenderer + kScaleX, &previous, sizeof(previous));
}

} // namespace

X86_EXTERN_FUNC(__imp__sub_00245BB0);
X86_FUNC(sub_00245BB0) { RunProjection(ctx, base, "projection", __imp__sub_00245BB0); }

X86_EXTERN_FUNC(__imp__sub_00245CE0);
X86_FUNC(sub_00245CE0) { RunProjection(ctx, base, "infinite projection", __imp__sub_00245CE0); }

// Apply the depth priority after the guest's vertex program, which can
// upload its own viewport constants after the viewport is set. The guest
// depth clip still sees the original depth and preserves the mesh coverage.
X86_EXTERN_FUNC(__imp__sub_002453C0);
X86_FUNC(sub_002453C0) {
    constexpr uint32_t kDistantCityViewportReturn = TC_ADDR(0x13F188);
    constexpr uint32_t kRestoreCityViewportReturn = TC_ADDR(0x13F3DA);
    const uint32_t caller = X86_MEM32(ctx.esp);
    if (caller == kDistantCityViewportReturn || caller == kRestoreCityViewportReturn) {
        const bool enabled = [] {
            app::SettingsLock settings_lock;
            return app::Get().building_seam_fix;
        }();
        std::lock_guard lock(d3d::Lock());
        auto &state = d3d::State();
        // A full-range pass includes scenery that needs its original depth.
        const bool distant = enabled && caller == kDistantCityViewportReturn && state.zclip_on &&
                             state.zclip[0] >= 0 && state.zclip[1] > state.zclip[0] &&
                             state.zclip[1] < state.zscale;
        state.program_depth_scale = distant ? 1.0f / 32.0f : 1.0f;
    }
    __imp__sub_002453C0(ctx, base);
}

// The sun: two additive quads about 745 units out, drawn through 0x21C800 from 0x144755 and 0x15002F with
// no depth write, so whatever is drawn nearer hides them. The seam fix above pushes the distant city 32 times
// further back in depth, which put it behind the sun, and the sun showed through the far buildings. With the
// fix on, the sun gets the same scale, so the two keep the console's order.
X86_EXTERN_FUNC(__imp__sub_0021C800);
X86_FUNC(sub_0021C800) {
    constexpr uint32_t kSunReturns[] = {TC_ADDR(0x0014475A), TC_ADDR(0x00150034)};
    const uint32_t caller = X86_MEM32(ctx.esp);
    if (std::ranges::find(kSunReturns, caller) == std::end(kSunReturns)) {
        __imp__sub_0021C800(ctx, base);
        return;
    }
    const bool enabled = [] {
        app::SettingsLock settings_lock;
        return app::Get().building_seam_fix;
    }();
    float previous = 1.0f;
    if (enabled) {
        std::lock_guard lock(d3d::Lock());
        previous = d3d::State().program_depth_scale;
        d3d::State().program_depth_scale = 1.0f / 32.0f;
    }
    __imp__sub_0021C800(ctx, base);
    if (enabled) {
        std::lock_guard lock(d3d::Lock());
        d3d::State().program_depth_scale = previous;
    }
}

// The distant city's skyline: a strip of building cut-outs drawn by 0x13C390 from 0x13F2BB (and, while
// cross-fading out the previous district's skyline, from 0x13F353), inside the distant-city pass. Its texture
// is plain white and the game's fog leaves it nearly unfogged, so on the console too it stands out as a white
// silhouette between the buildings. Drawn entirely in the fog colour, it reads as far-off city in the haze; its
// cut-out alpha is kept. (Left out, the sky's bare horizon band shows instead.)
X86_EXTERN_FUNC(__imp__sub_0013C390);
X86_FUNC(sub_0013C390) {
    constexpr uint32_t kSkylineReturn = TC_ADDR(0x0013F2BB);
    constexpr uint32_t kSkylineFadeReturn = TC_ADDR(0x0013F353);
    const uint32_t ret = X86_MEM32(ctx.esp);
    if (ret != kSkylineReturn && ret != kSkylineFadeReturn) {
        __imp__sub_0013C390(ctx, base);
        return;
    }
    if (ret == kSkylineReturn) {
        // the outer city ring draws here, after the game's distant cells and before the skyline (city_stream.cpp)
        ::DrawRingInDistantPass(base, ctx);
    }
    {
        std::lock_guard lock(d3d::Lock());
        d3d::State().fog_full = true;
    }
    __imp__sub_0013C390(ctx, base);
    std::lock_guard lock(d3d::Lock());
    d3d::State().fog_full = false;
}

// Comparison mode for the scene submission's distant-city pass.
X86_EXTERN_FUNC(__imp__sub_0013F090);
X86_FUNC(sub_0013F090) {
    static const bool hide = [] {
        const char *value = DevEnv("XBE_HIDE_DISTANT_CITY");
        return value && std::strcmp(value, "1") == 0;
    }();
    if (hide && X86_MEM32(ctx.esp) == TC_ADDR(0x142CEE)) {
        ctx.eax = 0;
        ctx.esp += 8; // Return address and the renderer argument.
        return;
    }
    __imp__sub_0013F090(ctx, base);
}
