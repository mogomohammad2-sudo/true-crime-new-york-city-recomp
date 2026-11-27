#pragma once
#include <mutex>

#include "gpu/state.h"

namespace d3d {

gpu::State& State();
std::recursive_mutex& Lock();
// pictures the title has presented (D3DDevice_Swap calls), from any thread
uint32_t PresentCount();
// Drop any cached host render target overlapping [va, va + size) immediately on the GPU backend.
void InvalidateTargetMemory(uint32_t va, uint32_t size);

}  // namespace d3d
