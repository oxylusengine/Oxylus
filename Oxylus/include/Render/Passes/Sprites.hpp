#pragma once

#include <gir/types.hpp>
#include <span>
#include <vector>

#include "Render/Fwd.hpp"
#include "Render/GPU/Shared.hpp"

namespace ox {
struct SceneColor;

// the sprites of a scene for one frame, which no light, shadow or fog reaches
struct Sprites {
  // from the farthest to the nearest once they are uploaded
  std::vector<GPU::SpriteGPUData> sprites = {};
  // holds them on the GPU, and rests at `gir::Access::MemoryRead`
  gir::Buffer buffer = {};

  // sorts the sprites and queues their upload. There are none to draw when that fails
  auto upload(this Sprites& self, RenderContext& render_context) -> void;
};

// draws over the lit scene, glass and what blends included, wherever nothing opaque is in front. Leaves the depth of
// the sprites in `depth`
auto draw_sprites(
  gir::Module& module,
  const RenderContext& render_context,
  const Sprites& sprites,
  gir::ValueId camera_buffer,
  gir::ValueId transforms,
  gir::ValueId materials,
  gir::ValueId depth,
  const SceneColor& scene_color
) -> void;

// writes the transform of every sprite that shows into `entity_ids`. `depth` is what `draw_sprites` left
auto draw_sprite_ids(
  gir::Module& module,
  const RenderContext& render_context,
  const Sprites& sprites,
  gir::ValueId camera_buffer,
  gir::ValueId transforms,
  gir::ValueId materials,
  gir::ValueId depth,
  gir::ValueId entity_ids
) -> void;
} // namespace ox
