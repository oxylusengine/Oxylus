#pragma once

#include <gir/types.hpp>

#include "Render/Fwd.hpp"
#include "Render/GPU/Shared.hpp"

namespace ox {
// how much ambient light reaches every pixel past what is around it, 1 where nothing is in the way. It only knows what
// is on screen, and `camera` has to be a perspective one
auto generate_ambient_occlusion(
  gir::Module& module,
  RenderContext& render_context,
  const GPU::Camera& camera,
  gir::ValueId camera_buffer,
  gir::ValueId depth,
  gir::ValueId normal,
  const GPU::VBGTAOSettings& settings
) -> gir::ValueId;
} // namespace ox
