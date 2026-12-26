#include "Render/Passes/Lighting.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <gir/gir.hpp>
#include <span>
#include <utility>

#include "Render/RenderContext.hpp"
#include "Render/Utils/FilledBuffer.hpp"
#include "Render/Utils/PushConstants.hpp"
#include "Render/Utils/Samplers.hpp"
#include "Utils/OxMath.hpp"

namespace ox {
constexpr static auto TRANSMITTANCE_EXTENT = gir::Extent3D{256, 64, 1};
constexpr static auto MULTISCATTERING_EXTENT = gir::Extent3D{32, 32, 1};
constexpr static auto SKY_CUBEMAP_EXTENT = gir::Extent3D{32, 32, 1};
constexpr static auto SKY_VIEW_EXTENT = gir::Extent3D{312, 192, 1};
constexpr static auto AERIAL_PERSPECTIVE_EXTENT = gir::Extent3D{32, 32, 32};
constexpr static auto SUN_AMBIENT_STRENGTH = 0.15f;
// how often the time in the shaders starts over, so that a float stays precise enough
constexpr static auto SHADER_TIME_PERIOD = 3600.0;

static auto to_lut_size(const gir::Extent3D& extent) -> glm::ivec3 {
  return {static_cast<i32>(extent.width), static_cast<i32>(extent.height), static_cast<i32>(extent.depth)};
}

static auto create_sky_image(const TextureCreateInfo& info) -> Texture {
  auto texture = Texture::create(info);
  texture.clear(
    gir::ClearValue::color(0.0f, 0.0f, 0.0f, 0.0f),
    gir::Access::ComputeSampled | gir::Access::FragmentSampled
  );

  return texture;
}

auto AtmosphereImages::create(this AtmosphereImages& self) -> bool {
  ZoneScoped;

  if (self.transmittance && self.multiscattering && self.cubemap) {
    return true;
  }

  constexpr auto USAGE = gir::ImageUsage::Sampled | gir::ImageUsage::Storage;
  self.baked = nullopt;
  self.transmittance = create_sky_image({
    .format = gir::Format::RGBA16Float,
    .extent = TRANSMITTANCE_EXTENT,
    .usage = USAGE,
  });
  self.multiscattering = create_sky_image({
    .format = gir::Format::RGBA16Float,
    .extent = MULTISCATTERING_EXTENT,
    .usage = USAGE,
  });
  self.cubemap = create_sky_image({
    .format = gir::Format::RGBA16Float,
    .extent = SKY_CUBEMAP_EXTENT,
    .layer_count = 6,
    .image_flags = gir::ImageFlags::CubeCompatible,
    .usage = USAGE,
    .view_type = gir::ImageViewType::Cube,
  });

  return self.transmittance && self.multiscattering && self.cubemap;
}

// the shaders normalize the direction even when there is no sun
static auto sun_of(const SceneLighting& lighting) -> GPU::DirectionalLight {
  return lighting.sun.value_or(GPU::DirectionalLight{.intensity = 0.0f, .direction = glm::vec3(0.0f, 1.0f, 0.0f)});
}

static auto sample_density_profile(
  const GPU::DensityProfileLayer& layer_0, const GPU::DensityProfileLayer& layer_1, f32 height
) -> f32 {
  if (height >= layer_0.width + layer_1.width) {
    return 0.0f;
  }

  const auto& layer = height < layer_0.width ? layer_0 : layer_1;
  const auto exponential = layer.exp_term * std::exp(layer.exp_scale * height);
  return std::max(exponential + layer.linear_term * height + layer.constant_term, 0.0f);
}

static auto integrate_density_layer(const GPU::DensityProfileLayer& layer, f32 start, f32 end) -> f32 {
  auto exponential = layer.exp_term * (end - start);
  if (std::abs(layer.exp_scale) > 1e-6f) {
    exponential = layer.exp_term * (std::exp(layer.exp_scale * end) - std::exp(layer.exp_scale * start)) /
                  layer.exp_scale;
  }

  return exponential + 0.5f * layer.linear_term * (end * end - start * start) + layer.constant_term * (end - start);
}

// the same as in sky.slang
static auto average_density_profile(
  const GPU::DensityProfileLayer& layer_0, const GPU::DensityProfileLayer& layer_1, f32 height_a, f32 height_b
) -> f32 {
  const auto low = std::min(height_a, height_b);
  const auto high = std::max(height_a, height_b);
  if (high - low <= 1e-4f) {
    return sample_density_profile(layer_0, layer_1, 0.5f * (low + high));
  }

  const auto middle = layer_0.width;
  const auto top = layer_0.width + layer_1.width;
  const auto integral = integrate_density_layer(layer_0, std::min(low, middle), std::min(high, middle)) +
                        integrate_density_layer(layer_1, std::clamp(low, middle, top), std::clamp(high, middle, top));
  return std::max(integral / (high - low), 0.0f);
}

// what the "sky transmittance" pass computes for every height and angle, for a single one of them
static auto get_sun_transmittance(const GPU::Atmosphere& atmosphere, f32 eye_radius, f32 sun_cos_theta) -> glm::vec3 {
  constexpr auto STEP_COUNT = 64;

  const auto origin = glm::vec3(0.0f, eye_radius, 0.0f);
  const auto sun_sin_theta = std::sqrt(std::max(1.0f - sun_cos_theta * sun_cos_theta, 0.0f));
  const auto direction = glm::vec3(sun_sin_theta, sun_cos_theta, 0.0f);
  // it starts inside the atmosphere, so the far root is where it leaves
  const auto b = glm::dot(origin, direction);
  const auto c = glm::dot(origin, origin) - atmosphere.atmos_radius * atmosphere.atmos_radius;
  const auto step = (-b + std::sqrt(std::max(b * b - c, 0.0f))) / static_cast<f32>(STEP_COUNT);

  auto optical_depth = glm::vec3(0.0f);
  auto start = std::max(eye_radius - atmosphere.planet_radius, 0.0f);
  for (auto i = 1; i <= STEP_COUNT; i++) {
    const auto position = origin + direction * (static_cast<f32>(i) * step);
    const auto end = std::max(glm::length(position) - atmosphere.planet_radius, 0.0f);
    const auto rayleigh = average_density_profile(atmosphere.rayleigh_layer_0, atmosphere.rayleigh_layer_1, start, end);
    const auto mie = average_density_profile(atmosphere.mie_layer_0, atmosphere.mie_layer_1, start, end);
    const auto ozone = average_density_profile(atmosphere.ozone_layer_0, atmosphere.ozone_layer_1, start, end);
    optical_depth += (atmosphere.rayleigh_scatter * rayleigh + atmosphere.mie_extinction * mie +
                      atmosphere.ozone_absorption * ozone) *
                     step;
    start = end;
  }

  return glm::exp(-optical_depth);
}

auto get_horizon_darkening(const SceneLighting& lighting) -> f32 {
  return lighting.atmosphere ? glm::smoothstep(-0.1f, 0.3f, sun_of(lighting).direction.y) : 1.0f;
}

auto get_sun_illuminance(const SceneLighting& lighting, f32 height) -> glm::vec3 {
  ZoneScoped;

  const auto sun = sun_of(lighting);
  if (!lighting.sun || !lighting.atmosphere) {
    return glm::vec3(sun.intensity);
  }

  const auto& atmosphere = *lighting.atmosphere;
  const auto altitude = std::max(
    atmosphere.base_altitude_km + height * GPU::CAMERA_SCALE_UNIT,
    GPU::PLANET_RADIUS_OFFSET
  );
  const auto transmittance = get_sun_transmittance(atmosphere, atmosphere.planet_radius + altitude, sun.direction.y);
  return sun.intensity * get_horizon_darkening(lighting) * transmittance;
}

static auto draw_atmosphere(
  gir::Module& module,
  RenderContext& render_context,
  const SceneLighting& lighting,
  AtmosphereImages& images,
  const GPU::DirectionalLight& sun,
  const GPU::Camera& camera,
  gir::ValueId camera_buffer
) -> SkyValues {
  ZoneScoped;

  auto atmosphere = *lighting.atmosphere;
  atmosphere.transmittance_lut_size = to_lut_size(TRANSMITTANCE_EXTENT);
  atmosphere.multiscattering_lut_size = to_lut_size(MULTISCATTERING_EXTENT);
  atmosphere.sky_view_lut_size = to_lut_size(SKY_VIEW_EXTENT);
  atmosphere.aerial_perspective_lut_size = to_lut_size(AERIAL_PERSPECTIVE_EXTENT);

  const auto linear_clamped = render_context.sampler_handle(LinearSamplerClamped);
  const auto multiscattering = module.import_image(images.multiscattering.image, images.multiscattering.access);
  const auto sky = SkyValues{
    .environment = filled_buffer(
      module,
      gir::BufferUsage::Uniform | gir::BufferUsage::Storage,
      atmosphere,
      "atmosphere"
    ),
    .transmittance = module.import_image(images.transmittance.image, images.transmittance.access),
    .cubemap = module.import_image(images.cubemap.image, images.cubemap.access),
    .view = module.transient_image({
      .extent = SKY_VIEW_EXTENT,
      .format = gir::Format::RGBA16Float,
      .usage = gir::ImageUsage::Sampled | gir::ImageUsage::Storage,
      .name = "sky view",
    }),
    .aerial_perspective = module.transient_image({
      .extent = AERIAL_PERSPECTIVE_EXTENT,
      .format = gir::Format::RGBA16Float,
      .usage = gir::ImageUsage::Sampled | gir::ImageUsage::Storage,
      .image_type = gir::ImageType::e3D,
      .view_type = gir::ImageViewType::e3D,
      .name = "sky aerial perspective",
    }),
  };

  // these two only follow the settings, not the sun or the camera. A frame that was dropped never computed them
  const auto is_baked = images.baked && std::memcmp(&*images.baked, &atmosphere, sizeof(atmosphere)) == 0 &&
                        images.baked_frame != render_context.last_dropped_frame;
  if (!is_baked) {
    images.baked = atmosphere;
    images.baked_frame = render_context.num_frames;

    module //
      .begin_compute(
        {{sky.transmittance, gir::Access::ComputeWrite}, {sky.environment, gir::Access::ComputeUniformRead}}
      )
      .with_name("sky transmittance")
      .bind_compute_pipeline(render_context.pipeline("sky_transmittance"))
      .bind_image(0, 0, sky.transmittance)
      .bind_buffer(0, 1, sky.environment)
      .dispatch_invocations_per_pixel(sky.transmittance)
      .end_compute();

    module //
      .begin_compute(
        {{sky.transmittance, gir::Access::ComputeSampled},
         {multiscattering, gir::Access::ComputeWrite},
         {sky.environment, gir::Access::ComputeUniformRead}}
      )
      .with_name("sky multiscattering")
      .bind_compute_pipeline(render_context.pipeline("sky_multiscatter"))
      .bind_sampler(0, 0, linear_clamped)
      .bind_image(0, 1, sky.transmittance)
      .bind_image(0, 2, multiscattering)
      .bind_buffer(0, 3, sky.environment)
      .dispatch_invocations_per_pixel(multiscattering)
      .end_compute();
  }

  module //
    .begin_compute(
      {{sky.transmittance, gir::Access::ComputeSampled},
       {multiscattering, gir::Access::ComputeSampled},
       {sky.environment, gir::Access::ComputeUniformRead},
       {sky.view, gir::Access::ComputeWrite}}
    )
    .with_name("sky view")
    .bind_compute_pipeline(render_context.pipeline("sky_view"))
    .bind_sampler(0, 0, linear_clamped)
    .bind_image(0, 1, sky.transmittance)
    .bind_image(0, 2, multiscattering)
    .bind_buffer(0, 3, sky.environment)
    .bind_image(0, 4, sky.view)
    .push_constants(PushConstants(sun.direction, sun.intensity, glm::vec3(camera.position)))
    .dispatch_invocations_per_pixel(sky.view)
    .end_compute();

  // what it gathered under other settings is of no use
  const auto is_history_stale = is_baked ? 0_u32 : 1_u32;
  module //
    .begin_compute(
      {{sky.view, gir::Access::ComputeSampled},
       {sky.transmittance, gir::Access::ComputeSampled},
       {camera_buffer, gir::Access::ComputeUniformRead},
       {sky.cubemap, gir::Access::ComputeRW},
       {sky.environment, gir::Access::ComputeRead}}
    )
    .with_name("sky cubemap")
    .bind_compute_pipeline(render_context.pipeline("sky_ibl"))
    .bind_sampler(0, 0, linear_clamped)
    .bind_image(0, 1, sky.view)
    .bind_image(0, 2, sky.transmittance)
    .bind_buffer(0, 3, camera_buffer)
    .bind_image(0, 4, sky.cubemap)
    .push_constant_address(0, sky.environment)
    .push_constants_at(
      sizeof(u64),
      PushConstants(
        sun.direction,
        sun.intensity,
        SUN_AMBIENT_STRENGTH,
        static_cast<u32>(render_context.num_frames),
        is_history_stale
      )
    )
    .dispatch_invocations(SKY_CUBEMAP_EXTENT.width, SKY_CUBEMAP_EXTENT.height, 6)
    .end_compute();

  module //
    .begin_compute(
      {{sky.transmittance, gir::Access::ComputeSampled},
       {multiscattering, gir::Access::ComputeSampled},
       {sky.environment, gir::Access::ComputeUniformRead},
       {camera_buffer, gir::Access::ComputeUniformRead},
       {sky.aerial_perspective, gir::Access::ComputeWrite}}
    )
    .with_name("sky aerial perspective")
    .bind_compute_pipeline(render_context.pipeline("sky_aerial_perspective"))
    .bind_sampler(0, 0, linear_clamped)
    .bind_image(0, 1, sky.transmittance)
    .bind_image(0, 2, multiscattering)
    .bind_buffer(0, 3, sky.environment)
    .bind_buffer(0, 4, camera_buffer)
    .bind_image(0, 5, sky.aerial_perspective)
    .push_constants(PushConstants(sun.direction, sun.intensity))
    .dispatch_invocations_per_pixel(sky.aerial_perspective)
    .end_compute();

  return sky;
}

auto upload_lights(
  gir::Module& module,
  const RenderContext& render_context,
  std::span<const GPU::Light> lights,
  glm::vec3 camera_position
) -> LightValues {
  ZoneScoped;

  const auto half_size = glm::vec3(GPU::LIGHT_GRID_RESOLUTION) * (GPU::LIGHT_GRID_CELL_SIZE * 0.5f);
  const auto values = LightValues{
    .lights = uploaded_buffer(module, lights, "lights"),
    .count = static_cast<u32>(lights.size()),
    .grid = module.transient_buffer({
      .size = GPU::LIGHT_GRID_CELL_COUNT * sizeof(GPU::LightGridCell),
      .usage = gir::BufferUsage::Storage,
      .location = gir::MemoryLocation::GpuOnly,
      .name = "light grid",
    }),
    .grid_origin = glm::floor((camera_position - half_size) / GPU::LIGHT_GRID_CELL_SIZE) * GPU::LIGHT_GRID_CELL_SIZE,
  };

  module //
    .begin_compute({{values.lights, gir::Access::ComputeRead}, {values.grid, gir::Access::ComputeWrite}})
    .with_name("light grid")
    .bind_compute_pipeline(render_context.pipeline("light_grid"))
    .bind_buffer(0, 0, values.lights)
    .bind_buffer(0, 1, values.grid)
    .push_constants(PushConstants(values.count, values.grid_origin))
    .dispatch_invocations(GPU::LIGHT_GRID_CELL_COUNT)
    .end_compute();

  return values;
}

// how much of the sun reaches every pixel past what the depth shows close to it
static auto trace_sun_contact_shadows(
  gir::Module& module,
  const RenderContext& render_context,
  const GPU::ContactShadowTraceSettings& settings,
  const GPU::DirectionalLight& sun,
  const GPU::Camera& camera,
  gir::ValueId depth
) -> gir::ValueId {
  ZoneScoped;

  const auto visibility = module.transient_image({
    .extent = module.image_info(depth).extent,
    .format = gir::Format::R8Unorm,
    .usage = gir::ImageUsage::Storage | gir::ImageUsage::Sampled,
    .name = "sun contact visibility",
  });
  // the depth is drawn with the jitter, but the matrix doesn't have it
  auto light_clip = camera.projection_view * glm::vec4(sun.direction, 0.0f);
  const auto jitter = 2.0f * camera.temporalaa_jitter / camera.resolution * light_clip.w;
  light_clip += glm::vec4(jitter, 0.0f, 0.0f);

  module //
    .begin_compute({{depth, gir::Access::ComputeSampled}, {visibility, gir::Access::ComputeWrite}})
    .with_name("sun contact shadows")
    .bind_compute_pipeline(render_context.pipeline("contact_shadows"))
    .bind_image(0, 0, depth)
    .bind_image(0, 1, visibility)
    .push_constants(GPU::ContactShadowSettings{.light_clip = light_clip, .trace = settings})
    .dispatch_invocations_per_pixel(visibility)
    .end_compute();

  return visibility;
}

// a scene without an atmosphere
static auto create_plain_sky(gir::Module& module, const GPU::Sky& sky) -> SkyValues {
  ZoneScoped;

  const auto empty_image = [&module](const gir::ImageInfo& info) -> gir::ValueId {
    const auto image = module.transient_image(info);
    module.clear(image, gir::ClearValue::color(0.0f, 0.0f, 0.0f, 0.0f));

    return image;
  };
  constexpr auto USAGE = gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst;
  const auto flat = empty_image({
    .extent = {1, 1, 1},
    .format = gir::Format::RGBA16Float,
    .usage = USAGE,
    .name = "no sky",
  });

  return {
    .environment = filled_buffer(module, gir::BufferUsage::Storage, sky, "sky"),
    .transmittance = flat,
    .cubemap = empty_image({
      .extent = {1, 1, 1},
      .format = gir::Format::RGBA16Float,
      .usage = USAGE,
      .view_type = gir::ImageViewType::Cube,
      .flags = gir::ImageFlags::CubeCompatible,
      .array_layers = 6,
      .name = "no sky cubemap",
    }),
    .view = flat,
    .aerial_perspective = empty_image({
      .extent = {1, 1, 1},
      .format = gir::Format::RGBA16Float,
      .usage = USAGE,
      .image_type = gir::ImageType::e3D,
      .view_type = gir::ImageViewType::e3D,
      .name = "no sky aerial perspective",
    }),
  };
}

auto prepare_lighting(
  gir::Module& module,
  RenderContext& render_context,
  const SceneLighting& lighting,
  const LightValues& lights,
  const ShadowValues& shadows,
  AtmosphereImages& atmosphere_images,
  const GPU::Camera& camera,
  gir::ValueId camera_buffer
) -> LightingValues {
  ZoneScoped;

  auto flags = GPU::SceneFlags::None;
  if (lighting.sun) {
    flags |= GPU::SceneFlags::HasDirectionalLight;
  }
  if (lighting.atmosphere) {
    flags |= GPU::SceneFlags::HasAtmosphere;
  }
  if (lighting.sky) {
    flags |= GPU::SceneFlags::HasSky;
  }
  if (lighting.is_background_transparent) {
    flags |= GPU::SceneFlags::TransparentBackground;
  }
  if (lighting.is_upscaled) {
    flags |= GPU::SceneFlags::HasTemporalUpscaler;
  }

  const auto sun = sun_of(lighting);
  const auto sky = lighting.atmosphere
                     ? draw_atmosphere(module, render_context, lighting, atmosphere_images, sun, camera, camera_buffer)
                     : create_plain_sky(module, lighting.sky.value_or(GPU::Sky{}));
  return {
    .flags = flags,
    .settings = filled_buffer(
      module,
      gir::BufferUsage::Storage,
      GPU::PBRLighting{
        .vsm = shadows.sun_context,
        .sun_direction = sun.direction,
        .sun_intensity = sun.intensity,
        .base_ambient_color = BASE_AMBIENT_COLOR,
        .light_count = lights.count,
        .light_grid_origin = lights.grid_origin,
        .frame_index = static_cast<u32>(render_context.num_frames),
        .time = static_cast<f32>(std::fmod(lighting.time, SHADER_TIME_PERIOD)),
        .contact_shadows = lighting.contact_shadows.value_or(GPU::ContactShadowTraceSettings{}),
        .sun_contact_shadow_strength = lighting.sun_contact_shadow_strength,
      },
      "lighting"
    ),
    .lights = lights,
    .shadows = shadows,
    .sky = sky,
    .froxels = sky.aerial_perspective,
  };
}

auto draw_lighting(
  gir::Module& module,
  RenderContext& render_context,
  const SceneLighting& lighting,
  const LightingValues& values,
  const GPU::Camera& camera,
  gir::ValueId camera_buffer,
  gir::ValueId depth,
  const GBuffer& gbuffer,
  gir::ValueId ambient_occlusion
) -> gir::ValueId {
  ZoneScoped;

  const auto& [scene_flags, settings, lights, shadows, sky, _] = values;
  auto flags = scene_flags;
  if (ambient_occlusion != gir::ValueId::Invalid) {
    flags |= GPU::SceneFlags::HasGTAO;
  }
  const auto has_sun_contact_shadows = lighting.contact_shadows && lighting.sun_contact_shadow_strength > 0.0f;
  if (has_sun_contact_shadows) {
    flags |= GPU::SceneFlags::HasContactShadows;
  }
  // the lighting pass traces the ones of point and spot lights itself
  const auto has_contact_shadow = [](const GPU::Light& light) -> bool {
    return light.contact_shadow_strength > 0.0f;
  };
  if (lighting.contact_shadows && std::ranges::any_of(lighting.lights, has_contact_shadow)) {
    flags |= GPU::SceneFlags::HasLocalContactShadows;
  }

  // there may be nothing occluded
  const auto white = module.transient_image({
    .extent = {1, 1, 1},
    .format = gir::Format::R8Unorm,
    .usage = gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst,
    .name = "white",
  });
  module.clear(white, gir::ClearValue::color(1.0f, 1.0f, 1.0f, 1.0f));
  if (ambient_occlusion == gir::ValueId::Invalid) {
    ambient_occlusion = white;
  }
  auto contact_visibility = white;
  if (has_sun_contact_shadows) {
    contact_visibility =
      trace_sun_contact_shadows(module, render_context, *lighting.contact_shadows, sun_of(lighting), camera, depth);
  }

  const auto color = module.transient_image({
    .extent = module.image_info(depth).extent,
    .format = gir::Format::RGBA16Float,
    .usage = gir::ImageUsage::ColorAttachment | gir::ImageUsage::Sampled | gir::ImageUsage::TransferSrc,
    .name = "lit color",
  });

  auto pass = module
                .begin_rendering(
                  {{color, gir::Access::ColorWrite},
                   {depth, gir::Access::FragmentSampled},
                   {gbuffer.albedo, gir::Access::FragmentSampled},
                   {gbuffer.normal, gir::Access::FragmentSampled},
                   {gbuffer.emissive, gir::Access::FragmentSampled},
                   {gbuffer.metallic_roughness, gir::Access::FragmentSampled},
                   {ambient_occlusion, gir::Access::FragmentSampled},
                   {contact_visibility, gir::Access::FragmentSampled},
                   {camera_buffer, gir::Access::FragmentUniformRead},
                   {settings, gir::Access::FragmentRead},
                   {lights.lights, gir::Access::FragmentRead},
                   {lights.grid, gir::Access::FragmentRead},
                   {shadows.sun_pages, gir::Access::FragmentSampled},
                   {shadows.pointspot_pages, gir::Access::FragmentSampled},
                   {shadows.physical_pages, gir::Access::FragmentSampled},
                   {shadows.clipmaps, gir::Access::FragmentRead},
                   {shadows.pointspot_views, gir::Access::FragmentRead},
                   {sky.environment, gir::Access::FragmentRead},
                   {sky.transmittance, gir::Access::FragmentSampled},
                   {sky.aerial_perspective, gir::Access::FragmentSampled},
                   {sky.cubemap, gir::Access::FragmentSampled},
                   {sky.view, gir::Access::FragmentSampled}}
                )
                .with_name("lighting")
                .bind_graphics_pipeline(
                  render_context.pipeline(lighting.atmosphere ? "pbr_apply" : "pbr_apply_no_atmos")
                )
                .set_viewport(0, gir::Rect2DSpec::framebuffer())
                .set_scissor(0, gir::Rect2DSpec::framebuffer());
  // the other pipeline has no bindings for these
  if (lighting.atmosphere) {
    pass.bind_sampler(0, 0, render_context.sampler_handle(LinearSamplerClamped))
      .bind_image(0, 13, sky.transmittance)
      .bind_image(0, 14, sky.aerial_perspective)
      .bind_image(0, 15, sky.cubemap)
      .bind_image(0, 16, sky.view);
  }

  pass.bind_sampler(0, 1, render_context.sampler_handle(LinearSamplerRepeated))
    .bind_sampler(0, 2, render_context.sampler_handle(NearestSamplerClamped))
    .bind_image(0, 3, depth)
    .bind_image(0, 4, gbuffer.albedo)
    .bind_image(0, 5, gbuffer.normal)
    .bind_image(0, 6, gbuffer.emissive)
    .bind_image(0, 7, gbuffer.metallic_roughness)
    .bind_image(0, 8, ambient_occlusion)
    .bind_buffer(0, 9, camera_buffer)
    .bind_image(0, 10, shadows.sun_pages)
    .bind_image(0, 11, shadows.pointspot_pages)
    .bind_image(0, 12, shadows.physical_pages)
    .bind_image(0, 17, contact_visibility)
    .specialize_constant(0, std::to_underlying(flags))
    .specialize_constant(1, shadows.has_sun ? 1_u32 : 0_u32)
    .push_constant_address(0, sky.environment)
    .push_constant_address(8, settings)
    .push_constant_address(16, lights.lights)
    .push_constant_address(24, lights.grid)
    .push_constant_address(32, shadows.pointspot_views)
    .push_constant_address(40, shadows.clipmaps)
    .draw(3, 1)
    .end_rendering();

  return color;
}
} // namespace ox
