#pragma once

#include <gir/types.hpp>

#include "Render/Fwd.hpp"
#include "Render/GPU/Shared.hpp"

namespace ox {
struct LightingValues;
struct SceneValues;
struct VisibleGeometry;

// every blending surface of a pixel summed up, which needs no order. Closer ones weigh more, so a mix of colors is only
// close to what blending them from back to front would give
struct BlendedSurfaces {
  // premultiplied color, and the sum of the weights in alpha
  gir::ValueId accumulation = gir::ValueId::Invalid;
  // how much of what is behind all of them still shows
  gir::ValueId revealage = gir::ValueId::Invalid;
};

// lights what blends and isn't behind `depth`
auto accumulate_blended_surfaces(
  gir::Module& module,
  RenderContext& render_context,
  const SceneValues& scene,
  const LightingValues& lighting,
  const VisibleGeometry& visible,
  gir::ValueId depth
) -> BlendedSurfaces;

// puts them in front of the lit scene
auto resolve_blended_surfaces(
  gir::Module& module, const RenderContext& render_context, const BlendedSurfaces& surfaces, gir::ValueId color
) -> void;

// shows how much they cover of every pixel
auto draw_blend_coverage_view(
  gir::Module& module,
  const RenderContext& render_context,
  const SceneValues& scene,
  const VisibleGeometry& visible,
  const BlendedSurfaces& surfaces,
  gir::ValueId visbuffer_ids,
  gir::ValueId target
) -> void;
} // namespace ox
