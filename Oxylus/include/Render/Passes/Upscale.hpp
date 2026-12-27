#pragma once

#include <array>
#include <gir/pipeline.hpp>
#include <gir/types.hpp>
#include <glm/ext/vector_float2.hpp>
#include <glm/ext/vector_uint2.hpp>

#include "Asset/Texture.hpp"
#include "Render/Fwd.hpp"
#include "Render/GPU/Shared.hpp"
#include "Render/Upscaler.hpp"

namespace ox {
// what blends has no motion of its own, so it writes how little the earlier frames count where it is
constexpr inline auto REACTIVE_BLEND = gir::ColorBlendState{
  .is_blend_enabled = true,
  .src_color_factor = gir::BlendFactor::One,
  .dst_color_factor = gir::BlendFactor::OneMinusSrcColor,
};

// what a frame is lit in, at the size it is rendered at
struct SceneColor {
  gir::ValueId color = gir::ValueId::Invalid;
  // from 0 to 1, how little of the earlier frames the upscaler keeps in a pixel
  gir::ValueId reactive = gir::ValueId::Invalid;
};

// what the upscaler knows from the frames before. Only compute passes use the images, so every module finds them at
// `Texture::access`
struct UpscalerHistory {
  struct Images {
    // the only one as large as the target
    Texture color = {};
    Texture accumulation = {};
    Texture luma = {};
    Texture luma_history = {};
  };

  std::array<Images, 2> images = {};
  // the ones that were written last, and the frame that did it
  u32 last = 0;
  u64 drawn_frame = 0;
  // how many frames there are to go on from
  u32 frame_count = 0;
  // where in a pixel the last frame looked
  glm::vec2 jitter = {};

  // for the next frame, which has nothing to go on from when the sizes changed, a frame is missing or `is_cut`. False
  // when out of memory
  auto prepare(this UpscalerHistory& self, glm::uvec2 render_size, glm::uvec2 display_size, bool is_cut) -> bool;
};

struct UpscalerInputs {
  SceneColor scene = {};
  gir::ValueId depth = gir::ValueId::Invalid;
  // in pixels, to where a surface was in the last frame
  gir::ValueId velocity = gir::ValueId::Invalid;
  // a GPU::HistogramLuminance
  gir::ValueId exposure = gir::ValueId::Invalid;
};

// the scene as large as the target `history` was prepared for, with smooth edges. `camera` is the one it was drawn with
auto upscale(
  gir::Module& module,
  RenderContext& render_context,
  UpscalerHistory& history,
  const UpscalerSettings& settings,
  const GPU::Camera& camera,
  const UpscalerInputs& inputs,
  f32 delta_time
) -> gir::ValueId;

// `depth` as large as `extent`, for what is drawn over the finished picture
auto upscale_depth(gir::Module& module, RenderContext& render_context, gir::ValueId depth, const gir::Extent3D& extent)
  -> gir::ValueId;
} // namespace ox
