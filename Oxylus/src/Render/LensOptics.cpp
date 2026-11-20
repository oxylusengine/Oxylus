#include "Render/LensOptics.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <complex>
#include <numbers>

#include "Memory/Stack.hpp"
#include "Utils/Log.hpp"

namespace ox {
constexpr usize MAX_LENS_SURFACES = 16;
constexpr usize WAVELENGTH_COUNT = 3;
constexpr std::array<f32, WAVELENGTH_COUNT> LENS_WAVELENGTHS_NM = {650.0f, 550.0f, 450.0f};

// abbe numbers are estimates, the source tables only give n_d
static constexpr std::array DOUBLE_GAUSS_SURFACES = {
  LensSurface{29.475f, 3.76f, 1.67f, 47.0f, 12.6f, false},
  LensSurface{84.83f, 0.12f, 1.0f, 0.0f, 12.6f, false},
  LensSurface{19.275f, 4.025f, 1.67f, 47.0f, 11.5f, false},
  LensSurface{40.77f, 3.275f, 1.699f, 30.0f, 11.5f, false},
  LensSurface{12.75f, 5.705f, 1.0f, 0.0f, 9.0f, false},
  LensSurface{0.0f, 4.5f, 1.0f, 0.0f, 8.55f, true},
  LensSurface{-14.495f, 1.18f, 1.603f, 38.0f, 8.5f, false},
  LensSurface{40.77f, 6.065f, 1.658f, 51.0f, 10.0f, false},
  LensSurface{-20.385f, 0.19f, 1.0f, 0.0f, 10.0f, false},
  LensSurface{437.065f, 3.22f, 1.717f, 48.0f, 10.0f, false},
  LensSurface{-39.73f, 0.0f, 1.0f, 0.0f, 10.0f, false},
};

static constexpr std::array WIDE_SURFACES = {
  LensSurface{35.98738f, 1.21638f, 1.54f, 59.0f, 11.858f, false},
  LensSurface{11.69718f, 9.9957f, 1.0f, 0.0f, 8.998f, false},
  LensSurface{13.08714f, 5.12622f, 1.772f, 49.6f, 6.182f, false},
  LensSurface{-22.63294f, 1.76924f, 1.617f, 36.6f, 4.906f, false},
  LensSurface{71.05802f, 0.8184f, 1.0f, 0.0f, 4.576f, false},
  LensSurface{0.0f, 2.27766f, 1.0f, 0.0f, 4.378f, true},
  LensSurface{-9.58584f, 2.43254f, 1.617f, 36.6f, 4.092f, false},
  LensSurface{-11.28864f, 0.11506f, 1.0f, 0.0f, 4.576f, false},
  LensSurface{-166.7765f, 3.09606f, 1.713f, 53.8f, 5.324f, false},
  LensSurface{-7.5911f, 1.32682f, 1.805f, 25.4f, 5.72f, false},
  LensSurface{-16.7662f, 3.98068f, 1.0f, 0.0f, 6.138f, false},
  LensSurface{-7.70286f, 1.21638f, 1.617f, 36.6f, 6.71f, false},
  LensSurface{-11.97328f, 0.0f, 1.0f, 0.0f, 8.998f, false},
};

static constexpr std::array TELEPHOTO_SURFACES = {
  LensSurface{54.6275f, 12.52f, 1.529f, 51.6f, 23.75f, false},
  LensSurface{-86.365f, 3.755f, 1.599f, 39.0f, 22.25f, false},
  LensSurface{271.7625f, 2.8175f, 1.0f, 0.0f, 20.75f, false},
  LensSurface{0.0f, 67.4125f, 1.0f, 0.0f, 20.25f, true},
  LensSurface{-32.13f, 3.755f, 1.613f, 44.0f, 15.75f, false},
  LensSurface{49.5325f, 12.52f, 1.603f, 60.6f, 16.75f, false},
  LensSurface{-50.945f, 0.0f, 1.0f, 0.0f, 18.5f, false},
};

struct LensTable {
  usize count = 0;
  std::array<f64, MAX_LENS_SURFACES> z = {};
  std::array<f64, MAX_LENS_SURFACES> curvature = {};
  std::array<f64, MAX_LENS_SURFACES> n_back = {};
  std::array<bool, MAX_LENS_SURFACES> is_stop = {};
  f64 last_z = 0.0;
};

struct TraceResult {
  f64 y = 0.0;
  f64 m = 0.0;
  std::array<f64, 3> crossing_y = {};
  u32 crossing_count = 0;
};

static auto make_lens_table(std::span<const LensSurface> surfaces, f32 wavelength_nm) -> LensTable {
  auto table = LensTable{};
  table.count = surfaces.size();
  auto z = 0.0;
  for (usize k = 0; k < surfaces.size(); k++) {
    const auto& surface = surfaces[k];
    table.z[k] = z;
    table.curvature[k] = surface.radius_mm == 0.0f ? 0.0 : 1.0 / static_cast<f64>(surface.radius_mm);
    table.n_back[k] = surface.is_stop ? 1.0 : static_cast<f64>(lens_ior(surface.ior_d, surface.abbe_d, wavelength_nm));
    table.is_stop[k] = surface.is_stop;
    z += static_cast<f64>(surface.thickness_mm);
  }
  table.last_z = table.z[surfaces.size() - 1];

  return table;
}

static auto n_front(const LensTable& table, usize k) -> f64 { return k == 0 ? 1.0 : table.n_back[k - 1]; }

// path is front to back, reflect at j, back to i, reflect at i, then forward to the sensor, i = j = -1 is the primary
static auto trace_path(const LensTable& table, i32 i, i32 j, f64 sensor_z, f64 y0, f64 m0, bool is_to_sensor)
  -> TraceResult {
  auto result = TraceResult{.y = y0, .m = m0};
  auto z = 0.0;

  auto transfer = [&](usize k) {
    result.y += result.m * (table.z[k] - z);
    z = table.z[k];
    if (table.is_stop[k] && result.crossing_count < 3)
      result.crossing_y[result.crossing_count++] = result.y;
  };

  auto refract = [&](usize k, f64 dir) {
    transfer(k);
    const auto n_a = dir > 0.0 ? n_front(table, k) : table.n_back[k];
    const auto n_b = dir > 0.0 ? table.n_back[k] : n_front(table, k);
    result.m = (n_a * result.m - result.y * (n_b - n_a) * table.curvature[k]) / n_b;
  };

  auto reflect = [&](usize k) {
    transfer(k);
    result.m = -result.m - 2.0 * result.y * table.curvature[k];
  };

  const auto forward_end = j < 0 ? table.count : static_cast<usize>(j);
  for (usize k = 0; k < forward_end; k++)
    refract(k, 1.0);

  if (j >= 0) {
    reflect(static_cast<usize>(j));
    for (i32 k = j - 1; k > i; k--)
      refract(static_cast<usize>(k), -1.0);

    reflect(static_cast<usize>(i));
    for (usize k = static_cast<usize>(i) + 1; k < table.count; k++)
      refract(k, 1.0);
  }

  if (is_to_sensor)
    result.y += result.m * (sensor_z - z);

  return result;
}

static auto trace_maps(const LensTable& table, i32 i, i32 j, f64 sensor_z) -> std::array<TraceResult, 2> {
  return {trace_path(table, i, j, sensor_z, 1.0, 0.0, true), trace_path(table, i, j, sensor_z, 0.0, 1.0, true)};
}

static auto solve_sensor_z(const LensTable& table) -> f64 {
  const auto height = trace_path(table, -1, -1, 0.0, 1.0, 0.0, false);
  return table.last_z - height.y / height.m;
}

static auto is_glass_air(std::span<const LensSurface> surfaces, usize k) -> bool {
  if (surfaces[k].is_stop)
    return false;

  const auto front_ior = k == 0 ? 1.0f : surfaces[k - 1].ior_d;
  const auto is_front_air = front_ior == 1.0f;
  const auto is_back_air = surfaces[k].ior_d == 1.0f;
  return is_front_air != is_back_air;
}

auto lens_surfaces(LensPreset preset) -> std::span<const LensSurface> {
  switch (preset) {
    case LensPreset::DoubleGauss50: return DOUBLE_GAUSS_SURFACES;
    case LensPreset::Wide22       : return WIDE_SURFACES;
    case LensPreset::Telephoto250 : return TELEPHOTO_SURFACES;
  }

  return DOUBLE_GAUSS_SURFACES;
}

auto lens_ior(f32 ior_d, f32 abbe_d, f32 wavelength_nm) -> f32 {
  if (ior_d == 1.0f || abbe_d <= 0.0f)
    return ior_d;

  const auto inv_sq = [](f64 nm) {
    return 1.0 / (nm * nm);
  };
  const auto b = (static_cast<f64>(ior_d) - 1.0) / static_cast<f64>(abbe_d) / (inv_sq(486.1) - inv_sq(656.3));
  const auto a = static_cast<f64>(ior_d) - b * inv_sq(587.6);
  return static_cast<f32>(a + b * inv_sq(static_cast<f64>(wavelength_nm)));
}

auto coated_reflectance(f32 n0, f32 n2, f32 coating_ior, f32 design_wavelength_nm, f32 wavelength_nm) -> f32 {
  const auto c = static_cast<f64>(coating_ior);
  const auto r01 = (static_cast<f64>(n0) - c) / (static_cast<f64>(n0) + c);
  const auto r12 = (c - static_cast<f64>(n2)) / (c + static_cast<f64>(n2));
  const auto thickness = static_cast<f64>(design_wavelength_nm) / (4.0 * c);
  const auto delta = 4.0 * std::numbers::pi * c * thickness / static_cast<f64>(wavelength_nm);
  const auto phase = std::polar(1.0, delta);
  const auto r = (r01 + r12 * phase) / (1.0 + r01 * r12 * phase);
  return static_cast<f32>(std::norm(r));
}

auto lens_system(LensPreset preset, f32 wavelength_nm) -> LensSystem {
  const auto surfaces = lens_surfaces(preset);
  const auto table = make_lens_table(surfaces, wavelength_nm);
  const auto sensor_z = solve_sensor_z(table);
  const auto maps = trace_maps(table, -1, -1, sensor_z);

  auto stop_index = usize{0};
  for (usize k = 0; k < surfaces.size(); k++) {
    if (surfaces[k].is_stop)
      stop_index = k;
  }

  const auto stop_height = trace_path(table, -1, -1, sensor_z, 1.0, 0.0, false);
  auto entrance_to_stop = 0.0;
  if (stop_height.crossing_count > 0)
    entrance_to_stop = stop_height.crossing_y[0];

  return LensSystem{
    .focal_length_mm = static_cast<f32>(maps[1].y),
    .sensor_distance_mm = static_cast<f32>(sensor_z - table.last_z),
    .front_radius_mm = surfaces.front().semi_aperture_mm,
    .stop_max_radius_mm = surfaces[stop_index].semi_aperture_mm,
    .entrance_to_stop = static_cast<f32>(entrance_to_stop),
  };
}

auto lens_stop_radius(const LensSystem& system, f32 f_number) -> f32 {
  const auto radius = std::abs(system.focal_length_mm) / (2.0f * f_number) * std::abs(system.entrance_to_stop);
  return std::min(radius, system.stop_max_radius_mm);
}

auto build_lens_ghosts(LensPreset preset, f32 coating_design_nm) -> std::vector<GPU::LensFlareGhost> {
  const auto surfaces = lens_surfaces(preset);
  const auto system = lens_system(preset);

  std::array<LensTable, WAVELENGTH_COUNT> tables = {};
  for (usize w = 0; w < WAVELENGTH_COUNT; w++)
    tables[w] = make_lens_table(surfaces, LENS_WAVELENGTHS_NM[w]);

  const auto sensor_z = tables[1].last_z + static_cast<f64>(system.sensor_distance_mm);

  std::array<i32, MAX_LENS_SURFACES> glass_air = {};
  usize glass_air_count = 0;
  for (usize k = 0; k < surfaces.size(); k++) {
    if (is_glass_air(surfaces, k))
      glass_air[glass_air_count++] = static_cast<i32>(k);
  }

  auto ghosts = std::vector<GPU::LensFlareGhost>();
  ghosts.reserve(glass_air_count * (glass_air_count - 1) / 2);

  for (usize a = 0; a < glass_air_count; a++) {
    for (usize b = a + 1; b < glass_air_count; b++) {
      const auto i = glass_air[a];
      const auto j = glass_air[b];

      auto ghost = GPU::LensFlareGhost{};
      for (usize w = 0; w < WAVELENGTH_COUNT; w++) {
        const auto& table = tables[w];
        const auto maps = trace_maps(table, i, j, sensor_z);
        ghost.sensor_a[static_cast<i32>(w)] = static_cast<f32>(maps[0].y);
        ghost.sensor_b[static_cast<i32>(w)] = static_cast<f32>(maps[1].y);
        ghost.crossing_count = maps[0].crossing_count;
        for (u32 c = 0; c < maps[0].crossing_count; c++) {
          ghost.crossing_a[c][static_cast<i32>(w)] = static_cast<f32>(maps[0].crossing_y[c]);
          ghost.crossing_b[c][static_cast<i32>(w)] = static_cast<f32>(maps[1].crossing_y[c]);
        }

        auto reflectance = 1.0f;
        for (const auto k : {static_cast<usize>(i), static_cast<usize>(j)}) {
          const auto n0 = static_cast<f32>(n_front(table, k));
          const auto n2 = static_cast<f32>(table.n_back[k]);
          const auto coating_ior = std::max(1.38f, std::sqrt(n0 * n2));
          reflectance *= coated_reflectance(n0, n2, coating_ior, coating_design_nm, LENS_WAVELENGTHS_NM[w]);
        }
        ghost.reflectance[static_cast<i32>(w)] = reflectance;
      }

      ghosts.push_back(ghost);
    }
  }

  return ghosts;
}

static auto fft_1d(f64* re, f64* im, usize n, std::span<const f64> cos_table, std::span<const f64> sin_table) -> void {
  for (usize i = 1, j = 0; i < n; i++) {
    auto bit = n >> 1;
    for (; j & bit; bit >>= 1)
      j ^= bit;

    j ^= bit;
    if (i < j) {
      std::swap(re[i], re[j]);
      std::swap(im[i], im[j]);
    }
  }

  for (usize len = 2; len <= n; len <<= 1) {
    const auto step = n / len;
    for (usize start = 0; start < n; start += len) {
      for (usize k = 0; k < len / 2; k++) {
        const auto wr = cos_table[k * step];
        const auto wi = sin_table[k * step];
        const auto a = start + k;
        const auto b = a + len / 2;
        const auto tr = re[b] * wr - im[b] * wi;
        const auto ti = re[b] * wi + im[b] * wr;
        re[b] = re[a] - tr;
        im[b] = im[a] - ti;
        re[a] += tr;
        im[a] += ti;
      }
    }
  }
}

auto build_starburst_psf_raw(u32 blade_count, f32 roundness, u32 size) -> std::vector<f32> {
  ZoneScoped;

  OX_ASSERT(std::has_single_bit(size) && size >= 4);

  memory::ScopedStack stack;
  const auto n = static_cast<usize>(size);
  const auto re = stack.alloc<f64>(n * n);
  const auto im = stack.alloc<f64>(n * n);
  std::ranges::fill(re, 0.0);
  std::ranges::fill(im, 0.0);

  const auto blades = static_cast<f64>(std::max(blade_count, 3u));
  const auto circumradius = static_cast<f64>(size) / 8.0;
  const auto apothem = circumradius * std::cos(std::numbers::pi / blades);
  const auto sector = 2.0 * std::numbers::pi / blades;
  const auto blend = static_cast<f64>(std::clamp(roundness, 0.0f, 1.0f));
  const auto center = static_cast<f64>(size) * 0.5;

  constexpr auto SUBSAMPLES = 4;
  const auto lo = static_cast<i32>(std::floor(center - circumradius)) - 2;
  const auto hi = static_cast<i32>(std::ceil(center + circumradius)) + 2;
  for (i32 y = lo; y <= hi; y++) {
    for (i32 x = lo; x <= hi; x++) {
      auto covered = 0;
      for (i32 sy = 0; sy < SUBSAMPLES; sy++) {
        for (i32 sx = 0; sx < SUBSAMPLES; sx++) {
          const auto px = static_cast<f64>(x) + (sx + 0.5) / SUBSAMPLES - center;
          const auto py = static_cast<f64>(y) + (sy + 0.5) / SUBSAMPLES - center;
          const auto radius = std::hypot(px, py);
          const auto theta = std::fmod(std::atan2(py, px) + 2.0 * std::numbers::pi, sector) - sector * 0.5;
          const auto poly_sdf = radius * std::cos(theta) - apothem;
          const auto circle_sdf = radius - circumradius;
          if (poly_sdf + (circle_sdf - poly_sdf) * blend <= 0.0)
            covered++;
        }
      }

      re[static_cast<usize>(y) * n + static_cast<usize>(x)] = static_cast<f64>(covered) / (SUBSAMPLES * SUBSAMPLES);
    }
  }

  const auto cos_table = stack.alloc<f64>(n / 2);
  const auto sin_table = stack.alloc<f64>(n / 2);
  for (usize k = 0; k < n / 2; k++) {
    const auto angle = -2.0 * std::numbers::pi * static_cast<f64>(k) / static_cast<f64>(n);
    cos_table[k] = std::cos(angle);
    sin_table[k] = std::sin(angle);
  }

  for (usize row = 0; row < n; row++)
    fft_1d(re.data() + row * n, im.data() + row * n, n, cos_table, sin_table);

  const auto column_re = stack.alloc<f64>(n);
  const auto column_im = stack.alloc<f64>(n);
  for (usize col = 0; col < n; col++) {
    for (usize row = 0; row < n; row++) {
      column_re[row] = re[row * n + col];
      column_im[row] = im[row * n + col];
    }

    fft_1d(column_re.data(), column_im.data(), n, cos_table, sin_table);
    for (usize row = 0; row < n; row++) {
      re[row * n + col] = column_re[row];
      im[row * n + col] = column_im[row];
    }
  }

  auto psf = std::vector<f32>(n * n);
  auto sum = 0.0;
  const auto half = n / 2;
  for (usize y = 0; y < n; y++) {
    for (usize x = 0; x < n; x++) {
      const auto src = ((y + half) % n) * n + (x + half) % n;
      const auto power = re[src] * re[src] + im[src] * im[src];
      psf[y * n + x] = static_cast<f32>(power);
      sum += power;
    }
  }

  const auto inv_sum = static_cast<f32>(1.0 / sum);
  for (auto& value : psf)
    value *= inv_sum;

  return psf;
}

auto build_starburst_psf(u32 blade_count, f32 roundness, u32 size) -> std::vector<f32> {
  auto psf = build_starburst_psf_raw(blade_count, roundness, size);

  const auto diameter_px = static_cast<f32>(size) * 0.25f;
  const auto airy_radius = 1.22f * static_cast<f32>(size) / diameter_px;
  const auto center = static_cast<f32>(size) * 0.5f;
  const auto smoothstep = [](f32 edge0, f32 edge1, f32 x) {
    const auto t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
  };
  // the grid edge is scaled per wavelength in the shader, a hard cut there showed as rainbow chevrons
  for (u32 y = 0; y < size; y++) {
    for (u32 x = 0; x < size; x++) {
      const auto radius = std::hypot(static_cast<f32>(x) - center, static_cast<f32>(y) - center);
      const auto core = smoothstep(0.6f * airy_radius, 1.2f * airy_radius, radius);
      const auto rim = 1.0f - smoothstep(0.5f * center, 0.95f * center, radius);
      psf[static_cast<usize>(y) * size + x] *= core * rim;
    }
  }

  return psf;
}
} // namespace ox
