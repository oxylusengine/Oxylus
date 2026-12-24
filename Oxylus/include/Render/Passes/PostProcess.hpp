#pragma once

#include <gir/types.hpp>

#include "Asset/Texture.hpp"
#include "Core/Option.hpp"
#include "Render/Fwd.hpp"
#include "Scene/SceneGPU.hpp"

namespace ox {
struct BloomSettings {
  // how bright a pixel has to be after exposure to glow, and how much of that ones just below it do
  f32 threshold = 1.0f;
  f32 soft_threshold = 0.125f;
  // the brightest a pixel counts as, so that a single one doesn't flicker
  f32 clamp = 4.0f;
  // from 0 to 1, how much the glow far from a pixel adds to the one close to it
  f32 radius = 0.75f;
  f32 intensity = 0.1f;
};

struct ColorGrading {
  GPU::ColorGradingSettings settings = {};
  // the user's own LUT, null without one
  gir::Image user_lut = {};
  // tells it from another one that got the same index
  ImageViewID user_lut_view = ImageViewID::Invalid;
};

struct PostProcess {
  // what the scene is exposed with while nothing adapts it
  f32 exposure = 1.0f;
  GPU::PostProcessSettings settings = {};
  // which of the effects in `settings` are on
  GPU::SceneFlags lens_effects = GPU::SceneFlags::None;
  GPU::TonemapType tonemap_type = GPU::TonemapType::AgX;
  // empty while nothing glows
  option<BloomSettings> bloom = nullopt;
  // empty while colors stay as they are
  option<ColorGrading> color_grading = nullopt;
  // whether `draw_fxaa` follows on tonemapping, which leaves what lies on the screen to it, like film grain
  bool has_fxaa = false;
  // whether the target gets the alpha of what is drawn to it
  bool is_background_transparent = false;
};

// grading and tonemapping baked into one lookup, which outlives a frame. Tonemapping samples it last, so every module
// finds it that way
struct ColorGradingLut {
  Texture texture = {};
  // what it was baked for
  option<ColorGrading> baked = nullopt;
  GPU::TonemapType baked_tonemap_type = GPU::TonemapType::None;
  // and the frame that did it
  u64 baked_frame = 0;

  // does nothing when it already exists, false when out of memory
  auto create(this ColorGradingLut& self) -> bool;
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

// the glow around what is bright in `color`, already exposed. `exposure` is a GPU::HistogramLuminance
auto draw_bloom(
  gir::Module& module,
  RenderContext& render_context,
  gir::ValueId color,
  gir::ValueId exposure,
  const BloomSettings& settings
) -> gir::ValueId;

// exposes, grades and tonemaps `color` into `target`. `exposure` is a GPU::HistogramLuminance and `bloom` what
// `draw_bloom` returned, or Invalid when nothing glows. `grading_lut` has to exist when there is color grading
auto draw_tonemap(
  gir::Module& module,
  RenderContext& render_context,
  gir::ValueId color,
  gir::ValueId exposure,
  gir::ValueId bloom,
  gir::ValueId target,
  const PostProcess& post_process,
  ColorGradingLut& grading_lut
) -> void;

// smooths the edges of `tonemapped` into `target`
auto draw_fxaa(
  gir::Module& module,
  RenderContext& render_context,
  gir::ValueId tonemapped,
  gir::ValueId target,
  const PostProcess& post_process
) -> void;
} // namespace ox
