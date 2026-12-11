#pragma once

#include <ankerl/svector.h>
#include <array>
#include <span>
#include <vector>

#include "Core/Option.hpp"
#include "Render/GPU/Shared.hpp"

namespace ox {
struct LensDistortionComponent;
enum class LensPreset : u32;

// lengths are in millimeters and wavelengths in micrometers
struct LensSurface {
  f32 radius = 0.0f;
  f32 distance_to_next = 0.0f;
  // of the medium behind the surface, at the helium d line
  f32 refractive_index = 1.0f;
  f32 abbe_number = 0.0f;
  f32 half_aperture = 0.0f;
  // the color its antireflective coating reflects least
  f32 coating_wavelength = 0.55f;

  auto is_stop() const -> bool { return radius == 0.0f; }
};

struct LensGhostPath {
  u8 first_surface = 0;
  u8 second_surface = 0;
};

struct LensTrace {
  f64 sensor_distance = 0.0;
  f64 sensor_height = 0.0;
  std::array<f64, GPU::MAX_LENS_GHOST_CLIPS - 1> stop_heights = {};
  u32 stop_count = 0;
};

struct LensSystem {
  f32 focal_length = 0.0f;
  f32 stop_radius = 0.0f;
  f32 entrance_radius = 0.0f;
};

auto lens_surfaces(LensPreset preset) -> std::span<const LensSurface>;
auto lens_system(LensPreset preset, f32 f_number) -> LensSystem;
auto lens_ghost_paths(LensPreset preset) -> std::vector<LensGhostPath>;
// a ray from in front of the lens to the sensor, straight through without a path
auto trace_lens(LensPreset preset, f32 wavelength, option<LensGhostPath> path, f64 height, f64 slope) -> LensTrace;
auto make_lens_ghost(LensPreset preset, f32 f_number, f32 coating_wavelength, LensGhostPath path) -> GPU::LensGhost;
// the ones that show the most, brightest first
auto make_lens_ghosts(LensPreset preset, f32 f_number, f32 coating_wavelength) -> std::vector<GPU::LensGhost>;

struct LensFlareEmitter {
  // direction towards it for the sun
  glm::vec3 position = {};
  // times its intensity
  glm::vec3 color = {};
  glm::vec3 direction = {};
  f32 sun_contrast = 0.0f;
  f32 range = 0.0f;
  f32 inner_cone_angle = 0.0f;
  f32 outer_cone_angle = 0.0f;
  bool is_sun = false;
  bool is_spot = false;
};

using LensFlareLights = ankerl::svector<GPU::LensFlareLight, GPU::MAX_LENS_FLARE_LIGHTS>;

// the sun, then the lamps that look brightest from the camera
auto select_lens_flare_lights(std::span<const LensFlareEmitter> emitters, const GPU::Camera& camera, u32 max_lamps)
  -> LensFlareLights;

auto make_lens_distortion(const LensDistortionComponent& component, f32 aspect) -> GPU::LensDistortion;
// where the rendered frame is sampled for a point on the screen, the same as `lens_distort` in lens.slang
auto distort_lens_uv(const GPU::LensDistortion& distortion, glm::vec2 uv, f32 aspect) -> glm::vec2;
} // namespace ox
