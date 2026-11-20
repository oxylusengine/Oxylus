#pragma once

#include <ankerl/svector.h>
#include <glm/vec3.hpp>
#include <span>

#include "Render/GPU/Shared.hpp"

namespace ox {
auto lens_flare_light_score(
  const GPU::Light& light, const glm::vec3& camera_position, const glm::vec3& forward, f32 near_clip
) -> f32;

auto select_lens_flare_lights(
  std::span<const GPU::Light> lights,
  const glm::vec3& camera_position,
  const glm::vec3& forward,
  f32 near_clip,
  u32 max_count
) -> ankerl::svector<GPU::Light, GPU::LENS_FLARE_MAX_LOCAL_LIGHTS>;
} // namespace ox
