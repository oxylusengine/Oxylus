#pragma once

#include <array>
#include <gir/types.hpp>
#include <glm/ext/vector_uint2.hpp>

#include "Asset/Texture.hpp"
#include "Render/Fwd.hpp"
#include "Render/GPU/Shared.hpp"

namespace ox {
struct GBuffer;
struct SceneValues;
struct SkyValues;
struct VisBuffer;

// what the denoiser knows from the last frame
struct ReflectionHistory {
  struct Images {
    // the nearest depth in ever larger squares, for rays to skip over what is empty
    Texture depth_levels = {};
    Texture radiance = {};
    Texture variance = {};
    // how many frames `radiance` is made of
    Texture sample_count = {};
    Texture roughness = {};
    Texture normal = {};
  };

  std::array<Images, 2> images = {};
  glm::uvec2 size = {};
  // the ones that were written last, and the frame that did it
  u32 last = 0;
  u64 drawn_frame = 0;
  bool is_valid = false;

  // for the next frame, which has nothing to go on from when the size changed, a frame is missing or `is_cut`. False
  // when out of memory
  auto prepare(this ReflectionHistory& self, glm::uvec2 render_size, bool is_cut) -> bool;
};

struct ReflectionInputs {
  // the lit scene without anything it reflects, which is what a ray that hits something finds
  gir::ValueId color = gir::ValueId::Invalid;
  gir::ValueId depth = gir::ValueId::Invalid;
  // Invalid when nothing is occluded
  gir::ValueId ambient_occlusion = gir::ValueId::Invalid;
  // a GPU::HistogramLuminance, for which the one of the last frame will do
  gir::ValueId exposure = gir::ValueId::Invalid;
};

struct ReflectionValues {
  // with what only this frame knows filled in
  GPU::SSSRSettings settings = {};
  // the light every pixel gets from where it mirrors, whether a ray or the sky knows about that
  gir::ValueId radiance = gir::ValueId::Invalid;
  // how sure the ray of a pixel is about its hit, and how good the denoiser thinks the result is
  gir::ValueId confidence = gir::ValueId::Invalid;
  gir::ValueId variance = gir::ValueId::Invalid;
  gir::ValueId sample_count = gir::ValueId::Invalid;
  gir::ValueId depth_levels = gir::ValueId::Invalid;
};

// follows what every surface mirrors through the depth, and takes the sky where that leads nowhere. It only knows what
// is on screen, the camera has to be a perspective one, and `history` prepared for the size of the images. `sky` is
// empty but for its ambient light without an atmosphere, which is already in `settings`
auto trace_reflections(
  gir::Module& module,
  RenderContext& render_context,
  ReflectionHistory& history,
  const GPU::SSSRSettings& settings,
  const Texture& blue_noise,
  gir::ValueId camera_buffer,
  const GBuffer& gbuffer,
  const SkyValues& sky,
  bool has_atmosphere,
  const ReflectionInputs& inputs
) -> ReflectionValues;

// adds them to the lit scene, which has to be lit with `SceneLighting::has_reflections`
auto draw_reflections(
  gir::Module& module,
  const RenderContext& render_context,
  const ReflectionValues& reflections,
  gir::ValueId camera_buffer,
  const GBuffer& gbuffer,
  const ReflectionInputs& inputs
) -> void;

// the same rays for glass and water, a single one without noise for every pixel. Returns where they hit and how sure
// that is, for `draw_refractors`. `lighting` is a GPU::PBRLighting
auto trace_refractor_reflections(
  gir::Module& module,
  const RenderContext& render_context,
  const ReflectionValues& reflections,
  const SceneValues& scene,
  const VisBuffer& refractors,
  gir::ValueId depth,
  gir::ValueId normal,
  gir::ValueId lighting
) -> gir::ValueId;

auto draw_reflection_view(
  gir::Module& module,
  RenderContext& render_context,
  const ReflectionValues& reflections,
  gir::ValueId target,
  GPU::DebugView view
) -> void;
} // namespace ox
