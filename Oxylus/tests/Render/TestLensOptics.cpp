#include <algorithm>
#include <cmath>
#include <gtest/gtest.h>
#include <numbers>

#include "Render/LensOptics.hpp"

namespace ox {
constexpr std::array<LensPreset, 3> PRESETS = {LensPreset::DoubleGauss50, LensPreset::Wide22, LensPreset::Telephoto250};
constexpr std::array<f32, 3> NOMINAL_FOCAL = {50.0f, 22.0f, 250.0f};
constexpr std::array<f32, 3> FOCAL_TOLERANCE = {0.02f, 0.02f, 0.03f};
constexpr f32 GREEN_NM = 550.0f;
constexpr i32 GREEN = 1;

struct Vec2 {
  f64 y = 0.0;
  f64 z = 0.0;
};

struct ExactRay {
  Vec2 p = {};
  Vec2 d = {};
  f64 n = 1.0;
  std::array<f64, 3> stop_y = {};
  u32 stop_count = 0;
};

static auto exact_hit(ExactRay& ray, f64 vertex_z, f64 radius) -> Vec2 {
  if (radius == 0.0) {
    const auto t = (vertex_z - ray.p.z) / ray.d.z;
    return {ray.p.y + ray.d.y * t, vertex_z};
  }

  const auto cz = vertex_z + radius;
  const auto oy = ray.p.y;
  const auto oz = ray.p.z - cz;
  const auto b = oy * ray.d.y + oz * ray.d.z;
  const auto c = oy * oy + oz * oz - radius * radius;
  const auto disc = std::sqrt(b * b - c);
  for (const auto t : {-b - disc, -b + disc}) {
    const auto hz = oz + ray.d.z * t;
    if ((hz < 0.0) == (radius > 0.0))
      return {ray.p.y + ray.d.y * t, ray.p.z + ray.d.z * t};
  }

  return {};
}

static auto exact_normal(const Vec2& hit, f64 vertex_z, f64 radius, const Vec2& dir) -> Vec2 {
  auto normal = Vec2{1.0, 0.0};
  if (radius == 0.0) {
    normal = {0.0, 1.0};
  } else {
    normal = {(hit.y) / radius, (hit.z - (vertex_z + radius)) / radius};
  }

  if (normal.y * dir.y + normal.z * dir.z > 0.0)
    normal = {-normal.y, -normal.z};

  return normal;
}

static auto exact_surface(ExactRay& ray, const LensSurface& surface, f64 vertex_z, f64 n_next, bool is_reflect)
  -> void {
  const auto hit = exact_hit(ray, vertex_z, static_cast<f64>(surface.radius_mm));
  ray.p = hit;
  if (surface.is_stop)
    return;

  const auto normal = exact_normal(hit, vertex_z, static_cast<f64>(surface.radius_mm), ray.d);
  const auto cosi = -(normal.y * ray.d.y + normal.z * ray.d.z);
  if (is_reflect) {
    ray.d = {ray.d.y + 2.0 * cosi * normal.y, ray.d.z + 2.0 * cosi * normal.z};
    return;
  }

  const auto eta = ray.n / n_next;
  const auto k = 1.0 - eta * eta * (1.0 - cosi * cosi);
  const auto scale = eta * cosi - std::sqrt(k);
  ray.d = {eta * ray.d.y + scale * normal.y, eta * ray.d.z + scale * normal.z};
  ray.n = n_next;
}

struct ExactResult {
  f64 sensor_y = 0.0;
  std::array<f64, 3> stop_y = {};
  u32 stop_count = 0;
};

static auto exact_trace(LensPreset preset, i32 i, i32 j, f64 y0, f64 u0) -> ExactResult {
  const auto surfaces = lens_surfaces(preset);
  const auto system = lens_system(preset, GREEN_NM);
  std::vector<f64> z(surfaces.size());
  std::vector<f64> n_back(surfaces.size());
  auto acc = 0.0;
  for (usize k = 0; k < surfaces.size(); k++) {
    z[k] = acc;
    acc += static_cast<f64>(surfaces[k].thickness_mm);
    n_back[k] = surfaces[k].is_stop ? 1.0 : lens_ior(surfaces[k].ior_d, surfaces[k].abbe_d, GREEN_NM);
  }

  const auto n_front = [&](usize k) {
    return k == 0 ? 1.0 : n_back[k - 1];
  };
  const auto sensor_z = z.back() + static_cast<f64>(system.sensor_distance_mm);

  auto ray = ExactRay{};
  ray.p = {y0, 0.0};
  ray.d = {std::sin(u0), std::cos(u0)};
  auto result = ExactResult{};

  const auto step = [&](usize k, bool is_forward, bool is_reflect) {
    exact_surface(ray, surfaces[k], z[k], is_forward ? n_back[k] : n_front(k), is_reflect);
    if (surfaces[k].is_stop)
      result.stop_y[result.stop_count++] = ray.p.y;
  };

  const auto forward_end = j < 0 ? surfaces.size() : static_cast<usize>(j);
  for (usize k = 0; k < forward_end; k++)
    step(k, true, false);

  if (j >= 0) {
    step(static_cast<usize>(j), true, true);
    ray.n = n_front(static_cast<usize>(j));
    for (i32 k = j - 1; k > i; k--)
      step(static_cast<usize>(k), false, false);

    step(static_cast<usize>(i), false, true);
    ray.n = n_back[static_cast<usize>(i)];
    for (usize k = static_cast<usize>(i) + 1; k < surfaces.size(); k++)
      step(k, true, false);
  }

  const auto t = (sensor_z - ray.p.z) / ray.d.z;
  result.sensor_y = ray.p.y + ray.d.y * t;
  return result;
}

static auto glass_air_indices(LensPreset preset) -> std::vector<i32> {
  const auto surfaces = lens_surfaces(preset);
  std::vector<i32> out;
  for (usize k = 0; k < surfaces.size(); k++) {
    const auto front = k == 0 ? 1.0f : surfaces[k - 1].ior_d;
    if (!surfaces[k].is_stop && ((front == 1.0f) != (surfaces[k].ior_d == 1.0f)))
      out.push_back(static_cast<i32>(k));
  }

  return out;
}

static auto expect_close(f64 expected, f64 actual) -> void {
  const auto tolerance = std::max(0.01 * std::abs(expected), 1e-6);
  EXPECT_NEAR(expected, actual, tolerance);
}

TEST(LensOptics, FocalLengthAndSensor) {
  for (usize p = 0; p < PRESETS.size(); p++) {
    const auto system = lens_system(PRESETS[p]);
    EXPECT_NEAR(std::abs(system.focal_length_mm), NOMINAL_FOCAL[p], NOMINAL_FOCAL[p] * FOCAL_TOLERANCE[p]);
    EXPECT_GT(system.focal_length_mm, 0.0f);
    EXPECT_GT(system.sensor_distance_mm, 0.0f);
  }
}

TEST(LensOptics, PrimaryAIsZeroAtSensor) {
  for (const auto preset : PRESETS) {
    const auto system = lens_system(preset);
    const auto exact = exact_trace(preset, -1, -1, 0.01 * static_cast<f64>(system.front_radius_mm), 0.0);
    EXPECT_LT(std::abs(exact.sensor_y), 1e-3);
  }
}

TEST(LensOptics, GhostCounts) {
  const std::array<usize, 3> expected = {28, 45, 6};
  for (usize p = 0; p < PRESETS.size(); p++) {
    const auto k = glass_air_indices(PRESETS[p]).size();
    EXPECT_EQ(k * (k - 1) / 2, expected[p]);
    EXPECT_EQ(build_lens_ghosts(PRESETS[p], GREEN_NM).size(), expected[p]);
  }
}

TEST(LensOptics, ExactTraceAgreement) {
  for (const auto preset : PRESETS) {
    const auto surfaces = lens_surfaces(preset);
    const auto system = lens_system(preset);
    const auto y0 = 0.01 * static_cast<f64>(system.front_radius_mm);
    const auto u0 = 1e-4;

    const auto primary = exact_trace(preset, -1, -1, y0, u0);
    expect_close(static_cast<f64>(system.focal_length_mm) * u0, primary.sensor_y);
    const auto on_axis = exact_trace(preset, -1, -1, y0, 0.0);
    ASSERT_EQ(on_axis.stop_count, 1u);
    expect_close(static_cast<f64>(system.entrance_to_stop) * y0, on_axis.stop_y[0]);

    const auto ghosts = build_lens_ghosts(preset, GREEN_NM);
    const auto glass_air = glass_air_indices(preset);
    std::vector<std::array<i32, 2>> pairs;
    for (usize a = 0; a < glass_air.size(); a++) {
      for (usize b = a + 1; b < glass_air.size(); b++)
        pairs.push_back({glass_air[a], glass_air[b]});
    }

    ASSERT_EQ(pairs.size(), ghosts.size());
    usize stop_index = 0;
    for (usize k = 0; k < surfaces.size(); k++) {
      if (surfaces[k].is_stop)
        stop_index = k;
    }

    std::vector<usize> picks = {0, pairs.size() - 1};
    for (usize g = 0; g < pairs.size(); g++) {
      if (pairs[g][0] < static_cast<i32>(stop_index) && pairs[g][1] > static_cast<i32>(stop_index)) {
        picks.push_back(g);
        break;
      }
    }

    for (const auto g : picks) {
      const auto& ghost = ghosts[g];
      const auto exact = exact_trace(preset, pairs[g][0], pairs[g][1], y0, u0);
      const auto is_straddling = pairs[g][0] < static_cast<i32>(stop_index) &&
                                 pairs[g][1] > static_cast<i32>(stop_index);
      EXPECT_EQ(ghost.crossing_count, is_straddling ? 3u : 1u);
      ASSERT_EQ(exact.stop_count, ghost.crossing_count);

      expect_close(
        static_cast<f64>(ghost.sensor_a[GREEN]) * y0 + static_cast<f64>(ghost.sensor_b[GREEN]) * u0,
        exact.sensor_y
      );
      for (u32 c = 0; c < ghost.crossing_count; c++) {
        expect_close(
          static_cast<f64>(ghost.crossing_a[c][GREEN]) * y0 + static_cast<f64>(ghost.crossing_b[c][GREEN]) * u0,
          exact.stop_y[c]
        );
      }
    }
  }
}

TEST(LensOptics, Dispersion) {
  EXPECT_NEAR(lens_ior(1.5f, 50.0f, 587.6f), 1.5f, 1e-5f);
  EXPECT_EQ(lens_ior(1.0f, 30.0f, 450.0f), 1.0f);
  EXPECT_EQ(lens_ior(1.0f, 0.0f, 650.0f), 1.0f);
  EXPECT_GT(lens_ior(1.5f, 50.0f, 450.0f), lens_ior(1.5f, 50.0f, 650.0f));
}

TEST(LensOptics, Coating) {
  const auto bare = ((1.52f - 1.0f) / (1.52f + 1.0f)) * ((1.52f - 1.0f) / (1.52f + 1.0f));
  const auto at_design = coated_reflectance(1.0f, 1.52f, 1.38f, 550.0f, 550.0f);
  EXPECT_LT(at_design, bare);
  EXPECT_LT(at_design, 0.015f);
  EXPECT_LE(at_design, coated_reflectance(1.0f, 1.52f, 1.38f, 550.0f, 450.0f));
  EXPECT_LE(at_design, coated_reflectance(1.0f, 1.52f, 1.38f, 550.0f, 650.0f));
  EXPECT_LT(coated_reflectance(1.0f, 1.52f, std::sqrt(1.52f), 550.0f, 550.0f), 1e-6f);
}

static auto psf_at(const std::vector<f32>& psf, u32 size, f32 x, f32 y) -> f32 {
  const auto x0 = static_cast<u32>(std::floor(x));
  const auto y0 = static_cast<u32>(std::floor(y));
  const auto fx = x - static_cast<f32>(x0);
  const auto fy = y - static_cast<f32>(y0);
  const auto at = [&](u32 px, u32 py) {
    return psf[static_cast<usize>(py) * size + px];
  };
  return (at(x0, y0) * (1.0f - fx) + at(x0 + 1, y0) * fx) * (1.0f - fy) +
         (at(x0, y0 + 1) * (1.0f - fx) + at(x0 + 1, y0 + 1) * fx) * fy;
}

TEST(LensOptics, StarburstCircle) {
  constexpr u32 SIZE = 512;
  const auto raw = build_starburst_psf_raw(64, 1.0f, SIZE);
  auto sum = 0.0;
  for (const auto value : raw)
    sum += static_cast<f64>(value);

  EXPECT_NEAR(sum, 1.0, 1e-4);

  const auto expected = 1.22f * static_cast<f32>(SIZE) / (static_cast<f32>(SIZE) * 0.25f);
  constexpr usize BINS = 40;
  std::array<f64, BINS> total = {};
  std::array<f64, BINS> count = {};
  const auto center = static_cast<f32>(SIZE / 2);
  for (u32 y = 0; y < SIZE; y++) {
    for (u32 x = 0; x < SIZE; x++) {
      const auto r = std::hypot(static_cast<f32>(x) - center, static_cast<f32>(y) - center);
      const auto bin = static_cast<usize>(r * 2.0f);
      if (bin < BINS) {
        total[bin] += static_cast<f64>(raw[static_cast<usize>(y) * SIZE + x]);
        count[bin] += 1.0;
      }
    }
  }

  usize best = 4;
  for (usize b = 4; b < 15; b++) {
    if (total[b] / count[b] < total[best] / count[best])
      best = b;
  }

  const auto radius = (static_cast<f32>(best) + 0.5f) * 0.5f;
  EXPECT_NEAR(radius, expected, expected * 0.1f);
}

TEST(LensOptics, StarburstHexagon) {
  constexpr u32 SIZE = 512;
  const auto psf = build_starburst_psf(6, 0.0f, SIZE);
  const auto center = static_cast<f32>(SIZE / 2);

  const auto sample = [&](f32 degrees) {
    auto total = 0.0f;
    for (f32 radius = 18.0f; radius <= 22.0f; radius += 0.5f) {
      const auto angle = degrees * std::numbers::pi_v<f32> / 180.0f;
      total += psf_at(psf, SIZE, center + radius * std::cos(angle), center + radius * std::sin(angle));
    }

    return total;
  };

  for (const auto base : {0.0f, 30.0f, 90.0f}) {
    const auto a = sample(base);
    const auto b = sample(base + 60.0f);
    EXPECT_NEAR(a, b, 0.05f * std::max(a, b)) << base;
  }

  for (const auto [dx, dy] : {std::pair{20, 3}, std::pair{7, 31}, std::pair{-12, 9}}) {
    const auto cx = static_cast<i32>(SIZE / 2);
    const auto p = psf[static_cast<usize>(cx + dy) * SIZE + static_cast<usize>(cx + dx)];
    const auto q = psf[static_cast<usize>(cx - dy) * SIZE + static_cast<usize>(cx - dx)];
    EXPECT_NEAR(p, q, 1e-4f * std::max(p, q));
  }
}

TEST(LensOptics, StopRadius) {
  const auto system = lens_system(LensPreset::DoubleGauss50);
  EXPECT_LT(lens_stop_radius(system, 8.0f), system.stop_max_radius_mm);
  EXPECT_FLOAT_EQ(lens_stop_radius(system, 1.0f), system.stop_max_radius_mm);
}
} // namespace ox
