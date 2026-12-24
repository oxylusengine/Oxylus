#include "Render/Passes/PostProcess.hpp"

#include <algorithm>
#include <ankerl/svector.h>
#include <cstring>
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

auto draw_bloom(
  gir::Module& module,
  RenderContext& render_context,
  gir::ValueId color,
  gir::ValueId exposure,
  const BloomSettings& settings
) -> gir::ValueId {
  ZoneScoped;

  const auto color_extent = module.image_info(color).extent;
  const auto extent = gir::Extent3D{
    .width = std::max(color_extent.width / 2, 1_u32),
    .height = std::max(color_extent.height / 2, 1_u32),
    .depth = 1,
  };
  const auto create_image = [&module, &extent](u32 levels, std::string_view name) -> gir::ValueId {
    return module.transient_image({
      .extent = extent,
      .format = gir::Format::RG11B10Ufloat,
      .usage = gir::ImageUsage::Storage | gir::ImageUsage::Sampled,
      .mip_levels = levels,
      .name = name,
    });
  };

  // what is outside of the screen doesn't glow
  const auto linear_border = render_context.sampler_handle(LinearSamplerBorder);
  const auto level_count = Texture::calculate_mip_count(extent);
  const auto downsampled = create_image(level_count, "downsampled bloom");
  const auto bright = module.mip(downsampled, 0);
  module //
    .begin_compute(
      {{color, gir::Access::ComputeSampled},
       {exposure, gir::Access::ComputeUniformRead},
       {bright, gir::Access::ComputeWrite}}
    )
    .with_name("prefilter bloom")
    .bind_compute_pipeline(render_context.pipeline("bloom_prefilter"))
    .bind_image(0, 0, bright)
    .bind_image(0, 1, color)
    .bind_sampler(0, 2, linear_border)
    .bind_buffer(0, 3, exposure)
    .push_constants(PushConstants(settings.threshold, settings.soft_threshold, settings.clamp, extent))
    .dispatch_invocations_per_pixel(bright)
    .end_compute();

  for (auto level = 1_u32; level < level_count; level++) {
    const auto source = module.mip(downsampled, level - 1);
    const auto target = module.mip(downsampled, level);
    const auto target_extent = module.image_info(target).extent;
    module //
      .begin_compute({{source, gir::Access::ComputeSampled}, {target, gir::Access::ComputeWrite}})
      .with_name("downsample bloom")
      .bind_compute_pipeline(render_context.pipeline("bloom_downsample"))
      .bind_image(0, 0, target)
      .bind_image(0, 1, source)
      .bind_sampler(0, 2, linear_border)
      .push_constants(PushConstants(target_extent.width, target_extent.height))
      .dispatch_invocations_per_pixel(target)
      .end_compute();
  }

  // from the smallest level up, each one mixes with the wider glow of those below it
  auto glow = module.mip(downsampled, level_count - 1);
  if (level_count == 1) {
    return glow;
  }

  const auto linear_clamped = render_context.sampler_handle(LinearSamplerClamped);
  const auto upsampled = create_image(level_count - 1, "upsampled bloom");
  for (auto level = level_count - 1; level-- > 0;) {
    const auto source = module.mip(downsampled, level);
    const auto target = module.mip(upsampled, level);
    const auto target_extent = module.image_info(target).extent;
    module //
      .begin_compute(
        {{glow, gir::Access::ComputeSampled},
         {source, gir::Access::ComputeSampled},
         {target, gir::Access::ComputeWrite}}
      )
      .with_name("upsample bloom")
      .bind_compute_pipeline(render_context.pipeline("bloom_upsample"))
      .bind_image(0, 0, target)
      .bind_image(0, 1, glow)
      .bind_image(0, 2, source)
      .bind_sampler(0, 3, linear_clamped)
      .push_constants(PushConstants(target_extent.width, target_extent.height, settings.radius))
      .dispatch_invocations_per_pixel(target)
      .end_compute();
    glow = target;
  }

  return glow;
}

auto ColorGradingLut::create(this ColorGradingLut& self) -> bool {
  ZoneScoped;

  if (self.texture) {
    return true;
  }

  self.baked = nullopt;
  self.texture = Texture::create({
    .format = gir::Format::RGBA16Float,
    .extent = {GPU::COLOR_GRADING_LUT_SIZE, GPU::COLOR_GRADING_LUT_SIZE, GPU::COLOR_GRADING_LUT_SIZE},
    .image_type = gir::ImageType::e3D,
    .usage = gir::ImageUsage::Sampled | gir::ImageUsage::Storage,
    .view_type = gir::ImageViewType::e3D,
  });
  self.texture.clear(gir::ClearValue::color(0.0f, 0.0f, 0.0f, 0.0f), gir::Access::FragmentSampled);

  return static_cast<bool>(self.texture);
}

static auto bake_color_grading(
  gir::Module& module, RenderContext& render_context, const PostProcess& post_process, ColorGradingLut& lut
) -> gir::ValueId {
  ZoneScoped;

  const auto& color_grading = *post_process.color_grading;
  const auto& settings = color_grading.settings;
  const auto grading = module.import_image(lut.texture.image, lut.texture.access);
  // a frame that was dropped never baked it
  const auto is_baked = lut.baked && std::memcmp(&lut.baked->settings, &settings, sizeof(settings)) == 0 &&
                        lut.baked->user_lut_view == color_grading.user_lut_view &&
                        lut.baked_tonemap_type == post_process.tonemap_type &&
                        lut.baked_frame != render_context.last_dropped_frame;
  if (is_baked) {
    return grading;
  }

  lut.baked = color_grading;
  lut.baked_tonemap_type = post_process.tonemap_type;
  lut.baked_frame = render_context.num_frames;

  // sampled through its index, so it is only declared. Loaded textures rest where materials sample them
  auto accesses = ankerl::svector<gir::ResourceAccess, 2>{{grading, gir::Access::ComputeWrite}};
  if (!color_grading.user_lut.is_null()) {
    const auto user_lut = module.import_image(color_grading.user_lut, gir::Access::FragmentSampled);
    accesses.push_back({user_lut, gir::Access::ComputeSampled});
  }

  module //
    .begin_compute(accesses)
    .with_name("bake color grading")
    .bind_compute_pipeline(render_context.pipeline("color_grading_bake"))
    .bind_image(0, 0, grading)
    .bind_sampler(0, 1, render_context.sampler_handle(LinearSamplerClamped))
    .specialize_constant(0, std::to_underlying(post_process.tonemap_type))
    .push_constants(settings)
    .dispatch_invocations_per_pixel(grading)
    .end_compute();

  return grading;
}

// what the shaders of both passes that may write the target go by
static auto to_scene_flags(const PostProcess& post_process) -> GPU::SceneFlags {
  auto flags = post_process.lens_effects;
  if (post_process.is_background_transparent) {
    flags |= GPU::SceneFlags::TransparentBackground;
  }
  if (post_process.has_fxaa) {
    flags |= GPU::SceneFlags::HasFXAA;
  }

  return flags;
}

auto draw_tonemap(
  gir::Module& module,
  RenderContext& render_context,
  gir::ValueId color,
  gir::ValueId exposure,
  gir::ValueId bloom,
  gir::ValueId target,
  const PostProcess& post_process,
  ColorGradingLut& grading_lut
) -> void {
  ZoneScoped;

  auto flags = to_scene_flags(post_process);
  auto bloom_intensity = 0.0f;
  if (bloom != gir::ValueId::Invalid) {
    flags |= GPU::SceneFlags::HasBloom;
    bloom_intensity = post_process.bloom->intensity;
  } else {
    // the flags keep it from being read
    bloom = color;
  }

  auto grading = gir::ValueId::Invalid;
  if (post_process.color_grading) {
    flags |= GPU::SceneFlags::HasColorGrading;
    grading = bake_color_grading(module, render_context, post_process, grading_lut);
  } else {
    grading = module.transient_image({
      .extent = {1, 1, 1},
      .format = gir::Format::RGBA16Float,
      .usage = gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst,
      .image_type = gir::ImageType::e3D,
      .view_type = gir::ImageViewType::e3D,
      .name = "no color grading",
    });
    module.clear(grading, gir::ClearValue::color(0.0f, 0.0f, 0.0f, 0.0f));
  }

  const auto extent = module.image_info(target).extent;
  module //
    .begin_rendering(
      {{target, gir::Access::ColorWrite},
       {color, gir::Access::FragmentSampled},
       {bloom, gir::Access::FragmentSampled},
       {exposure, gir::Access::FragmentUniformRead},
       {grading, gir::Access::FragmentSampled}}
    )
    .with_name("tonemap")
    .bind_graphics_pipeline(render_context.pipeline("tonemap"))
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_sampler(0, 0, render_context.sampler_handle(LinearSamplerClamped))
    .bind_image(0, 1, color)
    .bind_image(0, 2, bloom)
    .bind_buffer(0, 3, exposure)
    .bind_image(0, 4, grading)
    .specialize_constant(0, std::to_underlying(flags))
    .specialize_constant(1, std::to_underlying(post_process.tonemap_type))
    .push_constants(PushConstants(
      post_process.settings,
      glm::ivec2(static_cast<i32>(extent.width), static_cast<i32>(extent.height)),
      bloom_intensity
    ))
    .draw(3, 1)
    .end_rendering();
}

auto draw_fxaa(
  gir::Module& module,
  RenderContext& render_context,
  gir::ValueId tonemapped,
  gir::ValueId target,
  const PostProcess& post_process
) -> void {
  ZoneScoped;

  const auto extent = module.image_info(target).extent;
  module //
    .begin_rendering({{target, gir::Access::ColorWrite}, {tonemapped, gir::Access::FragmentSampled}})
    .with_name("fxaa")
    .bind_graphics_pipeline(render_context.pipeline("fxaa"))
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_image(0, 0, tonemapped)
    .bind_sampler(0, 1, render_context.sampler_handle(LinearSamplerClamped))
    .specialize_constant(0, std::to_underlying(to_scene_flags(post_process)))
    .push_constants(
      PushConstants(post_process.settings, glm::ivec2(static_cast<i32>(extent.width), static_cast<i32>(extent.height)))
    )
    .draw(3, 1)
    .end_rendering();
}
} // namespace ox
