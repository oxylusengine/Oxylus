#include "Render/Passes/AmbientOcclusion.hpp"

#include <algorithm>
#include <gir/gir.hpp>

#include "Asset/Texture.hpp"
#include "Render/RenderContext.hpp"
#include "Render/Utils/PushConstants.hpp"
#include "Render/Utils/Samplers.hpp"

namespace ox {
// what the shader has bindings for
constexpr static auto MAX_DEPTH_LEVELS = 5_u32;

auto generate_ambient_occlusion(
  gir::Module& module,
  RenderContext& render_context,
  const GPU::Camera& camera,
  gir::ValueId camera_buffer,
  gir::ValueId depth,
  gir::ValueId normal,
  const GPU::VBGTAOSettings& settings
) -> gir::ValueId {
  ZoneScoped;

  const auto nearest_clamped = render_context.sampler_handle(NearestSamplerClamped);
  const auto extent = module.image_info(depth).extent;
  const auto create_image = [&module, &extent](gir::Format format, u32 levels, std::string_view name) -> gir::ValueId {
    return module.transient_image({
      .extent = extent,
      .format = format,
      .usage = gir::ImageUsage::Storage | gir::ImageUsage::Sampled,
      .mip_levels = levels,
      .name = name,
    });
  };

  // samples far from their pixel read a coarser level, which keeps them cheap and less noisy
  const auto level_count = std::min(Texture::calculate_mip_count(extent), MAX_DEPTH_LEVELS);
  const auto linear_depth = create_image(gir::Format::R32Float, level_count, "linear depth");
  // the last level fills in for the ones that don't exist
  const auto level = [&module, &linear_depth, &level_count](u32 index) -> gir::ValueId {
    return module.mip(linear_depth, std::min(index, level_count - 1));
  };
  // depth is (m22 * z + m32) / -z, and these two turn it back into -z
  const auto to_linear = glm::vec2(camera.projection[3][2], camera.projection[2][2]);

  module //
    .begin_compute({{depth, gir::Access::ComputeSampled}, {linear_depth, gir::Access::ComputeWrite}})
    .with_name("prefilter depth")
    .bind_compute_pipeline(render_context.pipeline("vbgtao_prefilter"))
    .bind_image(0, 0, depth)
    .bind_image(0, 1, level(0))
    .bind_image(0, 2, level(1))
    .bind_image(0, 3, level(2))
    .bind_image(0, 4, level(3))
    .bind_image(0, 5, level(4))
    .bind_sampler(0, 6, nearest_clamped)
    .push_constants(PushConstants(extent, to_linear))
    // each one takes 2x2 pixels
    .dispatch_invocations((extent.width + 1) / 2, (extent.height + 1) / 2)
    .end_compute();

  const auto noisy_occlusion = create_image(gir::Format::R8Unorm, 1, "noisy ambient occlusion");
  // how much every pixel has to do with its four neighbors, 8 bits each
  const auto edges = create_image(gir::Format::R32Uint, 1, "ambient occlusion edges");
  module //
    .begin_compute(
      {{camera_buffer, gir::Access::ComputeUniformRead},
       {linear_depth, gir::Access::ComputeSampled},
       {normal, gir::Access::ComputeSampled},
       {noisy_occlusion, gir::Access::ComputeWrite},
       {edges, gir::Access::ComputeWrite}}
    )
    .with_name("ambient occlusion")
    .bind_compute_pipeline(render_context.pipeline("vbgtao_main"))
    .bind_buffer(0, 0, camera_buffer)
    .bind_image(0, 1, linear_depth)
    .bind_image(0, 2, normal)
    .bind_image(0, 3, noisy_occlusion)
    .bind_image(0, 4, edges)
    .bind_sampler(0, 5, nearest_clamped)
    .bind_sampler(0, 6, render_context.sampler_handle(LinearSamplerClamped))
    .push_constants(settings)
    .dispatch_invocations_per_pixel(noisy_occlusion)
    .end_compute();

  const auto occlusion = create_image(gir::Format::R8Unorm, 1, "ambient occlusion");
  module //
    .begin_compute(
      {{noisy_occlusion, gir::Access::ComputeSampled},
       {edges, gir::Access::ComputeSampled},
       {occlusion, gir::Access::ComputeWrite}}
    )
    .with_name("denoise ambient occlusion")
    .bind_compute_pipeline(render_context.pipeline("vbgtao_denoise"))
    .bind_image(0, 0, noisy_occlusion)
    .bind_image(0, 1, edges)
    .bind_image(0, 2, occlusion)
    .bind_sampler(0, 3, nearest_clamped)
    .push_constants(PushConstants(extent.width, extent.height, settings))
    .dispatch_invocations_per_pixel(occlusion)
    .end_compute();

  return occlusion;
}
} // namespace ox
