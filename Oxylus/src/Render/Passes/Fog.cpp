#include "Render/Passes/Fog.hpp"

#include <algorithm>
#include <gir/gir.hpp>
#include <span>
#include <utility>

#include "Core/App.hpp"
#include "Render/Passes/Lighting.hpp"
#include "Render/RenderContext.hpp"
#include "Render/Utils/FilledBuffer.hpp"
#include "Render/Utils/PushConstants.hpp"
#include "Render/Utils/Samplers.hpp"

namespace ox {
// adds what the fog scatters to what it lets through, and leaves the alpha of the target alone
constexpr static auto FOG_BLEND = gir::ColorBlendState{
  .is_blend_enabled = true,
  .src_color_factor = gir::BlendFactor::One,
  .dst_color_factor = gir::BlendFactor::SrcAlpha,
  .src_alpha_factor = gir::BlendFactor::Zero,
  .dst_alpha_factor = gir::BlendFactor::One,
};

static auto to_tile_count(u32 pixels) -> u32 { return (pixels + GPU::FROXEL_TILE_SIZE - 1) / GPU::FROXEL_TILE_SIZE; }

auto FogHistory::create(this FogHistory& self, glm::uvec2 resolution) -> bool {
  ZoneScoped;

  const auto extent = gir::Extent3D{
    to_tile_count(resolution.x),
    to_tile_count(resolution.y),
    GPU::FROXEL_DEPTH_TEXELS,
  };
  const auto fits = [&extent](const Texture& texture) -> bool {
    return texture && texture.image.extent == extent;
  };
  // a frame that was dropped may have been the first one to use them, which then never happened
  const auto is_dropped = self.drawn_frame == App::get_rendercontext().last_dropped_frame;
  if (!is_dropped && std::ranges::all_of(self.froxels, fits)) {
    return true;
  }

  self.is_valid = false;
  for (auto& texture : self.froxels) {
    texture = Texture::create({
      .format = gir::Format::RGBA16Float,
      .extent = extent,
      .image_type = gir::ImageType::e3D,
      .usage = gir::ImageUsage::Sampled | gir::ImageUsage::Storage,
      .view_type = gir::ImageViewType::e3D,
    });
  }

  return std::ranges::all_of(self.froxels, fits);
}

auto find_froxel_depths(
  gir::Module& module, const RenderContext& render_context, gir::ValueId camera_buffer, gir::ValueId depth
) -> gir::ValueId {
  ZoneScoped;

  const auto extent = module.image_info(depth).extent;
  const auto froxel_depths = module.transient_image({
    .extent = {to_tile_count(extent.width), to_tile_count(extent.height), 1},
    .format = gir::Format::R32Float,
    .usage = gir::ImageUsage::Sampled | gir::ImageUsage::Storage,
    .name = "froxel depths",
  });

  module //
    .begin_compute(
      {{camera_buffer, gir::Access::ComputeUniformRead},
       {depth, gir::Access::ComputeSampled},
       {froxel_depths, gir::Access::ComputeWrite}}
    )
    .with_name("froxel depths")
    .bind_compute_pipeline(render_context.pipeline("volumetric_fog_tile_depth"))
    .bind_buffer(0, 0, camera_buffer)
    .bind_image(0, 1, depth)
    .bind_image(0, 2, froxel_depths)
    .dispatch_invocations_per_pixel(depth)
    .end_compute();

  return froxel_depths;
}

auto draw_volumetric_fog(
  gir::Module& module,
  RenderContext& render_context,
  const VolumetricFog& fog,
  FogHistory& history,
  const LightingValues& lighting,
  gir::ValueId camera_buffer,
  gir::ValueId froxel_depths
) -> gir::ValueId {
  ZoneScoped;

  auto& previous_texture = history.froxels[history.last];
  auto& current_texture = history.froxels[1 - history.last];
  const auto previous = module.import_image(previous_texture.image, previous_texture.access);
  const auto current = module.import_image(current_texture.image, current_texture.access);
  const auto extent = module.image_info(current).extent;
  if (previous_texture.access == gir::Access::None) {
    // the shader has it bound even when it doesn't read it. A queued clear would come too late for an upload module
    module.clear(previous, gir::ClearValue::color(0.0f, 0.0f, 0.0f, 0.0f));
  }

  // anything but the frame right before this one shows another place or time
  const auto is_history_valid = history.is_valid && history.drawn_frame + 1 == render_context.num_frames;
  previous_texture.access = gir::Access::ComputeSampled;
  current_texture.access = gir::Access::ComputeSampled;
  history.last = 1 - history.last;
  history.drawn_frame = render_context.num_frames;
  history.is_valid = true;

  auto params = fog.params;
  params.grid_size = {extent.width, extent.height, GPU::FROXEL_DEPTH_SLICES};
  params.fog_volume_count = static_cast<u32>(fog.volumes.size());
  params.is_history_valid = is_history_valid ? 1 : 0;
  const auto params_buffer = filled_buffer(module, gir::BufferUsage::Uniform, params, "volumetric fog");
  const auto volumes = uploaded_buffer(module, std::span(fog.volumes), "fog volumes");

  const auto& [flags, settings, lights, shadows, sky, _] = lighting;
  // there are no probes yet, so something of the right kind stands in for them
  const auto no_probes = settings;
  const auto no_atlas = sky.transmittance;
  module //
    .begin_compute(
      {{camera_buffer, gir::Access::ComputeUniformRead},
       {params_buffer, gir::Access::ComputeUniformRead},
       {volumes, gir::Access::ComputeRead},
       {previous, gir::Access::ComputeSampled},
       {current, gir::Access::ComputeWrite},
       {froxel_depths, gir::Access::ComputeSampled},
       {settings, gir::Access::ComputeRead},
       {lights.lights, gir::Access::ComputeRead},
       {lights.grid, gir::Access::ComputeRead},
       {shadows.sun_pages, gir::Access::ComputeSampled},
       {shadows.pointspot_pages, gir::Access::ComputeSampled},
       {shadows.physical_pages, gir::Access::ComputeSampled},
       {shadows.clipmaps, gir::Access::ComputeRead},
       {shadows.pointspot_views, gir::Access::ComputeRead},
       {sky.transmittance, gir::Access::ComputeSampled},
       {sky.cubemap, gir::Access::ComputeSampled}}
    )
    .with_name("light fog")
    .bind_compute_pipeline(render_context.pipeline("volumetric_fog_inject"))
    .bind_buffer(0, 0, camera_buffer)
    .bind_buffer(0, 1, params_buffer)
    .bind_sampler(0, 2, render_context.sampler_handle(NearestSamplerClamped))
    .bind_sampler(0, 3, render_context.sampler_handle(LinearSamplerClamped))
    .bind_image(0, 4, shadows.sun_pages)
    .bind_image(0, 5, shadows.pointspot_pages)
    .bind_image(0, 6, shadows.physical_pages)
    .bind_image(0, 7, previous)
    .bind_image(0, 8, current)
    .bind_buffer(0, 9, no_probes)
    .bind_buffer(0, 10, no_probes)
    .bind_image(0, 11, no_atlas)
    .bind_image(0, 12, no_atlas)
    .bind_image(0, 13, sky.cubemap)
    .bind_image(0, 14, froxel_depths)
    .specialize_constant(0, std::to_underlying(flags))
    .specialize_constant(1, shadows.has_sun ? 1_u32 : 0_u32)
    .push_constant_address(0, settings)
    .push_constant_address(8, lights.lights)
    .push_constant_address(16, lights.grid)
    .push_constant_address(24, shadows.pointspot_views)
    .push_constant_address(32, shadows.clipmaps)
    .push_constant_address(40, volumes)
    // the probe volumes, how many there are and how to sample them
    .push_constants_at(48, PushConstants(0_u32, 0.0f, 0.0f, 0.0f, glm::vec3(0.0f)))
    .dispatch_invocations(extent.width, extent.height, GPU::FROXEL_DEPTH_SLICES)
    .end_compute();

  const auto froxels = module.transient_image({
    .extent = extent,
    .format = gir::Format::RGBA16Float,
    .usage = gir::ImageUsage::Sampled | gir::ImageUsage::Storage,
    .image_type = gir::ImageType::e3D,
    .view_type = gir::ImageViewType::e3D,
    .name = "volumetric fog",
  });
  module //
    .begin_compute(
      {{camera_buffer, gir::Access::ComputeUniformRead},
       {params_buffer, gir::Access::ComputeUniformRead},
       {current, gir::Access::ComputeSampled},
       {froxels, gir::Access::ComputeWrite}}
    )
    .with_name("sum up fog")
    .bind_compute_pipeline(render_context.pipeline("volumetric_fog_integrate"))
    .bind_buffer(0, 0, camera_buffer)
    .bind_buffer(0, 1, params_buffer)
    .bind_image(0, 2, current)
    .bind_image(0, 3, froxels)
    .dispatch_invocations(extent.width, extent.height)
    .end_compute();

  return froxels;
}

auto draw_fog(
  gir::Module& module,
  RenderContext& render_context,
  const LightingValues& lighting,
  gir::ValueId camera_buffer,
  gir::ValueId depth,
  gir::ValueId color
) -> void {
  ZoneScoped;

  module //
    .begin_rendering(
      {{color, gir::Access::ColorRW},
       {camera_buffer, gir::Access::FragmentUniformRead},
       {depth, gir::Access::FragmentSampled},
       {lighting.froxels, gir::Access::FragmentSampled}}
    )
    .with_name("fog")
    .bind_graphics_pipeline(render_context.pipeline("height_fog"))
    .set_color_blend(0, FOG_BLEND)
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_buffer(0, 0, camera_buffer)
    .bind_image(0, 1, depth)
    .bind_image(0, 2, lighting.froxels)
    .bind_sampler(0, 3, render_context.sampler_handle(LinearSamplerClamped))
    .specialize_constant(0, std::to_underlying(lighting.flags))
    .draw(3, 1)
    .end_rendering();
}
} // namespace ox
