#pragma once

#include <gir/types.hpp>

#include "Core/Option.hpp"
#include "Render/Fwd.hpp"
#include "Render/GPU/Shared.hpp"
#include "Scene/Terrain.hpp"

namespace ox {
struct DecalValues;
struct GBuffer;
struct SceneValues;
struct VisBuffer;

// the terrain of a scene in a frame, with this frame's brush stroke in it
struct TerrainValues {
  TerrainMapValues maps = {};
  // a GPU::TerrainData
  gir::ValueId data = gir::ValueId::Invalid;
  // a GPU::TerrainBrushHit, which isn't valid while the brush isn't over the terrain
  gir::ValueId brush_hit = gir::ValueId::Invalid;
  // a bit for every patch that was visible the last time it was culled
  gir::ValueId patch_visibility = gir::ValueId::Invalid;
  u32 patch_count = 0;
};

// what the task shader of a draw culls patches with
struct PatchTasks {
  gir::ValueId hiz = gir::ValueId::Invalid;
  GPU::CullCamera cull_camera = {};
  GPU::CullFlag flags = GPU::CullFlag::None;
};

struct VisiblePatches {
  // both Invalid with `tasks`
  gir::ValueId patches = gir::ValueId::Invalid;
  gir::ValueId draw_command = gir::ValueId::Invalid;
  // there when mesh shaders are used, then nothing is culled before the draw
  option<PatchTasks> tasks = nullopt;
};

// traces the brush, paints with it for `delta_time` seconds and takes it off again. `layer_mask` is what decals see of
// the terrain
auto prepare_terrain(
  gir::Module& module,
  RenderContext& render_context,
  Terrain& terrain,
  f32 delta_time,
  u32 layer_mask,
  gir::ValueId patch_visibility
) -> TerrainValues;

// what was visible last frame, without looking at `hiz`, which is only there to be bound
auto cull_early_terrain(
  gir::Module& module,
  RenderContext& render_context,
  const TerrainValues& terrain,
  const GPU::CullCamera& cull_camera,
  gir::ValueId hiz
) -> VisiblePatches;

// what wasn't, and isn't hidden behind what is in `hiz`. Updates `TerrainValues::patch_visibility`
auto cull_late_terrain(
  gir::Module& module,
  RenderContext& render_context,
  const TerrainValues& terrain,
  const GPU::CullCamera& cull_camera,
  gir::ValueId hiz
) -> VisiblePatches;

auto draw_terrain(
  gir::Module& module,
  RenderContext& render_context,
  const TerrainValues& terrain,
  const VisiblePatches& visible,
  gir::ValueId camera_buffer,
  const VisBuffer& visbuffer
) -> void;

// fills in the G-buffer where `visbuffer` has terrain, with a ring around the brush
auto decode_terrain(
  gir::Module& module,
  RenderContext& render_context,
  const TerrainValues& terrain,
  const SceneValues& scene,
  const VisBuffer& visbuffer,
  const DecalValues& decals,
  const GBuffer& gbuffer
) -> void;
} // namespace ox
