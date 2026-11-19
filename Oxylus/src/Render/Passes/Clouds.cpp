#include <vir/RenderGraph.hpp>
#include <vir/Types.hpp>

#include "Render/RenderContext.hpp"
#include "Render/RendererInstance.hpp"
#include "Render/Utils/PushConstants.hpp"
#include "Render/Utils/Samplers.hpp"
#include "Scene/Components.hpp"

namespace ox {
constexpr static auto CLOUD_SHAPE_NOISE_SIZE = 128_u32;
constexpr static auto CLOUD_WEATHER_SIZE = 512_u32;
constexpr static auto CLOUD_DETAIL_NOISE_SIZE = 64_u32;
constexpr static auto CLOUD_CURL_NOISE_SIZE = 128_u32;

auto RendererInstance::cloud_layer_from_component(const CloudComponent& component) -> GPU::CloudLayer {
  auto layer = GPU::CloudLayer{};
  layer.coverage = component.coverage;
  layer.cloud_type = component.cloud_type;
  layer.type_variation = component.type_variation;
  layer.layer_bottom_km = component.layer_bottom_km;
  layer.layer_thickness_km = std::max(component.layer_thickness_km, 0.01f);
  layer.weather_extent_km = std::max(component.weather_extent_km, 0.1f);
  layer.shape_noise_scale_km = std::max(component.shape_noise_scale_km, 0.01f);
  layer.edge_softness = std::max(component.edge_softness, 0.001f);
  layer.extinction_per_km = component.extinction_per_km;
  layer.light_step_km = component.light_step_km;
  layer.max_distance_km = component.max_distance_km;
  layer.detail_noise_scale_km = std::max(component.detail_noise_scale_km, 0.001f);
  layer.detail_strength = component.detail_strength;
  layer.detail_mix = component.detail_mix;
  layer.curl_noise_scale_km = std::max(component.curl_noise_scale_km, 0.01f);
  layer.curl_strength_km = component.curl_strength_km;
  layer.detail_distance_km = std::max(component.detail_distance_km, 0.01f);
  layer.powder_strength = std::clamp(component.powder_strength, 0.0f, 1.0f);
  // the henyey-greenstein draine fit only holds for 5 to 50 um droplets
  layer.droplet_diameter_um = std::clamp(component.droplet_diameter_um, 5.0f, 50.0f);
  layer.ms_occlusion = std::clamp(component.ms_occlusion, 0.0f, 1.0f);
  // wrenninge's octaves only conserve energy while each scatters no more than it is occluded (frostbite 5.8)
  layer.ms_contribution = std::clamp(component.ms_contribution, 0.0f, layer.ms_occlusion);
  layer.ms_eccentricity = std::clamp(component.ms_eccentricity, 0.0f, 1.0f);
  layer.ms_forward_g = std::clamp(component.ms_forward_g, 0.0f, 0.99f);
  layer.ms_backward_g = std::clamp(component.ms_backward_g, 0.0f, 0.99f);
  layer.ms_backward_weight = std::clamp(component.ms_backward_weight, 0.0f, 1.0f);
  layer.ambient_strength = std::max(component.ambient_strength, 0.0f);
  const auto wind_angle = glm::radians(component.wind_direction_degrees);
  layer.wind_direction = glm::vec2(std::cos(wind_angle), std::sin(wind_angle));
  layer.wind_skew_km = component.wind_skew_km;
  layer.wind_stretch = std::clamp(component.wind_stretch, 0.25f, 8.0f);
  layer.wind_veer = glm::radians(component.wind_veer_degrees);
  layer.wispiness = std::clamp(component.wispiness, 0.0f, 1.0f);
  layer.max_steps = std::clamp(component.max_steps, 1_u32, 1024_u32);
  layer.step_scale = std::clamp(component.step_scale, 0.1f, 8.0f);
  return layer;
}

auto RendererInstance::bind_cloud_variables(
  this const RendererInstance& self, vir::Program& program, const CloudVariables& variables
) -> void {
  ZoneScoped;
  if (!program.has_variable(variables.is_shape_noise_dirty)) {
    return;
  }

  program.set(variables.is_shape_noise_dirty, self.cloud_shape_noise_dirty);
  program.set(variables.is_weather_dirty, self.cloud_weather_dirty);
  program.set_bytes(
    variables.weather_push,
    PushConstants(
      glm::uvec4(self.cloud_seeds[0], self.cloud_seeds[1], self.cloud_seeds[2], self.cloud_seeds[3]),
      glm::uvec4(self.cloud_seeds[4], 0_u32, 0_u32, 0_u32)
    )
  );
}

auto RendererInstance::bake_cloud_shape_noise(
  vir::Module& module, RenderContext& render_context, vir::ValueID noise, vir::ValueID is_dirty
) -> vir::ValueID {
  ZoneScoped;
  return module.set_condition(
    is_dirty,
    [&](vir::Module& arm) {
      return arm.begin_compute({{noise, vir::Access::ComputeWrite}})
        .with_name("cloud shape noise bake")
        .bind_compute_pipeline(render_context.pipeline("cloud_shape_noise_bake"))
        .bind_image(0, 0, noise)
        .dispatch_invocations(CLOUD_SHAPE_NOISE_SIZE, CLOUD_SHAPE_NOISE_SIZE, CLOUD_SHAPE_NOISE_SIZE)
        .end_compute()[0];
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
  vir::Module& module, RenderContext& render_context, vir::ValueID weather, vir::ValueID is_dirty, vir::ValueID push
) -> vir::ValueID {
  ZoneScoped;
  return module.set_condition(
    is_dirty,
    [&](vir::Module& arm) {
      return arm.begin_compute({{weather, vir::Access::ComputeWrite}})
        .with_name("cloud weather bake")
        .bind_compute_pipeline(render_context.pipeline("cloud_weather_bake"))
        .bind_image(0, 0, weather)
        .push_constants_from(push)
        .dispatch_invocations(CLOUD_WEATHER_SIZE, CLOUD_WEATHER_SIZE, GPU::CLOUD_LAYER_COUNT)
        .end_compute()[0];
    },
    [&](vir::Module&) { return weather; }
  );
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
      .push_constants(PushConstants(std::to_underlying(debug_view)))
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
  variables.weather_push = module.declare_bytes_var("cloud weather push", sizeof(glm::uvec4) * 2);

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
  context.weather_attachment = bake_cloud_weather(
    module,
    render_context,
    context.weather_attachment,
    variables.is_weather_dirty,
    variables.weather_push
  );

  const auto& shape = recording.shape;
  // the apply stores through an r11g11b10 view, a transparent background is rgba16f
  if (shape.has_atmosphere && shape.has_directional_light && !shape.is_transparent) {
    variables.params = module.declare_buffer_var("clouds", vir::Access::None);
    context.params_buffer = variables.params;
    apply_clouds(module, render_context, context, shape.debug_view);
  }
}
} // namespace ox
