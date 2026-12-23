#pragma once

#include <gir/types.hpp>

#include "Render/Fwd.hpp"
#include "Scene/SceneGPU.hpp"

namespace ox {
struct PostProcess {
  GPU::PostProcessSettings settings = {};
  GPU::TonemapType tonemap_type = GPU::TonemapType::AgX;
  // whether the target gets the alpha of what is drawn to it
  bool is_background_transparent = false;
};

// moves the exposure toward what suits the brightness of `color`. `exposure_buffer` is a GPU::HistogramLuminance the
// caller keeps, all zero before the first frame. `adaptation` is how far it moves, 1 goes all the way
auto adapt_exposure(
  gir::Module& module,
  const RenderContext& render_context,
  gir::ValueId color,
  const gir::Buffer& exposure_buffer,
  const GPU::EyeAdaptationSettings& settings,
  f32 adaptation
) -> gir::ValueId;

// exposes and tonemaps `color` into `target`. `exposure` is what `adapt_exposure` returned, or Invalid to use the one
// in the settings
auto draw_tonemap(
  gir::Module& module,
  RenderContext& render_context,
  gir::ValueId color,
  gir::ValueId exposure,
  gir::ValueId target,
  const PostProcess& post_process
) -> void;
} // namespace ox
