#include "game_addresses.h"
// Pedestrian vehicle-dodge direction fix (GetAvoidJumpDir, sub_001707A0).
//
// In the original Xbox game, GetAvoidJumpDir only uses the pedestrian's
// away-from-road spline vector when every wheel of the approaching vehicle is
// strictly inside the road curb bounds. Whenever any wheel clips a curb, drives
// on a sidewalk, or enters an intersection, it falls back to checking
// |veh->angVel.y| > 0.000290888 rad/s (~0.017 deg/s) and blindly returns
// normalize(vel x (0, +/-1, 0)) without consulting the pedestrian's position or
// the road direction. Because normal steering and suspension yaw almost always
// exceed 0.017 deg/s, steering slightly toward a sidewalk causes pedestrians on
// that sidewalk to dive off the curb directly into the road and across the car.
//
// This override always computes a horizontal jump direction perpendicular to
// the vehicle's velocity:
//   - If the pedestrian has an outdoor road-away vector N and the vehicle is on
//     the road side of the pedestrian (dot(pedPos - vehPos, N) >= -0.08, ~0.25m)
//     and the vehicle is not heading nearly straight into the curb, pick the
//     perpendicular direction pointing away from the road (deeper onto the
//     sidewalk and away from traffic).
//   - Otherwise (vehicle is already between the buildings and the pedestrian,
//     driving perpendicular into the curb, or no road spline is available),
//     pick the perpendicular direction pointing away from the vehicle's
//     centerline.

#include <cmath>
#include <cstdint>

#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "xdk/hle.h"

namespace {

constexpr uint32_t kGetCurrentScriptActor = TC_ADDR(0x000FCFA0u);
constexpr uint32_t kPedNavGetAwayFromRoad = TC_ADDR(0x0016DA10u);
constexpr uint32_t kObjectGetPos = TC_ADDR(0x0021EC00u);

// 1 world unit is ~3.2 m; -0.08 (~-0.25 m) keeps pedestrians jumping onto the
// sidewalk when the car is on the road/curb side, while letting them jump away
// from the car if the car is already behind them on the sidewalk.
constexpr float kRoadSideTolerance = -0.08f;
constexpr float kMinPerpRoadAlign = 0.25f;

struct Vec2 {
    float x, z;
};

} // namespace

X86_FUNC(sub_001707A0) {
    // cdecl: Vector3* GetAvoidJumpDir(Vector3* out_dir, Vehicle* veh)
    const uint32_t out_dir = X86_MEM32(ctx.esp + 0x4u);
    const uint32_t veh = X86_MEM32(ctx.esp + 0x8u);

    auto finish = [&](float x, float y, float z) {
        if (out_dir && mem::IsCommitted(out_dir + 12)) {
            X86_MEMF32(out_dir) = x;
            X86_MEMF32(out_dir + 4) = y;
            X86_MEMF32(out_dir + 8) = z;
        }
        ctx.eax = out_dir;
        ctx.esp += 4;
    };

    if (!out_dir || !veh || !mem::IsCommitted(veh + 0xA0)) {
        finish(0.0f, 0.0f, 0.0f);
        return;
    }

    // Match the original vehicle validity checks.
    if (static_cast<int32_t>(X86_MEM32(veh + 0x14u)) < 0 || X86_MEM8(veh + 0x18u) != 2u) {
        finish(0.0f, 0.0f, 0.0f);
        return;
    }

    const float vx_raw = X86_MEMF32(veh + 0x80u);
    const float vz_raw = X86_MEMF32(veh + 0x88u);
    const float v_len_sq = vx_raw * vx_raw + vz_raw * vz_raw;
    if (!(v_len_sq > 1e-8f)) {
        finish(0.0f, 0.0f, 0.0f);
        return;
    }

    const float inv_v = 1.0f / std::sqrt(v_len_sq);
    const float vx = vx_raw * inv_v;
    const float vz = vz_raw * inv_v;

    // Unit horizontal vectors perpendicular to vehicle velocity V = (vx, 0, vz).
    const Vec2 p_right = {vz, -vx};
    const Vec2 p_left = {-vz, vx};

    // Resolve current script actor (pedestrian) using temporary aligned guest stack space.
    const uint32_t scratch_base = (ctx.esp & ~0xFu) - 0x40u;
    X86Context tmp_ctx = ctx;
    tmp_ctx.esp = scratch_base;
    const uint32_t ped = kernel::CallGuest(tmp_ctx, kGetCurrentScriptActor, {});
    if (!ped || !mem::IsCommitted(ped + 0xD4)) {
        finish(0.0f, 0.0f, 0.0f);
        return;
    }

    // Get pedestrian world position via Object::GetPos (handles parented transforms).
    const uint32_t ped_pos_addr = scratch_base;
    tmp_ctx = ctx;
    tmp_ctx.esp = scratch_base - 0x20u;
    tmp_ctx.ecx = ped;
    kernel::CallGuest(tmp_ctx, kObjectGetPos, {ped_pos_addr});

    const float ped_x = X86_MEMF32(ped_pos_addr);
    const float ped_z = X86_MEMF32(ped_pos_addr + 8u);
    const float veh_x = X86_MEMF32(veh + 0x70u);
    const float veh_z = X86_MEMF32(veh + 0x78u);

    const float dx = ped_x - veh_x;
    const float dz = ped_z - veh_z;

    // Query the pedestrian's away-from-road direction (pedPos - roadSplinePoint).
    bool has_road_away = false;
    float nx = 0.0f;
    float nz = 0.0f;
    const uint32_t nav = X86_MEM32(ped + 0xD0u);
    if (nav && mem::IsCommitted(nav + 0x194u)) {
        const uint32_t nav_dir_addr = scratch_base;
        X86_MEMF32(nav_dir_addr) = 0.0f;
        X86_MEMF32(nav_dir_addr + 4u) = 0.0f;
        X86_MEMF32(nav_dir_addr + 8u) = 0.0f;
        X86_MEMF32(nav_dir_addr + 12u) = 0.0f;

        tmp_ctx = ctx;
        tmp_ctx.esp = scratch_base - 0x20u;
        tmp_ctx.ecx = nav;
        kernel::CallGuest(tmp_ctx, kPedNavGetAwayFromRoad, {nav_dir_addr});

        const float rx = X86_MEMF32(nav_dir_addr);
        const float rz = X86_MEMF32(nav_dir_addr + 8u);
        const float r_len_sq = rx * rx + rz * rz;
        if (r_len_sq > 1e-6f) {
            const float inv_r = 1.0f / std::sqrt(r_len_sq);
            nx = rx * inv_r;
            nz = rz * inv_r;
            has_road_away = true;
        }
    }

    Vec2 chosen;
    const float road_dot_right = nx * p_right.x + nz * p_right.z;
    const float ped_further_from_road = dx * nx + dz * nz;

    if (has_road_away && ped_further_from_road >= kRoadSideTolerance &&
        std::fabs(road_dot_right) >= kMinPerpRoadAlign) {
        // Vehicle is on the road/curb side of the pedestrian: jump away from the road.
        chosen = (road_dot_right >= 0.0f) ? p_right : p_left;
    } else {
        // Vehicle is already on the building side, heading straight into the curb,
        // or no road spline is available: jump perpendicular away from the vehicle.
        const float lat_car = dx * p_right.x + dz * p_right.z;
        chosen = (lat_car >= 0.0f) ? p_right : p_left;
    }

    finish(chosen.x, 0.0f, chosen.z);
}
