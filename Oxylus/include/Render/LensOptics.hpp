#pragma once

#include <span>
#include <vector>

#include "Core/Types.hpp"
#include "Render/GPU/Shared.hpp"

namespace ox {
enum class LensPreset : u32 {
  DoubleGauss50 = 0,
  Wide22,
  Telephoto250,
};

struct LensSurface {
  f32 radius_mm = 0.0f;
  f32 thickness_mm = 0.0f;
  f32 ior_d = 1.0f;
  f32 abbe_d = 0.0f;
  f32 semi_aperture_mm = 0.0f;
  bool is_stop = false;
};

struct LensSystem {
  f32 focal_length_mm = 0.0f;
  f32 sensor_distance_mm = 0.0f;
  f32 front_radius_mm = 0.0f;
  f32 stop_max_radius_mm = 0.0f;
  f32 entrance_to_stop = 0.0f;
};

auto lens_surfaces(LensPreset preset) -> std::span<const LensSurface>;
auto lens_ior(f32 ior_d, f32 abbe_d, f32 wavelength_nm) -> f32;
auto coated_reflectance(f32 n0, f32 n2, f32 coating_ior, f32 design_wavelength_nm, f32 wavelength_nm) -> f32;
auto lens_system(LensPreset preset, f32 wavelength_nm = 550.0f) -> LensSystem;
auto lens_stop_radius(const LensSystem& system, f32 f_number) -> f32;

// ghosts are ordered by front surface i then back surface j, over the glass-air surfaces
auto build_lens_ghosts(LensPreset preset, f32 coating_design_nm) -> std::vector<GPU::LensFlareGhost>;

// aperture spectrum normalized to a sum of 1, before the airy core fade
auto build_starburst_psf_raw(u32 blade_count, f32 roundness, u32 size) -> std::vector<f32>;
auto build_starburst_psf(u32 blade_count, f32 roundness, u32 size) -> std::vector<f32>;
} // namespace ox
