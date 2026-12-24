#pragma once

#include <array>
#include <gir/types.hpp>
#include <glm/ext/vector_uint2.hpp>
#include <vector>

#include "Asset/Texture.hpp"
#include "Render/Fwd.hpp"
#include "Render/GPU/Shared.hpp"

namespace ox {
struct LightingValues;

// fog that is lit by whatever light and shadow reaches it, in froxels: tiles of the screen cut into slices, up to
// `GPU::HeightFog::volumetric_distance` away. The fog further out, and all of it without this, has a closed form that
// shaders evaluate from `GPU::Camera::fog`
struct VolumetricFog {
  // the size of the grid and whether there is a history are filled in as it is drawn
  GPU::VolumetricFogParams params = {};
  // no more than GPU::MAX_FOG_VOLUMES
  std::vector<GPU::FogVolume> volumes = {};
};

// every frame only looks at one spot in each froxel, and averages that with what the frames before it found. Only
// compute passes use the images, so every module finds them at `Texture::access`
struct FogHistory {
  std::array<Texture, 2> froxels = {};
  // the one that was written last, and the frame that did it
  u32 last = 0;
  u64 drawn_frame = 0;
  // whether that is something to go on from
  bool is_valid = false;

  // for a view of this size. Does nothing when they already fit it, false when out of memory
  auto create(this FogHistory& self, glm::uvec2 resolution) -> bool;
};

// how far away the farthest surface in every tile is, which nothing has to be found out behind
auto find_froxel_depths(
  gir::Module& module, const RenderContext& render_context, gir::ValueId camera_buffer, gir::ValueId depth
) -> gir::ValueId;

// the light and the transmittance of the fog between the camera and the end of every froxel, in 3D. `history` has to be
// created for the view, and `lighting` has to come from shadows that were drawn with `froxel_depths`
auto draw_volumetric_fog(
  gir::Module& module,
  RenderContext& render_context,
  const VolumetricFog& fog,
  FogHistory& history,
  const LightingValues& lighting,
  gir::ValueId camera_buffer,
  gir::ValueId froxel_depths
) -> gir::ValueId;

// puts all of the fog in front of what is opaque and the background. What blends or refracts comes after it and fogs
// itself. A transparent background stays clear
auto draw_fog(
  gir::Module& module,
  RenderContext& render_context,
  const LightingValues& lighting,
  gir::ValueId camera_buffer,
  gir::ValueId depth,
  gir::ValueId color
) -> void;
} // namespace ox
