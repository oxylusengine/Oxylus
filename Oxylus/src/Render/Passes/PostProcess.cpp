#include "Render/Passes/PostProcess.hpp"

#include <gir/gir.hpp>
#include <utility>

#include "Render/RenderContext.hpp"
#include "Render/Utils/FilledBuffer.hpp"
#include "Render/Utils/PushConstants.hpp"
#include "Render/Utils/Samplers.hpp"

namespace ox {
auto adapt_exposure(
  gir::Module& module,
  const RenderContext& render_context,
  gir::ValueId color,
  const gir::Buffer& exposure_buffer,
  const GPU::EyeAdaptationSettings& settings,
  f32 adaptation
) -> gir::ValueId {
  ZoneScoped;

  // tonemapping reads it last
  const auto last_exposure = module.import_buffer(exposure_buffer, gir::Access::FragmentUniformRead);
  const auto empty_bins = module.transient_buffer({
    .size = GPU::HISTOGRAM_BIN_COUNT * sizeof(u32),
    .usage = gir::BufferUsage::Storage | gir::BufferUsage::TransferDst,
    .location = gir::MemoryLocation::GpuOnly,
    .name = "luminance histogram",
  });
  const auto extent = module.image_info(color).extent;

  const auto [metered, histogram] =
    module.fill_buffer(empty_bins, 0)
      .begin_compute({{color, gir::Access::ComputeSampled}, {empty_bins, gir::Access::ComputeRW}})
      .with_name("luminance histogram")
      .bind_compute_pipeline(render_context.pipeline("histogram_generate"))
      .bind_image(0, 0, color)
      .push_constant_address(0, empty_bins)
      .push_constants_at(
        sizeof(u64),
        PushConstants(extent.width, extent.height, settings.min_exposure, settings.max_exposure)
      )
      .dispatch_invocations_per_pixel(color)
      .end_compute();

  const auto [bins, exposure] = module
                                  .begin_compute({
                                    {histogram, gir::Access::ComputeRead},
                                    {last_exposure, gir::Access::ComputeRW},
                                  })
                                  .with_name("adapt exposure")
                                  .bind_compute_pipeline(render_context.pipeline("histogram_average"))
                                  .bind_buffer(0, 0, histogram)
                                  .bind_buffer(0, 1, last_exposure)
                                  .push_constants(PushConstants(
                                    static_cast<f32>(extent.width * extent.height),
                                    settings.min_exposure,
                                    settings.max_exposure - settings.min_exposure,
                                    adaptation,
                                    settings.ev100_bias
                                  ))
                                  .dispatch(1)
                                  .end_compute();

  return exposure;
}

auto draw_tonemap(
  gir::Module& module,
  RenderContext& render_context,
  gir::ValueId color,
  gir::ValueId exposure,
  gir::ValueId target,
  const PostProcess& post_process
) -> void {
  ZoneScoped;

  auto flags = GPU::SceneFlags::None;
  if (post_process.is_background_transparent) {
    flags |= GPU::SceneFlags::TransparentBackground;
  }
  if (exposure != gir::ValueId::Invalid) {
    flags |= GPU::SceneFlags::HasEyeAdaptation;
  } else {
    exposure = filled_buffer(module, gir::BufferUsage::Uniform, GPU::HistogramLuminance{}, "unused exposure");
  }

  // the shader reads it only with color grading, which nothing bakes yet
  const auto no_grading = module.transient_image({
    .extent = {1, 1, 1},
    .format = gir::Format::RGBA16Float,
    .usage = gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst,
    .image_type = gir::ImageType::e3D,
    .view_type = gir::ImageViewType::e3D,
    .name = "no color grading",
  });
  const auto extent = module.image_info(target).extent;

  module.clear(no_grading, gir::ClearValue::color(0.0f, 0.0f, 0.0f, 0.0f))
    .begin_rendering(
      {{target, gir::Access::ColorWrite},
       {color, gir::Access::FragmentSampled},
       {exposure, gir::Access::FragmentUniformRead},
       {no_grading, gir::Access::FragmentSampled}}
    )
    .with_name("tonemap")
    .bind_graphics_pipeline(render_context.pipeline("tonemap"))
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_sampler(0, 0, render_context.sampler_handle(LinearSamplerClamped))
    .bind_image(0, 1, color)
    // bloom, which nothing draws yet and the flags keep from being read
    .bind_image(0, 2, color)
    .bind_buffer(0, 3, exposure)
    .bind_image(0, 4, no_grading)
    .specialize_constant(0, std::to_underlying(flags))
    .specialize_constant(1, std::to_underlying(post_process.tonemap_type))
    .push_constants(PushConstants(
      post_process.settings,
      glm::ivec2(static_cast<i32>(extent.width), static_cast<i32>(extent.height)),
      0.0f
    ))
    .draw(3, 1)
    .end_rendering();
}
} // namespace ox
