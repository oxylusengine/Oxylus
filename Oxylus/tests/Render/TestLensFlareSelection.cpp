#include <gtest/gtest.h>

#include "Render/LensFlareSelection.hpp"

namespace ox {
static auto make_light(glm::vec3 position, f32 intensity, f32 range = 0.0f) -> GPU::Light {
  return GPU::Light{
    .position = position,
    .intensity = intensity,
    .color = glm::vec3(1.0f),
    .range = range,
    .kind = GPU::LightKind::Point,
  };
}

static const auto ORIGIN = glm::vec3(0.0f);
static const auto FORWARD = glm::vec3(0.0f, 0.0f, -1.0f);

TEST(LensFlareSelection, SkipsLightsBehindTheCamera) {
  const auto lights = std::array{make_light({0.0f, 0.0f, 5.0f}, 100.0f)};
  EXPECT_TRUE(select_lens_flare_lights(lights, ORIGIN, FORWARD, 0.1f, 4).empty());
}

TEST(LensFlareSelection, SkipsLightsInsideNearClip) {
  const auto lights = std::array{make_light({0.0f, 0.0f, -0.05f}, 100.0f)};
  EXPECT_TRUE(select_lens_flare_lights(lights, ORIGIN, FORWARD, 0.1f, 4).empty());
}

TEST(LensFlareSelection, SkipsLightsOutOfRange) {
  const auto lights = std::array{
    make_light({0.0f, 0.0f, -20.0f}, 100.0f, 10.0f),
    make_light({0.0f, 0.0f, -5.0f}, 1.0f, 10.0f),
  };
  const auto chosen = select_lens_flare_lights(lights, ORIGIN, FORWARD, 0.1f, 4);
  ASSERT_EQ(chosen.size(), 1u);
  EXPECT_FLOAT_EQ(chosen[0].position.z, -5.0f);
}

TEST(LensFlareSelection, SkipsNonPositiveIntensity) {
  const auto lights = std::array{make_light({0.0f, 0.0f, -5.0f}, 0.0f), make_light({0.0f, 0.0f, -5.0f}, -2.0f)};
  EXPECT_TRUE(select_lens_flare_lights(lights, ORIGIN, FORWARD, 0.1f, 4).empty());
}

TEST(LensFlareSelection, SpotFacingAwayScoresZero) {
  auto away = make_light({0.0f, 0.0f, -5.0f}, 100.0f);
  away.kind = GPU::LightKind::Spot;
  away.direction = {0.0f, 0.0f, -1.0f};
  away.inner_cone_angle = 0.3f;
  away.outer_cone_angle = 0.5f;

  auto toward = away;
  toward.direction = {0.0f, 0.0f, 1.0f};

  const auto lights = std::array{away, toward};
  const auto chosen = select_lens_flare_lights(lights, ORIGIN, FORWARD, 0.1f, 4);
  ASSERT_EQ(chosen.size(), 1u);
  EXPECT_FLOAT_EQ(chosen[0].direction.z, 1.0f);
}

TEST(LensFlareSelection, OrdersByScoreAndTruncates) {
  const auto lights = std::array{
    make_light({0.0f, 0.0f, -10.0f}, 10.0f),
    make_light({0.0f, 0.0f, -2.0f}, 10.0f),
    make_light({0.0f, 0.0f, -4.0f}, 10.0f),
  };
  const auto chosen = select_lens_flare_lights(lights, ORIGIN, FORWARD, 0.1f, 2);
  ASSERT_EQ(chosen.size(), 2u);
  EXPECT_FLOAT_EQ(chosen[0].position.z, -2.0f);
  EXPECT_FLOAT_EQ(chosen[1].position.z, -4.0f);
}

TEST(LensFlareSelection, ColourChannelScalesScore) {
  auto dim = make_light({0.0f, 0.0f, -3.0f}, 10.0f);
  dim.color = {0.1f, 0.05f, 0.0f};
  const auto bright = make_light({0.0f, 0.0f, -6.0f}, 10.0f);

  const auto lights = std::array{dim, bright};
  const auto chosen = select_lens_flare_lights(lights, ORIGIN, FORWARD, 0.1f, 1);
  ASSERT_EQ(chosen.size(), 1u);
  EXPECT_FLOAT_EQ(chosen[0].position.z, -6.0f);
}
} // namespace ox
