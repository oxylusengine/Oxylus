#pragma once

#include <gir/types.hpp>

#include "Core/Option.hpp"
#include "Render/Fwd.hpp"
#include "Render/GPU/Shared.hpp"

namespace ox {
struct LightingValues;
struct SceneColor;
struct SceneValues;
struct VisBuffer;
struct VisibleGeometry;

// every blending surface of a pixel summed up, which needs no order. Closer ones weigh more, so a mix of colors is only
// close to what blending them from back to front would give
struct BlendedSurfaces {
  // premultiplied color, and the sum of the weights in alpha
  gir::ValueId accumulation = gir::ValueId::Invalid;
  // how much of what is behind all of them still shows
  gir::ValueId revealage = gir::ValueId::Invalid;
};

// a refractor bends what is behind it, so what blends is resolved before and after them
struct BlendedLayers {
  // behind the nearest refractor of its pixel, or everything when the frame has none
  BlendedSurfaces back = {};
  // the rest of it, Invalid when the frame has none
  BlendedSurfaces front = {};
};

// lights what blends and isn't behind `depth`. `refractor_depth` is Invalid when nothing refracts
auto accumulate_blended_surfaces(
  gir::Module& module,
  RenderContext& render_context,
  const SceneValues& scene,
  const LightingValues& lighting,
  const VisibleGeometry& visible,
  gir::ValueId depth,
  gir::ValueId refractor_depth
) -> BlendedLayers;

// puts them in front of the lit scene
auto resolve_blended_surfaces(
  gir::Module& module,
  const RenderContext& render_context,
  const BlendedSurfaces& surfaces,
  const SceneColor& scene_color
) -> void;

// lights the glass and water in `refractors` and draws them over the lit scene, which they show bent, blurred and
// tinted. Every pixel has a single one, so one behind another isn't seen. `reflections` is what
// `trace_refractor_reflections` returned, which has to be there when the scene is lit with
// `SceneLighting::has_reflections` and is Invalid otherwise
auto draw_refractors(
  gir::Module& module,
  RenderContext& render_context,
  const SceneValues& scene,
  const LightingValues& lighting,
  const VisBuffer& refractors,
  gir::ValueId reflections,
  gir::ValueId depth,
  const SceneColor& scene_color
) -> void;

// for the coverage of what blends, for what refracts and how far away that is, and for the `reactive` mask. Only takes
// what its view needs, the mask is Invalid for the others
auto draw_transparency_view(
  gir::Module& module,
  const RenderContext& render_context,
  const SceneValues& scene,
  const BlendedLayers& blended,
  const option<VisBuffer>& refractors,
  gir::ValueId reactive,
  gir::ValueId target,
  GPU::DebugView view
) -> void;
} // namespace ox
