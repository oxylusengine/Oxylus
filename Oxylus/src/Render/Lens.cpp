#include "Render/Lens.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <glm/common.hpp>
#include <glm/geometric.hpp>
#include <glm/gtc/constants.hpp>
#include <glm/mat4x4.hpp>
#include <limits>

#include "Scene/Components.hpp"

namespace ox {
constexpr static auto MAX_LENS_SURFACES = 28_sz;

// the Nikkor 28-75mm f/2.8 at its wide end, US patent 5,835,272
constexpr static auto ZOOM_SURFACES = std::to_array<LensSurface>({
  {72.747f, 2.3f, 1.603f, 60.6f, 29.0f, 0.53f},
  {37.0f, 13.0f, 1.0f, 0.0f, 29.0f, 0.6f},
  {-172.809f, 2.1f, 1.58913f, 61.2f, 26.2f, 0.57f},
  {39.894f, 1.0f, 1.0f, 0.0f, 26.2f, 0.66f},
  {49.82f, 4.4f, 1.86074f, 23.1f, 20.0f, 0.44f},
  {74.75f, 53.142f, 1.0f, 0.0f, 20.0f, 0.54f},
  {63.402f, 1.6f, 1.86074f, 23.1f, 16.1f, 0.68f},
  {37.53f, 8.6f, 1.5168f, 64.1f, 16.1f, 0.46f},
  {-75.887f, 1.6f, 1.80458f, 25.5f, 16.0f, 0.58f},
  {-97.792f, 7.063f, 1.0f, 0.0f, 16.5f, 0.64f},
  {96.034f, 3.6f, 1.62041f, 60.1f, 18.0f, 0.48f},
  {261.743f, 0.1f, 1.0f, 0.0f, 18.0f, 0.56f},
  {54.262f, 6.0f, 1.6968f, 55.5f, 18.0f, 0.44f},
  {-5995.277f, 1.532f, 1.0f, 0.0f, 18.0f, 0.62f},
  {0.0f, 2.8f, 1.0f, 0.0f, 11.6f, 0.0f},
  {-74.414f, 2.2f, 1.90265f, 35.7f, 13.0f, 0.5f},
  {-62.929f, 1.45f, 1.5168f, 64.1f, 13.0f, 0.66f},
  {121.38f, 2.5f, 1.0f, 0.0f, 13.1f, 0.45f},
  {-85.723f, 1.4f, 1.49782f, 82.6f, 13.0f, 0.6f},
  {31.093f, 2.6f, 1.80458f, 25.5f, 13.1f, 0.54f},
  {84.758f, 16.889f, 1.0f, 0.0f, 13.0f, 0.5f},
  {459.69f, 1.4f, 1.86074f, 23.1f, 15.0f, 0.53f},
  {40.24f, 7.3f, 1.49782f, 82.6f, 15.0f, 0.66f},
  {-49.771f, 0.1f, 1.0f, 0.0f, 15.2f, 0.5f},
  {62.369f, 7.0f, 1.67025f, 57.3f, 16.0f, 0.47f},
  {-76.454f, 5.2f, 1.0f, 0.0f, 16.0f, 0.65f},
  {-32.524f, 2.0f, 1.80454f, 39.6f, 17.0f, 0.46f},
  {-50.194f, 0.0f, 1.0f, 0.0f, 17.0f, 0.6f},
});

// the sources of the other three only give the refractive index, their abbe numbers are estimates
constexpr static auto DOUBLE_GAUSS_SURFACES = std::to_array<LensSurface>({
  {29.475f, 3.76f, 1.67f, 47.0f, 12.6f, 0.53f},
  {84.83f, 0.12f, 1.0f, 0.0f, 12.6f, 0.62f},
  {19.275f, 4.025f, 1.67f, 47.0f, 11.5f, 0.46f},
  {40.77f, 3.275f, 1.699f, 30.0f, 11.5f, 0.58f},
  {12.75f, 5.705f, 1.0f, 0.0f, 9.0f, 0.66f},
  {0.0f, 4.5f, 1.0f, 0.0f, 8.55f, 0.0f},
  {-14.495f, 1.18f, 1.603f, 38.0f, 8.5f, 0.44f},
  {40.77f, 6.065f, 1.658f, 51.0f, 10.0f, 0.6f},
  {-20.385f, 0.19f, 1.0f, 0.0f, 10.0f, 0.56f},
  {437.065f, 3.22f, 1.717f, 48.0f, 10.0f, 0.68f},
  {-39.73f, 0.0f, 1.0f, 0.0f, 10.0f, 0.48f},
});

constexpr static auto WIDE_SURFACES = std::to_array<LensSurface>({
  {35.98738f, 1.21638f, 1.54f, 59.0f, 11.858f, 0.58f},
  {11.69718f, 9.9957f, 1.0f, 0.0f, 8.998f, 0.66f},
  {13.08714f, 5.12622f, 1.772f, 49.6f, 6.182f, 0.5f},
  {-22.63294f, 1.76924f, 1.617f, 36.6f, 4.906f, 0.44f},
  {71.05802f, 0.8184f, 1.0f, 0.0f, 4.576f, 0.6f},
  {0.0f, 2.27766f, 1.0f, 0.0f, 4.378f, 0.0f},
  {-9.58584f, 2.43254f, 1.617f, 36.6f, 4.092f, 0.68f},
  {-11.28864f, 0.11506f, 1.0f, 0.0f, 4.576f, 0.48f},
  {-166.7765f, 3.09606f, 1.713f, 53.8f, 5.324f, 0.53f},
  {-7.5911f, 1.32682f, 1.805f, 25.4f, 5.72f, 0.62f},
  {-16.7662f, 3.98068f, 1.0f, 0.0f, 6.138f, 0.46f},
  {-7.70286f, 1.21638f, 1.617f, 36.6f, 6.71f, 0.58f},
  {-11.97328f, 0.0f, 1.0f, 0.0f, 8.998f, 0.66f},
});

constexpr static auto TELEPHOTO_SURFACES = std::to_array<LensSurface>({
  {54.6275f, 12.52f, 1.529f, 51.6f, 23.75f, 0.5f},
  {-86.365f, 3.755f, 1.599f, 39.0f, 22.25f, 0.44f},
  {271.7625f, 2.8175f, 1.0f, 0.0f, 20.75f, 0.6f},
  {0.0f, 67.4125f, 1.0f, 0.0f, 20.25f, 0.0f},
  {-32.13f, 3.755f, 1.613f, 44.0f, 15.75f, 0.68f},
  {49.5325f, 12.52f, 1.603f, 60.6f, 16.75f, 0.48f},
  {-50.945f, 0.0f, 1.0f, 0.0f, 18.5f, 0.53f},
});

// micrometers, a red, a green and a blue
constexpr static auto WAVELENGTHS = std::array{0.65f, 0.55f, 0.45f};
constexpr static auto GREEN = 1;

// half the height of the sensor the ghosts are framed on. the telephoto's would leave a full frame in one blur
static auto sensor_half_height(LensPreset preset) -> f32 { return preset == LensPreset::Telephoto250 ? 100.0f : 12.0f; }

// of the medium in front of a surface, through Cauchy's equation
static auto index_before(std::span<const LensSurface> surfaces, usize surface, f32 wavelength) -> f64 {
  if (surface == 0 || surfaces[surface - 1].abbe_number <= 0.0f) {
    return 1.0;
  }

  const auto inverse_square = [](f64 micrometers) {
    return 1.0 / (micrometers * micrometers);
  };
  const auto& glass = surfaces[surface - 1];
  const auto index = static_cast<f64>(glass.refractive_index);
  const auto slope = (index - 1.0) / static_cast<f64>(glass.abbe_number) /
                     (inverse_square(0.4861) - inverse_square(0.6563));
  return index + slope * (inverse_square(static_cast<f64>(wavelength)) - inverse_square(0.5876));
}

struct TracedRay {
  f64 height = 0.0;
  f64 slope = 0.0;
  f64 position = 0.0;
  std::array<f64, GPU::MAX_LENS_GHOST_CLIPS - 1> stop_heights = {};
  u32 stop_count = 0;
};

// paraxial, after Lee and Eisemann 2013, "Practical Real-Time Lens-Flare Rendering"
static auto trace(
  std::span<const LensSurface> surfaces, f32 wavelength, option<LensGhostPath> path, f64 height, f64 slope
) -> TracedRay {
  auto positions = std::array<f64, MAX_LENS_SURFACES>{};
  for (usize surface = 1; surface < surfaces.size(); surface++) {
    positions[surface] = positions[surface - 1] + static_cast<f64>(surfaces[surface - 1].distance_to_next);
  }

  auto ray = TracedRay{.height = height, .slope = slope};
  const auto travel_to = [&](usize surface) {
    ray.height += ray.slope * (positions[surface] - ray.position);
    ray.position = positions[surface];
    if (surfaces[surface].is_stop() && ray.stop_count < ray.stop_heights.size()) {
      ray.stop_heights[ray.stop_count++] = ray.height;
    }
  };
  const auto refract = [&](usize surface, bool is_forward) {
    travel_to(surface);
    if (surfaces[surface].is_stop()) {
      return;
    }

    const auto front = index_before(surfaces, surface, wavelength);
    const auto back = index_before(surfaces, surface + 1, wavelength);
    const auto from = is_forward ? front : back;
    const auto to = is_forward ? back : front;
    ray.slope = (from * ray.slope - ray.height * (to - from) / static_cast<f64>(surfaces[surface].radius)) / to;
  };
  const auto reflect = [&](usize surface) {
    travel_to(surface);
    ray.slope = -ray.slope - 2.0 * ray.height / static_cast<f64>(surfaces[surface].radius);
  };

  const auto turn = path ? usize(path->second_surface) : surfaces.size();
  for (usize surface = 0; surface < turn; surface++) {
    refract(surface, true);
  }

  if (path) {
    const auto first = usize(path->first_surface);
    reflect(turn);
    for (auto surface = turn - 1; surface > first; surface--) {
      refract(surface, false);
    }

    reflect(first);
    for (auto surface = first + 1; surface < surfaces.size(); surface++) {
      refract(surface, true);
    }
  }

  return ray;
}

// reflectance of a quarter wave coating at normal incidence
static auto reflectance(std::span<const LensSurface> surfaces, usize surface, f32 coating_wavelength, f32 wavelength)
  -> f32 {
  const auto before = static_cast<f32>(index_before(surfaces, surface, wavelength));
  const auto after = static_cast<f32>(index_before(surfaces, surface + 1, wavelength));
  // nothing practical coats glass with a lower index than magnesium fluoride
  const auto coating = std::max(std::sqrt(before * after), 1.38f);
  const auto thickness = surfaces[surface].coating_wavelength * coating_wavelength / WAVELENGTHS[GREEN] /
                         (4.0f * coating);
  const auto outer = (before - coating) / (before + coating);
  const auto inner = (coating - after) / (coating + after);
  const auto interference = 2.0f * outer * inner * std::cos(4.0f * glm::pi<f32>() * coating * thickness / wavelength);
  return (outer * outer + inner * inner + interference) / (1.0f + outer * outer * inner * inner + interference);
}

static auto is_glass_to_air(std::span<const LensSurface> surfaces, usize surface) -> bool {
  const auto is_air_before = surface == 0 || surfaces[surface - 1].abbe_number <= 0.0f;
  const auto is_air_after = surfaces[surface].abbe_number <= 0.0f;
  return !surfaces[surface].is_stop() && is_air_before != is_air_after;
}

// what a real lens disperses is barely a pixel
static auto exaggerate_dispersion(GPU::LensGhostClip& clip) -> void {
  constexpr auto DISPERSION = 4.0f;
  constexpr auto MAX_RADIUS_SPREAD = 0.15f;
  constexpr auto MAX_OFFSET_SPREAD = 0.25f;

  const auto radius = clip.radius[GREEN];
  const auto offset = clip.offset[GREEN];
  const auto max_offset = MAX_OFFSET_SPREAD * std::abs(radius);
  clip.radius = radius *
                (1.0f + glm::clamp((clip.radius / radius - 1.0f) * DISPERSION, -MAX_RADIUS_SPREAD, MAX_RADIUS_SPREAD));
  clip.offset = offset + glm::clamp((clip.offset - offset) * DISPERSION, -max_offset, max_offset);
}

auto lens_surfaces(LensPreset preset) -> std::span<const LensSurface> {
  switch (preset) {
    case LensPreset::Zoom28       : return ZOOM_SURFACES;
    case LensPreset::DoubleGauss50: return DOUBLE_GAUSS_SURFACES;
    case LensPreset::Wide22       : return WIDE_SURFACES;
    case LensPreset::Telephoto250 : return TELEPHOTO_SURFACES;
  }

  return ZOOM_SURFACES;
}

auto lens_ghost_paths(LensPreset preset) -> std::vector<LensGhostPath> {
  const auto surfaces = lens_surfaces(preset);
  auto paths = std::vector<LensGhostPath>{};
  for (usize first = 0; first < surfaces.size(); first++) {
    for (auto second = first + 1; second < surfaces.size(); second++) {
      if (is_glass_to_air(surfaces, first) && is_glass_to_air(surfaces, second)) {
        paths.push_back({static_cast<u8>(first), static_cast<u8>(second)});
      }
    }
  }

  return paths;
}

auto trace_lens(LensPreset preset, f32 wavelength, option<LensGhostPath> path, f64 height, f64 slope) -> LensTrace {
  const auto surfaces = lens_surfaces(preset);
  // the sensor sits where rays from far away meet, for green
  const auto parallel = trace(surfaces, WAVELENGTHS[GREEN], nullopt, 1.0, 0.0);
  const auto sensor = -parallel.height / parallel.slope;
  const auto ray = trace(surfaces, wavelength, path, height, slope);
  return {
    .sensor_distance = sensor,
    .sensor_height = ray.height + ray.slope * sensor,
    .stop_heights = ray.stop_heights,
    .stop_count = ray.stop_count,
  };
}

auto lens_system(LensPreset preset, f32 f_number) -> LensSystem {
  const auto surfaces = lens_surfaces(preset);
  const auto stop = std::ranges::find_if(surfaces, &LensSurface::is_stop);
  const auto focal_length = trace_lens(preset, WAVELENGTHS[GREEN], nullopt, 0.0, 1.0).sensor_height;
  const auto entrance_to_stop = trace_lens(preset, WAVELENGTHS[GREEN], nullopt, 1.0, 0.0).stop_heights[0];
  const auto stop_radius = std::min(
    std::abs(focal_length / (2.0 * static_cast<f64>(std::max(f_number, 0.5f))) * entrance_to_stop),
    static_cast<f64>(stop->half_aperture)
  );
  return {
    .focal_length = static_cast<f32>(focal_length),
    .stop_radius = static_cast<f32>(stop_radius),
    .entrance_radius = static_cast<f32>(std::abs(stop_radius / entrance_to_stop)),
  };
}

auto make_lens_ghost(LensPreset preset, f32 f_number, f32 coating_wavelength, LensGhostPath path) -> GPU::LensGhost {
  // half a screen height at 1
  constexpr auto MIN_RADIUS = 0.012f;
  // real coatings leave a range of brightness no display has
  constexpr auto COMPRESSION = 0.6f;

  const auto surfaces = lens_surfaces(preset);
  const auto system = lens_system(preset, f_number);
  const auto half_height = sensor_half_height(preset);
  const auto min_magnification = MIN_RADIUS * half_height / system.entrance_radius;

  auto ghost = GPU::LensGhost{};
  auto magnification = 0.0f;
  for (i32 channel = 0; channel < 3; channel++) {
    const auto wavelength = WAVELENGTHS[static_cast<usize>(channel)];
    const auto by_height = trace_lens(preset, wavelength, path, 1.0, 0.0);
    const auto by_slope = trace_lens(preset, wavelength, path, 0.0, 1.0);

    auto height_to_sensor = static_cast<f32>(by_height.sensor_height);
    if (std::abs(height_to_sensor) < min_magnification) {
      height_to_sensor = std::copysign(min_magnification, height_to_sensor);
    }

    // a light's own image lands at its slope times the focal length, so measuring from that makes a ghost's place
    // independent of the field of view the scene is rendered with
    const auto slope = 1.0f / system.focal_length;
    const auto slope_to_sensor = static_cast<f32>(by_slope.sensor_height) * slope;
    ghost.clips[0].offset[channel] = slope_to_sensor;
    ghost.clips[0].radius[channel] = height_to_sensor * surfaces[0].half_aperture / half_height;
    for (u32 stop = 0; stop < by_height.stop_count; stop++) {
      const auto height_to_stop = static_cast<f32>(by_height.stop_heights[stop]);
      const auto stop_to_sensor = height_to_sensor / height_to_stop;
      auto& clip = ghost.clips[stop + 1];
      clip.offset[channel] = slope_to_sensor - static_cast<f32>(by_slope.stop_heights[stop]) * slope * stop_to_sensor;
      clip.radius[channel] = stop_to_sensor * system.stop_radius / half_height;
    }

    ghost.clip_count = by_height.stop_count + 1;
    ghost.color[channel] = reflectance(surfaces, path.first_surface, coating_wavelength, wavelength) *
                           reflectance(surfaces, path.second_surface, coating_wavelength, wavelength);
    if (channel == GREEN) {
      magnification = height_to_sensor;
    }
  }

  for (u32 clip = 0; clip < ghost.clip_count; clip++) {
    exaggerate_dispersion(ghost.clips[clip]);
  }

  // how bright the ghost is next to the frame's exposure, which closing the aperture evens out
  const auto mean = (ghost.color.r + ghost.color.g + ghost.color.b) / 3.0f;
  const auto peak = std::max({ghost.color.r, ghost.color.g, ghost.color.b, 1e-9f});
  const auto light_gathered = glm::pi<f32>() * system.entrance_radius * system.entrance_radius /
                              (system.focal_length * system.focal_length);
  const auto radiance = mean / (light_gathered * magnification * magnification);
  ghost.color *= std::pow(std::min(radiance, 1.0f), COMPRESSION) / peak;
  return ghost;
}

auto make_lens_ghosts(LensPreset preset, f32 f_number, f32 coating_wavelength) -> std::vector<GPU::LensGhost> {
  ZoneScoped;

  // a big dim one is only haze, a tiny one only a dot
  const auto presence = [](const GPU::LensGhost& ghost) {
    auto radius = 0.6f;
    for (u32 clip = 0; clip < ghost.clip_count; clip++) {
      radius = std::min(radius, std::abs(ghost.clips[clip].radius[GREEN]));
    }

    return std::max({ghost.color.r, ghost.color.g, ghost.color.b}) * std::sqrt(radius);
  };

  auto ghosts = std::vector<GPU::LensGhost>{};
  for (const auto path : lens_ghost_paths(preset)) {
    ghosts.push_back(make_lens_ghost(preset, f_number, coating_wavelength, path));
  }

  std::ranges::stable_sort(ghosts, std::greater{}, presence);
  ghosts.resize(std::min<usize>(ghosts.size(), GPU::MAX_LENS_GHOSTS));
  return ghosts;
}

static auto flare_illuminance(const LensFlareEmitter& emitter, const glm::vec3& camera_position) -> glm::vec3 {
  if (emitter.is_sun) {
    return emitter.color;
  }

  const auto to_light = emitter.position - camera_position;
  const auto distance = glm::length(to_light);
  if (distance < 1e-3f || (emitter.range > 0.0f && distance >= emitter.range)) {
    return {};
  }

  const auto window = emitter.range > 0.0f ? std::max(1.0f - std::pow(distance / emitter.range, 4.0f), 0.0f) : 1.0f;
  auto illuminance = emitter.color * (window * window / (distance * distance + 0.1f));
  if (emitter.is_spot) {
    illuminance *= glm::smoothstep(
      std::cos(emitter.outer_cone_angle),
      std::cos(emitter.inner_cone_angle),
      glm::dot(-to_light / distance, emitter.direction)
    );
  }

  return illuminance;
}

static auto make_flare_light(const LensFlareEmitter& emitter, const GPU::Camera& camera) -> GPU::LensFlareLight {
  const auto camera_position = glm::vec3(camera.position);
  auto world = glm::vec4(emitter.position, 0.0f);
  if (!emitter.is_sun) {
    // closer to the camera than the light is, so the lamp it sits in doesn't hide it
    constexpr auto LAMP_RADIUS = 0.3f;

    const auto to_light = emitter.position - camera_position;
    const auto distance = std::max(glm::length(to_light), 1e-3f);
    world = glm::vec4(camera_position + to_light / distance * std::max(distance - LAMP_RADIUS, distance * 0.5f), 1.0f);
  }

  const auto clip = camera.projection_view * world;
  if (clip.w <= (emitter.is_sun ? 1e-4f : camera.near_clip)) {
    return {};
  }

  const auto position = glm::vec2(clip) / clip.w;
  const auto from_center = std::max(std::abs(position.x), std::abs(position.y));
  const auto fade = 1.0f - glm::smoothstep(1.0f, GPU::LENS_FLARE_REACH, from_center);
  return {
    .position = position,
    // nothing is behind the sun but the cleared depth
    .depth = emitter.is_sun ? 0.0f : clip.z / clip.w,
    .sun_radius = emitter.is_sun ? GPU::SUN_ANGULAR_RADIUS * std::abs(camera.projection[1][1]) : 0.0f,
    .illuminance = flare_illuminance(emitter, camera_position) * fade,
    .sun_contrast = emitter.sun_contrast,
  };
}

auto select_lens_flare_lights(std::span<const LensFlareEmitter> emitters, const GPU::Camera& camera, u32 max_lamps)
  -> LensFlareLights {
  ZoneScoped;
  struct Candidate {
    f32 brightness = 0.0f;
    GPU::LensFlareLight light = {};
  };

  auto lights = LensFlareLights{};
  auto lamps = ankerl::svector<Candidate, 8>{};
  for (const auto& emitter : emitters) {
    const auto light = make_flare_light(emitter, camera);
    const auto brightness = std::max({light.illuminance.r, light.illuminance.g, light.illuminance.b});
    if (brightness <= 0.0f) {
      continue;
    }

    if (!emitter.is_sun) {
      lamps.push_back({.brightness = brightness, .light = light});
    } else if (lights.empty()) {
      lights.push_back(light);
    }
  }

  std::ranges::stable_sort(lamps, std::greater{}, &Candidate::brightness);
  const auto room = std::min<usize>(max_lamps, GPU::MAX_LENS_FLARE_LIGHTS - lights.size());
  for (const auto& lamp : std::span(lamps.data(), std::min(lamps.size(), room))) {
    lights.push_back(lamp.light);
  }

  return lights;
}

static auto radial_scale(const GPU::LensDistortion& distortion, glm::vec2 from_center, f32 aspect) -> glm::vec2 {
  const auto position = from_center * glm::vec2(aspect, 1.0f);
  const auto r2 = glm::dot(position, position) * 4.0f / (aspect * aspect + 1.0f);
  return 1.0f + r2 * (distortion.radial + distortion.radial_edge * r2);
}

auto make_lens_distortion(const LensDistortionComponent& component, f32 aspect) -> GPU::LensDistortion {
  constexpr auto MIN_SLOPE = 0.1f;
  constexpr auto BORDER_STEPS = 16;

  const auto center = glm::clamp(component.center, glm::vec2(0.0f), glm::vec2(1.0f));
  const auto axis = glm::clamp(component.axis, glm::vec2(0.0f), glm::vec2(1.0f));
  auto distortion = GPU::LensDistortion{
    .center = center,
    .radial = component.amount * axis,
    .radial_edge = component.edge_amount * axis,
  };

  // past the point where the curve turns around the frame would fold over itself
  const auto farthest = glm::max(center, 1.0f - center) * glm::vec2(aspect, 1.0f) * 2.0f;
  const auto farthest_r2 = glm::dot(farthest, farthest) / (aspect * aspect + 1.0f);
  auto slope = 1.0f;
  for (auto step = 1; step <= BORDER_STEPS; step++) {
    const auto r2 = farthest_r2 * static_cast<f32>(step) / BORDER_STEPS;
    const auto at = 1.0f + r2 * (3.0f * distortion.radial + 5.0f * distortion.radial_edge * r2);
    slope = std::min({slope, at.x, at.y});
  }

  if (slope < MIN_SLOPE) {
    const auto allowed = (1.0f - MIN_SLOPE) / (1.0f - slope);
    distortion.radial *= allowed;
    distortion.radial_edge *= allowed;
  }

  auto fit = std::numeric_limits<f32>::max();
  for (auto step = 0; step <= BORDER_STEPS; step++) {
    const auto along = static_cast<f32>(step) / BORDER_STEPS;
    for (const auto border :
         {glm::vec2(along, 0.0f), glm::vec2(along, 1.0f), glm::vec2(0.0f, along), glm::vec2(1.0f, along)}) {
      const auto from_center = border - center;
      const auto reach = from_center * radial_scale(distortion, from_center, aspect);
      for (i32 side = 0; side < 2; side++) {
        const auto room = reach[side] > 0.0f ? 1.0f - center[side] : center[side];
        if (std::abs(reach[side]) > 1e-5f) {
          fit = std::min(fit, room / std::abs(reach[side]));
        }
      }
    }
  }

  distortion.scale = glm::mix(1.0f, fit, std::clamp(component.crop, 0.0f, 1.0f));
  return distortion;
}

auto distort_lens_uv(const GPU::LensDistortion& distortion, glm::vec2 uv, f32 aspect) -> glm::vec2 {
  const auto from_center = uv - distortion.center;
  return distortion.center + from_center * radial_scale(distortion, from_center, aspect) * distortion.scale;
}
} // namespace ox
