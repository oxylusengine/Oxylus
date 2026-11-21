#include <vir/RenderGraph.hpp>
#include <vir/Types.hpp>

#include "Render/RenderContext.hpp"
#include "Render/RendererInstance.hpp"
#include "Render/Utils/PushConstants.hpp"
#include "Render/Utils/Samplers.hpp"
#include "Scene/Components.hpp"
#include "Utils/Log.hpp"

namespace ox {
constexpr static auto CLOUD_SHAPE_NOISE_SIZE = 128_u32;
constexpr static auto CLOUD_WEATHER_SIZE = 512_u32;
constexpr static auto CLOUD_DETAIL_NOISE_SIZE = 64_u32;
constexpr static auto CLOUD_CURL_NOISE_SIZE = 128_u32;
constexpr static auto CLOUD_SHADOW_SIZE = 256_u32;
constexpr static auto CLOUD_SHADOW_SLICES = 128_u32;
// wrenninge's octaves only conserve energy while each one scatters no more than it is occluded
constexpr static auto CLOUD_MS_OCTAVE_COUNT = 8_u32;
constexpr static auto CLOUD_MS_OCCLUSION = 0.7f;
constexpr static auto CLOUD_MS_CONTRIBUTION = std::min(0.7f, CLOUD_MS_OCCLUSION);
constexpr static auto CLOUD_MS_ECCENTRICITY = 0.65f;
constexpr static auto CLOUD_MS_EXTRAPOLATION = 1.0f;
// sigma_t [1/km] = 3000 * content [g/m3] / diameter [um] for water, 1636 per effective radius for ice
constexpr static auto WATER_EXTINCTION_PER_G_UM = 1500.0f;
constexpr static auto ICE_EXTINCTION_PER_G_UM = 1636.0f;
constexpr static auto DROPLET_DIAMETER_PER_RADIUS = 1.75f;

auto RendererInstance::cloud_layer_from_component(const CloudComponent& component) -> GPU::CloudLayer {
  auto layer = GPU::CloudLayer{};
  layer.form = component.form;
  layer.phase = component.phase;
  layer.seed = component.seed;
  layer.coverage = std::clamp(component.coverage, 0.0f, 1.0f);
  layer.coverage_variation = std::clamp(component.coverage_variation, 0.0f, 1.0f);
  layer.layer_bottom_km = component.layer_bottom_km;
  layer.layer_thickness_km = std::max(component.layer_thickness_km, 0.01f);
  layer.weather_extent_km = std::max(component.weather_extent_km, 0.1f);
  layer.cloud_size_km = std::max(component.cloud_size_km, 0.01f);
  layer.size_spread = std::clamp(component.size_spread, 0.0f, 1.0f);
  layer.aspect = std::max(component.aspect, 0.05f);
  layer.aspect_spread = std::clamp(component.aspect_spread, 0.0f, 2.0f);
  layer.base_water_fraction = std::clamp(component.base_water_fraction, 0.0f, 1.0f);
  layer.billow_scale_km = std::max(component.billow_scale_km, 0.01f);
  layer.billow_depth_km = std::max(component.billow_depth_km, 0.0f);
  layer.detail_scale_km = std::max(component.detail_scale_km, 0.001f);
  layer.detail_depth_km = std::max(component.detail_depth_km, 0.0f);
  layer.edge_width_km = std::max(component.edge_width_km, 0.001f);
  layer.edge_softness = std::max(component.edge_softness, 0.001f);
  layer.dome_roundness = std::clamp(component.dome_roundness, 1.0f, 6.0f);
  layer.curl_scale_km = std::max(component.curl_scale_km, 0.01f);
  layer.curl_strength_km = component.curl_strength_km;
  layer.max_distance_km = component.max_distance_km;
  layer.detail_distance_km = std::max(component.detail_distance_km, 0.01f);

  const auto effective_radius_um = std::max(component.effective_radius_um, 1.0f);
  const auto water_content_g_m3 = std::max(component.water_content_g_m3, 0.0f);
  const auto is_ice = component.phase == GPU::CloudPhase::Ice;
  layer.extinction_per_km = (is_ice ? ICE_EXTINCTION_PER_G_UM : WATER_EXTINCTION_PER_G_UM) * water_content_g_m3 /
                            effective_radius_um;
  // the henyey-greenstein draine fit takes a diameter and only holds for 5 to 50 um droplets
  layer.droplet_diameter_um = std::clamp(DROPLET_DIAMETER_PER_RADIUS * effective_radius_um, 5.0f, 50.0f);
  layer.ms_contribution = CLOUD_MS_CONTRIBUTION;
  layer.ms_occlusion = CLOUD_MS_OCCLUSION;
  layer.ms_eccentricity = CLOUD_MS_ECCENTRICITY;
  layer.ms_octave_count = CLOUD_MS_OCTAVE_COUNT;
  layer.ms_extrapolation = CLOUD_MS_EXTRAPOLATION;
  const auto wind_angle = glm::radians(component.wind_direction_degrees);
  layer.wind_direction = glm::vec2(std::cos(wind_angle), std::sin(wind_angle));
  layer.wind_skew_km = component.wind_skew_km;
  layer.wind_stretch = std::clamp(component.wind_stretch, 0.25f, 8.0f);
  layer.wind_veer = glm::radians(component.wind_veer_degrees);
  layer.max_steps = std::clamp(component.max_steps, 1_u32, 1024_u32);
  layer.step_scale = std::clamp(component.step_scale, 0.1f, 8.0f);
  return layer;
}

auto RendererInstance::cloud_weather_hash(const GPU::CloudLayer& layer) -> u64 {
  auto hash = 0xcbf29ce484222325_u64;
  const auto mix = [&hash]<typename T>(const T& value) {
    for (const auto byte : std::span<const u8>(reinterpret_cast<const u8*>(&value), sizeof(T))) {
      hash = (hash ^ byte) * 0x100000001b3_u64;
    }
  };

  mix(layer.form);
  mix(layer.seed);
  mix(layer.coverage);
  mix(layer.coverage_variation);
  mix(layer.layer_thickness_km);
  mix(layer.weather_extent_km);
  mix(layer.cloud_size_km);
  mix(layer.size_spread);
  mix(layer.aspect);
  mix(layer.aspect_spread);
  return hash;
}

auto RendererInstance::bind_cloud_variables(
  this const RendererInstance& self, vir::Program& program, const CloudVariables& variables
) -> void {
  ZoneScoped;
  if (!program.has_variable(variables.is_shape_noise_dirty)) {
    return;
  }

  program.set(variables.is_shape_noise_dirty, self.cloud_shape_noise_dirty);
  if (program.has_variable(variables.reference_radiance)) {
    program.set(variables.reference_radiance, self.cloud_reference_radiance.attachment_info());
    program.set(variables.reference_distance, self.cloud_reference_distance.attachment_info());
    program.set_bytes(variables.reference_push, PushConstants(self.cloud_reference_sample_index));
  }
  program.set(variables.is_weather_dirty, self.cloud_weather_dirty);
}

auto RendererInstance::is_cloud_reference_view(GPU::DebugView debug_view) -> bool {
  return debug_view == GPU::DebugView::CloudReference || debug_view == GPU::DebugView::CloudReferenceSplit;
}

auto RendererInstance::allocate_cloud_reference_resources(this RendererInstance& self, const glm::uvec2 render_size)
  -> void {
  ZoneScoped;

  const auto size = glm::uvec2((render_size.x + 3_u32) / 4_u32, (render_size.y + 3_u32) / 4_u32);
  if (self.cloud_reference_size == size) {
    return;
  }

  constexpr auto usage = vir::ImageUsageFlags::Storage | vir::ImageUsageFlags::Sampled |
                         vir::ImageUsageFlags::TransferDst;
  const auto extent = vir::Extent3D{size.x, size.y, 1};
  self.cloud_reference_radiance = Texture::create(
    {.format = vir::Format::RGBA32Sfloat, .extent = extent, .usage = usage}
  );
  self.cloud_reference_distance = Texture::create(
    {.format = vir::Format::RG32Sfloat, .extent = extent, .usage = usage}
  );

  auto module = vir::Module{};
  const auto black = vir::ClearValue::rgba_f32(0.0f, 0.0f, 0.0f, 0.0f);
  for (const auto* texture : {&self.cloud_reference_radiance, &self.cloud_reference_distance}) {
    const auto cleared = module.clear(texture->import_discarded(module, vir::Access::None), black);
    module.export_to(cleared, vir::Access::ComputeSampled);
  }

  if (const auto initialized = self.renderer.render_context->execute_blocking(std::move(module)); !initialized) {
    OX_LOG_FATAL("failed to initialize the cloud reference images ({})", std::to_underlying(initialized.error()));
  }

  self.cloud_reference_size = size;
  self.cloud_reference_hash = 0;
}

auto RendererInstance::update_cloud_reference(this RendererInstance& self, const FrameShape& shape) -> void {
  ZoneScoped;

  if (!is_cloud_reference_view(shape.debug_view)) {
    self.cloud_reference_hash = 0;
    self.cloud_reference_sample_index = 0;
    return;
  }

  auto hash = 0xcbf29ce484222325_u64;
  const auto mix = [&hash](std::span<const u8> bytes) {
    for (const auto byte : bytes) {
      hash = (hash ^ byte) * 0x100000001b3_u64;
    }
  };
  const auto mix_value = [&mix]<typename T>(const T& value) {
    mix({reinterpret_cast<const u8*>(&value), sizeof(T)});
  };

  const auto& camera = self.camera_data;
  mix_value(camera.view);
  mix_value(camera.projection);
  mix_value(camera.position);
  mix_value(camera.resolution);
  mix_value(self.directional_light.direction);
  mix_value(self.directional_light.intensity);
  mix_value(self.atmosphere);

  auto clouds = self.cloud_params;
  clouds.frame_index = 0;
  for (auto& layer : clouds.layers) {
    layer.wind_frame_delta_km = glm::vec2(0.0f);
  }
  mix_value(clouds);

  const auto is_changed = hash != self.cloud_reference_hash;
  self.cloud_reference_hash = hash;
  self.cloud_reference_sample_index = is_changed ? 0_u32 : self.cloud_reference_sample_index + 1_u32;
}

auto RendererInstance::trace_cloud_reference(
  vir::Module& module, RenderContext& render_context, CloudContext& context, glm::uvec2 render_size
) -> void {
  ZoneScoped;
  const auto linear_repeated = render_context.cached_sampler_handle(LinearSamplerRepeated);
  const auto linear_clamped = render_context.cached_sampler_handle(LinearSamplerClamped);

  std::tie(
    context.depth_attachment,
    context.weather_attachment,
    context.shape_noise_attachment,
    context.detail_noise_attachment,
    context.curl_noise_attachment,
    context.sky_transmittance_lut_attachment,
    context.sky_view_lut_attachment,
    context.camera_buffer,
    context.params_buffer,
    context.atmosphere_buffer,
    context.reference_radiance_attachment,
    context.reference_distance_attachment
  ) = std::tuple_cat( //
    module
      .begin_compute(
        {{context.depth_attachment, vir::Access::ComputeSampled},
         {context.weather_attachment, vir::Access::ComputeSampled},
         {context.shape_noise_attachment, vir::Access::ComputeSampled},
         {context.detail_noise_attachment, vir::Access::ComputeSampled},
         {context.curl_noise_attachment, vir::Access::ComputeSampled},
         {context.sky_transmittance_lut_attachment, vir::Access::ComputeSampled},
         {context.sky_view_lut_attachment, vir::Access::ComputeSampled},
         {context.camera_buffer, vir::Access::ComputeUniformRead},
         {context.params_buffer, vir::Access::ComputeUniformRead},
         {context.atmosphere_buffer, vir::Access::ComputeRead},
         {context.reference_radiance_attachment, vir::Access::ComputeRW},
         {context.reference_distance_attachment, vir::Access::ComputeRW}}
      )
      .with_name("clouds reference")
      .bind_compute_pipeline(render_context.pipeline("clouds_reference"))
      .bind_sampler(0, 0, linear_repeated)
      .bind_sampler(0, 1, linear_clamped)
      .bind_buffer(0, 2, context.camera_buffer)
      .bind_buffer(0, 3, context.params_buffer)
      .bind_image(0, 4, context.depth_attachment)
      .bind_image(0, 5, context.weather_attachment)
      .bind_image(0, 6, context.shape_noise_attachment)
      .bind_image(0, 7, context.detail_noise_attachment)
      .bind_image(0, 8, context.curl_noise_attachment)
      .bind_image(0, 9, context.sky_transmittance_lut_attachment)
      .bind_image(0, 10, context.sky_view_lut_attachment)
      .bind_image(0, 11, context.reference_radiance_attachment)
      .bind_image(0, 12, context.reference_distance_attachment)
      .push_constant_address(0, context.atmosphere_buffer)
      .push_constants_from_at(8, context.reference_push)
      .dispatch_invocations((render_size.x + 3_u32) / 4_u32, (render_size.y + 3_u32) / 4_u32, 1)
      .end_compute()
  );
}

auto RendererInstance::bake_cloud_shape_noise(
  vir::Module& module, RenderContext& render_context, vir::ValueID noise, vir::ValueID is_dirty
) -> vir::ValueID {
  ZoneScoped;
  return module.set_condition(
    is_dirty,
    [&](vir::Module& arm) {
      const auto top = arm.mip(noise, 0);
      const auto baked = arm.begin_compute({{top, vir::Access::ComputeWrite}})
                           .with_name("cloud shape noise bake")
                           .bind_compute_pipeline(render_context.pipeline("cloud_shape_noise_bake"))
                           .bind_image(0, 0, top)
                           .dispatch_invocations(CLOUD_SHAPE_NOISE_SIZE, CLOUD_SHAPE_NOISE_SIZE, CLOUD_SHAPE_NOISE_SIZE)
                           .end_compute()[0];
      return arm.generate_mips(arm.whole(baked), 0, CloudContext::SHAPE_NOISE_LEVEL_COUNT);
    },
    [&](vir::Module&) { return noise; }
  );
}

auto RendererInstance::bake_cloud_detail_noise(
  vir::Module& module, RenderContext& render_context, vir::ValueID noise, vir::ValueID is_dirty
) -> vir::ValueID {
  ZoneScoped;
  return module.set_condition(
    is_dirty,
    [&](vir::Module& arm) {
      return arm.begin_compute({{noise, vir::Access::ComputeWrite}})
        .with_name("cloud detail noise bake")
        .bind_compute_pipeline(render_context.pipeline("cloud_detail_noise_bake"))
        .bind_image(0, 0, noise)
        .dispatch_invocations(CLOUD_DETAIL_NOISE_SIZE, CLOUD_DETAIL_NOISE_SIZE, CLOUD_DETAIL_NOISE_SIZE)
        .end_compute()[0];
    },
    [&](vir::Module&) { return noise; }
  );
}

auto RendererInstance::bake_cloud_curl_noise(
  vir::Module& module, RenderContext& render_context, vir::ValueID noise, vir::ValueID is_dirty
) -> vir::ValueID {
  ZoneScoped;
  return module.set_condition(
    is_dirty,
    [&](vir::Module& arm) {
      return arm.begin_compute({{noise, vir::Access::ComputeWrite}})
        .with_name("cloud curl noise bake")
        .bind_compute_pipeline(render_context.pipeline("cloud_curl_noise_bake"))
        .bind_image(0, 0, noise)
        .dispatch_invocations(CLOUD_CURL_NOISE_SIZE, CLOUD_CURL_NOISE_SIZE, 1)
        .end_compute()[0];
    },
    [&](vir::Module&) { return noise; }
  );
}

auto RendererInstance::bake_cloud_weather(
  vir::Module& module, RenderContext& render_context, vir::ValueID weather, vir::ValueID is_dirty, vir::ValueID params
) -> std::array<vir::ValueID, 2> {
  ZoneScoped;
  return module.set_condition(
    is_dirty,
    [&](vir::Module& arm) {
      const auto top = arm.mip(weather, 0);
      const auto [baked, params_out] = //
        arm.begin_compute({{top, vir::Access::ComputeWrite}, {params, vir::Access::ComputeUniformRead}})
          .with_name("cloud weather bake")
          .bind_compute_pipeline(render_context.pipeline("cloud_weather_bake"))
          .bind_image(0, 0, top)
          .bind_buffer(0, 1, params)
          .dispatch_invocations(CLOUD_WEATHER_SIZE, CLOUD_WEATHER_SIZE, GPU::CLOUD_LAYER_COUNT)
          .end_compute();
      return std::array{arm.generate_mips(arm.whole(baked), 0, CloudContext::WEATHER_LEVEL_COUNT), params_out};
    },
    [&](vir::Module&) { return std::array{weather, params}; }
  );
}

auto RendererInstance::bake_cloud_shadow_volume(
  vir::Module& module, RenderContext& render_context, CloudContext& context
) -> std::array<vir::ValueID, 2> {
  ZoneScoped;
  auto volume = module.transient_image({
    .extent = {CLOUD_SHADOW_SIZE, CLOUD_SHADOW_SIZE, CLOUD_SHADOW_SLICES},
    .format = vir::Format::R16Sfloat,
    .usage = vir::ImageUsageFlags::Storage | vir::ImageUsageFlags::Sampled,
    .image_type = vir::ImageType::e3D,
    .name = "cloud shadow volume",
  });

  std::tie(
    volume,
    context.camera_buffer,
    context.atmosphere_buffer,
    context.params_buffer,
    context.weather_attachment,
    context.shape_noise_attachment,
    context.detail_noise_attachment,
    context.curl_noise_attachment
  ) = std::tuple_cat( //
    module
      .begin_compute(
        {{volume, vir::Access::ComputeWrite},
         {context.camera_buffer, vir::Access::ComputeUniformRead},
         {context.atmosphere_buffer, vir::Access::ComputeUniformRead},
         {context.params_buffer, vir::Access::ComputeUniformRead},
         {context.weather_attachment, vir::Access::ComputeSampled},
         {context.shape_noise_attachment, vir::Access::ComputeSampled},
         {context.detail_noise_attachment, vir::Access::ComputeSampled},
         {context.curl_noise_attachment, vir::Access::ComputeSampled}}
      )
      .with_name("cloud shadow volume")
      .bind_compute_pipeline(render_context.pipeline("cloud_shadow_volume"))
      .bind_sampler(0, 0, render_context.cached_sampler_handle(LinearSamplerRepeated))
      .bind_buffer(0, 1, context.camera_buffer)
      .bind_buffer(0, 2, context.atmosphere_buffer)
      .bind_buffer(0, 3, context.params_buffer)
      .bind_image(0, 4, context.weather_attachment)
      .bind_image(0, 5, context.shape_noise_attachment)
      .bind_image(0, 6, context.detail_noise_attachment)
      .bind_image(0, 7, context.curl_noise_attachment)
      .bind_image(0, 8, volume)
      .dispatch_invocations(CLOUD_SHADOW_SIZE, CLOUD_SHADOW_SIZE, 1)
      .end_compute()
  );

  auto near_volume = module.transient_image({
    .extent = {CLOUD_SHADOW_SIZE, CLOUD_SHADOW_SIZE, CLOUD_SHADOW_SLICES},
    .format = vir::Format::R16Sfloat,
    .usage = vir::ImageUsageFlags::Storage | vir::ImageUsageFlags::Sampled,
    .image_type = vir::ImageType::e3D,
    .name = "cloud near shadow volume",
  });

  std::tie(
    near_volume,
    volume,
    context.camera_buffer,
    context.atmosphere_buffer,
    context.params_buffer,
    context.weather_attachment,
    context.shape_noise_attachment,
    context.detail_noise_attachment,
    context.curl_noise_attachment
  ) = std::tuple_cat( //
    module
      .begin_compute(
        {{near_volume, vir::Access::ComputeWrite},
         {volume, vir::Access::ComputeSampled},
         {context.camera_buffer, vir::Access::ComputeUniformRead},
         {context.atmosphere_buffer, vir::Access::ComputeUniformRead},
         {context.params_buffer, vir::Access::ComputeUniformRead},
         {context.weather_attachment, vir::Access::ComputeSampled},
         {context.shape_noise_attachment, vir::Access::ComputeSampled},
         {context.detail_noise_attachment, vir::Access::ComputeSampled},
         {context.curl_noise_attachment, vir::Access::ComputeSampled}}
      )
      .with_name("cloud near shadow volume")
      .bind_compute_pipeline(render_context.pipeline("cloud_shadow_near_volume"))
      .bind_sampler(0, 0, render_context.cached_sampler_handle(LinearSamplerRepeated))
      .bind_buffer(0, 1, context.camera_buffer)
      .bind_buffer(0, 2, context.atmosphere_buffer)
      .bind_buffer(0, 3, context.params_buffer)
      .bind_image(0, 4, context.weather_attachment)
      .bind_image(0, 5, context.shape_noise_attachment)
      .bind_image(0, 6, context.detail_noise_attachment)
      .bind_image(0, 7, context.curl_noise_attachment)
      .bind_image(0, 8, near_volume)
      .bind_image(0, 9, volume)
      .dispatch_invocations(CLOUD_SHADOW_SIZE, CLOUD_SHADOW_SIZE, 1)
      .end_compute()
  );
  return {volume, near_volume};
}

auto RendererInstance::apply_clouds(
  vir::Module& module, RenderContext& render_context, CloudContext& context, GPU::DebugView debug_view
) -> void {
  ZoneScoped;
  const auto linear_repeated = render_context.cached_sampler_handle(LinearSamplerRepeated);
  const auto linear_clamped = render_context.cached_sampler_handle(LinearSamplerClamped);

  std::tie(
    context.final_attachment,
    context.depth_attachment,
    context.velocity_attachment,
    context.weather_attachment,
    context.shape_noise_attachment,
    context.detail_noise_attachment,
    context.curl_noise_attachment,
    context.sky_transmittance_lut_attachment,
    context.sky_multiscatter_lut_attachment,
    context.sky_cubemap_attachment,
    context.reference_radiance_attachment,
    context.reference_distance_attachment,
    context.shadow_volume_attachment,
    context.near_shadow_volume_attachment,
    context.camera_buffer,
    context.atmosphere_buffer,
    context.params_buffer
  ) = std::tuple_cat( //
    module
      .begin_compute(
        {{context.final_attachment, vir::Access::ComputeRW},
         {context.depth_attachment, vir::Access::ComputeSampled},
         {context.velocity_attachment, vir::Access::ComputeRW},
         {context.weather_attachment, vir::Access::ComputeSampled},
         {context.shape_noise_attachment, vir::Access::ComputeSampled},
         {context.detail_noise_attachment, vir::Access::ComputeSampled},
         {context.curl_noise_attachment, vir::Access::ComputeSampled},
         {context.sky_transmittance_lut_attachment, vir::Access::ComputeSampled},
         {context.sky_multiscatter_lut_attachment, vir::Access::ComputeSampled},
         {context.sky_cubemap_attachment, vir::Access::ComputeSampled},
         {context.reference_radiance_attachment, vir::Access::ComputeSampled},
         {context.reference_distance_attachment, vir::Access::ComputeSampled},
         {context.shadow_volume_attachment, vir::Access::ComputeSampled},
         {context.near_shadow_volume_attachment, vir::Access::ComputeSampled},
         {context.camera_buffer, vir::Access::ComputeUniformRead},
         {context.atmosphere_buffer, vir::Access::ComputeUniformRead},
         {context.params_buffer, vir::Access::ComputeUniformRead}}
      )
      .with_name("clouds apply")
      .bind_compute_pipeline(render_context.pipeline("clouds_apply"))
      .bind_sampler(0, 0, linear_repeated)
      .bind_sampler(0, 1, linear_clamped)
      .bind_buffer(0, 2, context.camera_buffer)
      .bind_buffer(0, 3, context.atmosphere_buffer)
      .bind_buffer(0, 4, context.params_buffer)
      .bind_image(0, 5, context.depth_attachment)
      .bind_image(0, 6, context.weather_attachment)
      .bind_image(0, 7, context.shape_noise_attachment)
      .bind_image(0, 8, context.sky_transmittance_lut_attachment)
      .bind_image(0, 9, context.sky_cubemap_attachment)
      .bind_image(0, 10, context.final_attachment)
      .bind_image(0, 11, context.velocity_attachment)
      .bind_image(0, 12, context.detail_noise_attachment)
      .bind_image(0, 13, context.curl_noise_attachment)
      .bind_image(0, 14, context.sky_multiscatter_lut_attachment)
      .bind_image(0, 15, context.reference_radiance_attachment)
      .bind_image(0, 16, context.reference_distance_attachment)
      .bind_image(0, 17, context.shadow_volume_attachment)
      .bind_image(0, 18, context.near_shadow_volume_attachment)
      .push_constants(PushConstants(std::to_underlying(debug_view)))
      .push_constants_from_at(4, context.reference_push)
      .dispatch_invocations_per_pixel(context.final_attachment)
      .end_compute()
  );
}

auto RendererInstance::draw_clouds(
  this RendererInstance& self, vir::Module& module, FrameRecording& recording, CloudContext& context
) -> void {
  ZoneScoped;
  auto& render_context = *self.renderer.render_context;
  auto& variables = recording.prepared.clouds;
  variables.is_shape_noise_dirty = module.declare_bool_var("cloud shape noise dirty", false);
  variables.is_weather_dirty = module.declare_bool_var("cloud weather dirty", false);
  variables.params = module.declare_buffer_var("clouds", vir::Access::None);
  context.params_buffer = variables.params;

  context.shape_noise_attachment = bake_cloud_shape_noise(
    module,
    render_context,
    context.shape_noise_attachment,
    variables.is_shape_noise_dirty
  );
  context.detail_noise_attachment = bake_cloud_detail_noise(
    module,
    render_context,
    context.detail_noise_attachment,
    variables.is_shape_noise_dirty
  );
  context.curl_noise_attachment = bake_cloud_curl_noise(
    module,
    render_context,
    context.curl_noise_attachment,
    variables.is_shape_noise_dirty
  );
  std::tie(context.weather_attachment, context.params_buffer) = std::tuple_cat(bake_cloud_weather(
    module,
    render_context,
    context.weather_attachment,
    variables.is_weather_dirty,
    context.params_buffer
  ));

  const auto& shape = recording.shape;
  // the apply stores through an r11g11b10 view, a transparent background is rgba16f
  if (shape.has_atmosphere && shape.has_directional_light && !shape.is_transparent) {
    variables.reference_push = module.declare_bytes_var("cloud reference push", sizeof(u32));
    variables.reference_radiance = module.declare_image_var(
      "cloud reference radiance",
      vir::Format::RGBA32Sfloat,
      vir::Access::ComputeSampled
    );
    variables.reference_distance = module.declare_image_var(
      "cloud reference distance",
      vir::Format::RG32Sfloat,
      vir::Access::ComputeSampled
    );
    context.reference_push = variables.reference_push;
    context.reference_radiance_attachment = variables.reference_radiance;
    context.reference_distance_attachment = variables.reference_distance;
    if (is_cloud_reference_view(shape.debug_view)) {
      trace_cloud_reference(module, render_context, context, shape.render_size);
    }

    std::tie(
      context.shadow_volume_attachment,
      context.near_shadow_volume_attachment
    ) = bake_cloud_shadow_volume(module, render_context, context);
    apply_clouds(module, render_context, context, shape.debug_view);
  }
}
} // namespace ox
