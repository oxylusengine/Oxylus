#include "Render/LensFlareSelection.hpp"

#include <algorithm>
#include <cmath>
#include <glm/geometric.hpp>

namespace ox {
static auto attenuate_point(f32 to_light_dist, f32 cutoff) -> f32 {
  if (cutoff <= 0.0f) {
    return 1.0f / (to_light_dist * to_light_dist + 0.1f);
  }

  auto win = to_light_dist / cutoff;
  win = win * win * win * win;
  win = std::max(0.0f, 1.0f - win);
  win = win * win;
  return win / (to_light_dist * to_light_dist + 0.1f);
}

static auto smoothstep(f32 edge0, f32 edge1, f32 x) -> f32 {
  if (edge0 == edge1) {
    return x < edge0 ? 0.0f : 1.0f;
  }

  const auto t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
  return t * t * (3.0f - 2.0f * t);
}

auto lens_flare_light_score(
  const GPU::Light& light, const glm::vec3& camera_position, const glm::vec3& forward, f32 near_clip
) -> f32 {
  if (light.intensity <= 0.0f) {
    return 0.0f;
  }

  const auto to_light = light.position - camera_position;
  if (glm::dot(to_light, forward) <= near_clip) {
    return 0.0f;
  }

  const auto distance = glm::length(to_light);
  if (light.range > 0.0f && distance >= light.range) {
    return 0.0f;
  }

  auto attenuation = attenuate_point(distance, light.range);
  if (light.kind == GPU::LightKind::Spot) {
    const auto light_direction = to_light / distance;
    const auto cos_angle = glm::dot(-light_direction, glm::normalize(light.direction));
    attenuation *= smoothstep(std::cos(light.outer_cone_angle), std::cos(light.inner_cone_angle), cos_angle);
  }

  const auto max_channel = std::max({light.color.x, light.color.y, light.color.z});
  return light.intensity * attenuation * max_channel;
}

auto select_lens_flare_lights(
  std::span<const GPU::Light> lights,
  const glm::vec3& camera_position,
  const glm::vec3& forward,
  f32 near_clip,
  u32 max_count
) -> ankerl::svector<GPU::Light, GPU::LENS_FLARE_MAX_LOCAL_LIGHTS> {
  struct Scored {
    f32 score = 0.0f;
    u32 index = 0;
  };

  auto scored = ankerl::svector<Scored, 32>{};
  for (auto i = 0_u32; i < lights.size(); i++) {
    if (lights[i].kind == GPU::LightKind::Directional) {
      continue;
    }

    const auto score = lens_flare_light_score(lights[i], camera_position, forward, near_clip);
    if (score > 0.0f) {
      scored.push_back({.score = score, .index = i});
    }
  }

  std::ranges::stable_sort(scored, [](const Scored& a, const Scored& b) -> bool { return a.score > b.score; });

  auto result = ankerl::svector<GPU::Light, GPU::LENS_FLARE_MAX_LOCAL_LIGHTS>{};
  const auto count = std::min({static_cast<u32>(scored.size()), max_count, GPU::LENS_FLARE_MAX_LOCAL_LIGHTS});
  for (auto i = 0_u32; i < count; i++) {
    result.push_back(lights[scored[i].index]);
  }

  return result;
}
} // namespace ox
