#include <array>
#include <glm/common.hpp>
#include <vir/RenderGraph.hpp>
#include <vir/Types.hpp>

#include "Core/Enum.hpp"
#include "Render/RenderContext.hpp"
#include "Render/RendererInstance.hpp"
#include "Render/Utils/PushConstants.hpp"
#include "Render/Utils/Samplers.hpp"
#include "Utils/Log.hpp"

namespace ox {
using LensStreakUpsamplePush = PushConstants<glm::uvec2, f32>;

constexpr static auto LENS_FORMAT = vir::Format::B10G11R11UfloatPack32;
constexpr static auto VERTICES_PER_FLARE = 6_u32;

auto RendererInstance::bake_lens_dirt(vir::Module& module, RenderContext& render_context, vir::ValueID mask)
  -> vir::ValueID {
  ZoneScoped;

  return module.begin_compute({{mask, vir::Access::ComputeWrite}})
    .with_name("lens dirt bake")
    .bind_compute_pipeline(render_context.pipeline("lens_dirt_bake"))
    .bind_image(0, 0, mask)
    .dispatch_invocations_per_pixel(mask)
    .end_compute()[0];
}

auto RendererInstance::bake_lens_starburst(
  vir::Module& module, RenderContext& render_context, vir::ValueID starburst, u32 blade_count, f32 roundness
) -> vir::ValueID {
  ZoneScoped;
  constexpr auto APERTURE_SIZE = GPU::LENS_STARBURST_SIZE * 2;

  auto aperture = module.transient_image(
    {.extent = {APERTURE_SIZE, APERTURE_SIZE, 1}, .format = vir::Format::R32Sfloat, .name = "lens starburst aperture"}
  );
  aperture = module.begin_compute({{aperture, vir::Access::ComputeWrite}})
               .with_name("lens starburst aperture")
               .bind_compute_pipeline(render_context.pipeline("lens_starburst_aperture"))
               .bind_image(0, 0, aperture)
               .push_constants(PushConstants(blade_count, roundness))
               .dispatch_invocations_per_pixel(aperture)
               .end_compute()[0];

  const auto target = module.mip(starburst, 0);
  const auto baked = module
                       .begin_compute({{target, vir::Access::ComputeWrite}, {aperture, vir::Access::ComputeSampled}})
                       .with_name("lens starburst bake")
                       .bind_compute_pipeline(render_context.pipeline("lens_starburst_bake"))
                       .bind_image(0, 0, target)
                       .bind_image(0, 1, aperture)
                       .bind_sampler(0, 2, render_context.cached_sampler_handle(LinearSamplerClamped))
                       .dispatch_invocations(GPU::LENS_STARBURST_SIZE, GPU::LENS_STARBURST_SIZE, 1)
                       .end_compute()[0];
  return module.generate_mips(
    module.whole(baked),
    0,
    Texture::calculate_mip_count({GPU::LENS_STARBURST_SIZE, GPU::LENS_STARBURST_SIZE, 1})
  );
}

auto RendererInstance::bind_lens_variables(
  this const RendererInstance& self, vir::Program& program, const PostProcessVariables& variables
) -> void {
  ZoneScoped;

  if (program.has_variable(variables.lens_flare_push)) {
    auto& render_context = *self.renderer.render_context;
    const auto& display_size = self.frame_params.shape.display_size;
    auto settings = self.lens_flare_settings;
    settings.extent = glm::max(display_size / 2u, glm::uvec2(1));
    settings.exposure = self.post_proces_settings.exposure;

    const auto& lights = self.frame_data.lens_flare_lights;
    const auto& ghosts = self.lens_ghosts;
    settings.light_count = static_cast<u32>(lights.size());
    settings.ghost_count = static_cast<u32>(ghosts.size());
    settings.is_sun_transmission_stale = self.is_camera_cut || self.frame_data.is_lens_flare_reset ? 1 : 0;
    settings.starburst_view_index = self.lens_starburst.get_view_index();
    program.set_bytes(variables.lens_flare_push, settings);
    program.set_bytes(variables.lens_streak_length, self.lens_streak_length);
    program.set(variables.lens_flare_instance_count, settings.light_count * (settings.ghost_count + 1));
    program.set(variables.lens_flare_sources, render_context.buffer(self.lens_flare_sources_buffer));

    // never empty so the buffer always binds
    const auto placeholder = GPU::LensFlareLight{};
    const auto light_span = lights.empty() ? std::span(&placeholder, 1) : std::span(lights.data(), lights.size());
    const auto uploaded_lights = render_context.upload_frame_buffer(
      {reinterpret_cast<const u8*>(light_span.data()), light_span.size_bytes()},
      "lens flare lights"
    );
    const auto uploaded_ghosts = render_context.upload_frame_buffer(
      {reinterpret_cast<const u8*>(ghosts.data()), ghosts.size() * sizeof(GPU::LensGhost)},
      "lens ghosts"
    );
    if (!uploaded_lights || !uploaded_ghosts) {
      OX_LOG_ERROR("failed to stage {}", "lens flare buffers");
    }

    program.set(variables.lens_flare_lights, uploaded_lights.value_or(vir::Buffer{}));
    program.set(variables.lens_ghosts, uploaded_ghosts.value_or(vir::Buffer{}));
  }

  if (program.has_variable(variables.lens_dirt_push)) {
    auto settings = self.lens_dirt_settings;
    settings.distortion = self.lens_distortion;
    settings.screen_size = glm::ivec2(self.frame_params.shape.display_size);
    program.set_bytes(variables.lens_dirt_push, settings);
  }
}

static auto record_lens_streak(
  vir::Module& module, RenderContext& render_context, vir::ValueID length, PostProcessContext& context
) -> vir::ValueID {
  ZoneScoped;
  constexpr auto MAX_LEVELS = 7_u32;
  constexpr auto MIN_WIDTH = 4_u32;

  const auto linear_clamped = render_context.cached_sampler_handle(LinearSamplerClamped);
  const auto extent = module.image_extent(context.bloom_downsampled_attachment).value_or(vir::Extent3D{1, 1, 1});
  const auto height = std::max(extent.height / 2, 1u);
  const auto level_width = [&](u32 level) {
    return std::max(extent.width >> (level + 2), 1u);
  };

  auto level_count = 1_u32;
  while (level_count < MAX_LEVELS && level_width(level_count) >= MIN_WIDTH) {
    level_count++;
  }

  auto levels = std::array<vir::ValueID, MAX_LEVELS>{};
  for (u32 level = 0; level < level_count; level++) {
    const auto width = level_width(level);
    const auto source = level > 0 ? levels[level - 1]
                                  : module.mip(
                                      context.bloom_downsampled_attachment,
                                      std::min(Texture::calculate_mip_count(extent) - 1, 1u)
                                    );
    const auto target = module.transient_image(
      {.extent = {width, height, 1}, .format = LENS_FORMAT, .name = "lens streak down"}
    );
    const auto results = module
                           .begin_compute({{target, vir::Access::ComputeWrite}, {source, vir::Access::ComputeSampled}})
                           .with_name("lens streak downsample")
                           .bind_compute_pipeline(render_context.pipeline("lens_streak_downsample"))
                           .bind_image(0, 0, target)
                           .bind_image(0, 1, source)
                           .bind_sampler(0, 2, linear_clamped)
                           .push_constants(PushConstants(width, height))
                           .dispatch_invocations(width, height, 1)
                           .end_compute();
    levels[level] = results[0];
    if (level > 0) {
      levels[level - 1] = results[1];
    } else {
      context.bloom_downsampled_attachment = module.whole(results[1]);
    }
  }

  auto streak = levels[level_count - 1];
  for (auto level = level_count - 1; level > 0; level--) {
    const auto width = level_width(level - 1);
    const auto target = module.transient_image(
      {.extent = {width, height, 1}, .format = LENS_FORMAT, .name = "lens streak up"}
    );
    streak = module
               .begin_compute(
                 {{target, vir::Access::ComputeWrite},
                  {streak, vir::Access::ComputeSampled},
                  {levels[level - 1], vir::Access::ComputeSampled}}
               )
               .with_name("lens streak upsample")
               .bind_compute_pipeline(render_context.pipeline("lens_streak_upsample"))
               .bind_image(0, 0, target)
               .bind_image(0, 1, streak)
               .bind_image(0, 2, levels[level - 1])
               .bind_sampler(0, 3, linear_clamped)
               .push_constants(PushConstants(width, height))
               .push_constants_from_at(8, length)
               .dispatch_invocations(width, height, 1)
               .end_compute()[0];
  }

  return streak;
}

auto RendererInstance::apply_lens_flare(
  vir::Module& module, RenderContext& render_context, FrameRecording& recording, PostProcessContext& context
) -> void {
  ZoneScoped;
  auto& variables = recording.prepared.post_process;
  variables.lens_flare_push = module.declare_bytes_var("lens flare push", sizeof(GPU::LensFlareSettings));
  variables.lens_streak_length = module.declare_bytes_var("lens streak length", sizeof(f32));
  variables.lens_flare_instance_count = module.declare_u32_var("lens flare instances", 0);
  variables.lens_flare_lights = module.declare_buffer_var("lens flare lights", vir::Access::None);
  variables.lens_ghosts = module.declare_buffer_var("lens ghosts", vir::Access::None);
  variables.lens_flare_sources = module.declare_buffer_var("lens flare sources", vir::Access::MemoryRW);

  auto& values = recording.values;
  const auto& shape = recording.shape;
  const auto extent = module.image_extent(context.bloom_downsampled_attachment).value_or(vir::Extent3D{1, 1, 1});

  auto streak = vir::ValueID::Invalid;
  if (shape.has_lens_streak) {
    streak = record_lens_streak(module, render_context, variables.lens_streak_length, context);
  } else {
    streak = module.transient_image({.extent = {1, 1, 1}, .format = LENS_FORMAT, .name = "no lens streak"});
    streak = module.clear(streak, vir::ClearValue::rgba_f32(0.0f, 0.0f, 0.0f, 1.0f));
  }

  auto flare = module.transient_image({.extent = extent, .format = LENS_FORMAT, .name = "lens flare"});
  std::tie(flare, context.bloom_downsampled_attachment, std::ignore) = std::tuple_cat(
    module
      .begin_compute(
        {{flare, vir::Access::ComputeWrite},
         {context.bloom_downsampled_attachment, vir::Access::ComputeSampled},
         {streak, vir::Access::ComputeSampled}}
      )
      .with_name("lens reflections")
      .bind_compute_pipeline(render_context.pipeline("lens_reflections"))
      .bind_image(0, 0, flare)
      .bind_image(0, 1, context.bloom_downsampled_attachment)
      .bind_image(0, 2, streak)
      .bind_sampler(0, 3, render_context.cached_sampler_handle(LinearSamplerClamped))
      .push_constants_from(variables.lens_flare_push)
      .dispatch_invocations(extent.width, extent.height, 1)
      .end_compute()
  );

  auto sources = variables.lens_flare_sources;
  std::tie(sources, std::ignore, values.exposure, context.depth_attachment, context.final_attachment) = std::tuple_cat(
    module
      .begin_compute(
        {{sources, vir::Access::ComputeRW},
         {variables.lens_flare_lights, vir::Access::ComputeRead},
         {values.exposure, vir::Access::ComputeUniformRead},
         {context.depth_attachment, vir::Access::ComputeSampled},
         {context.final_attachment, vir::Access::ComputeSampled}}
      )
      .with_name("lens flare sources")
      .bind_compute_pipeline(render_context.pipeline("lens_flare_sources"))
      .bind_buffer(0, 0, sources)
      .bind_buffer(0, 1, variables.lens_flare_lights)
      .bind_buffer(0, 2, values.exposure)
      .bind_image(0, 3, context.depth_attachment)
      .bind_image(0, 4, context.final_attachment)
      .bind_sampler(0, 5, render_context.cached_sampler_handle(NearestSamplerClamped))
      .bind_sampler(0, 6, render_context.cached_sampler_handle(LinearSamplerClamped))
      .specialize_constant(0, std::to_underlying(shape.scene_flags))
      .push_constants_from(variables.lens_flare_push)
      .dispatch(1, 1, 1)
      .end_compute()
  );

  std::tie(flare, std::ignore, sources) = std::tuple_cat(
    module
      .begin_rendering(
        {{flare, vir::Access::ColorRW},
         {variables.lens_ghosts, vir::Access::VertexRead | vir::Access::FragmentRead},
         {sources, vir::Access::VertexRead}}
      )
      .with_name("lens flare")
      .bind_graphics_pipeline(render_context.pipeline("lens_flare"))
      .set_color_blend(0, vir::BlendPreset::Additive)
      .set_viewport(0, vir::Rect2D::framebuffer())
      .set_scissor(0, vir::Rect2D::framebuffer())
      .bind_buffer(0, 0, variables.lens_ghosts)
      .bind_buffer(0, 1, sources)
      .bind_sampler(0, 2, render_context.cached_sampler_handle(LinearSamplerClamped))
      .push_constants_from(variables.lens_flare_push)
      .draw(VERTICES_PER_FLARE, variables.lens_flare_instance_count)
      .end_rendering()
  );
  module.export_to(sources, vir::Access::MemoryRW);

  context.lens_attachment = flare;
}

auto RendererInstance::apply_lens_dirt(
  vir::Module& module, RenderContext& render_context, FrameRecording& recording, PostProcessContext& context
) -> void {
  ZoneScoped;
  auto& variables = recording.prepared.post_process;
  variables.lens_dirt_push = module.declare_bytes_var("lens dirt push", sizeof(GPU::LensDirtSettings));

  const auto extent = module.image_extent(context.bloom_upsampled_attachment).value_or(vir::Extent3D{1, 1, 1});
  const auto flare = context.lens_attachment;
  const auto lit = module.transient_image({.extent = extent, .format = LENS_FORMAT, .name = "lens dirt"});
  std::tie(context.lens_attachment, std::ignore, context.bloom_upsampled_attachment) = std::tuple_cat(
    module
      .begin_compute(
        {{lit, vir::Access::ComputeWrite},
         {flare, vir::Access::ComputeSampled},
         {context.bloom_upsampled_attachment, vir::Access::ComputeSampled}}
      )
      .with_name("lens dirt")
      .bind_compute_pipeline(render_context.pipeline("lens_dirt"))
      .bind_image(0, 0, lit)
      .bind_image(0, 1, flare)
      .bind_image(0, 2, context.bloom_upsampled_attachment)
      .bind_sampler(0, 3, render_context.cached_sampler_handle(LinearSamplerClamped))
      .push_constants_from(variables.lens_dirt_push)
      .dispatch_invocations(extent.width, extent.height, 1)
      .end_compute()
  );
}
} // namespace ox
