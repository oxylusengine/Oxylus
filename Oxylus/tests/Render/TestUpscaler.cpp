#include <gtest/gtest.h>

#include "Render/Upscaler.hpp"

using namespace ox;

TEST(PixelationExtent, OffWhenHeightIsZero) {
  const auto result = pixelation_extent({1920, 1080}, 0, true);

  EXPECT_EQ(result.size, glm::uvec2(1920, 1080));
  EXPECT_EQ(result.uv_scale, glm::vec2(1.0f, 1.0f));
}

TEST(PixelationExtent, OffWhenOutputIsNotTallerThanMinimum) {
  EXPECT_EQ(pixelation_extent({640, 240}, 240, true).size, glm::uvec2(640, 240));
  EXPECT_EQ(pixelation_extent({320, 200}, 240, false).size, glm::uvec2(320, 200));
}

TEST(PixelationExtent, IntegerScaleDividesEvenly) {
  const auto result = pixelation_extent({1920, 1080}, 240, true);

  EXPECT_EQ(result.size, glm::uvec2(480, 270));
  EXPECT_EQ(result.uv_scale, glm::vec2(1.0f, 1.0f));
}

TEST(PixelationExtent, IntegerScaleCropsRemainder) {
  const auto result = pixelation_extent({1921, 1081}, 240, true);

  EXPECT_EQ(result.size, glm::uvec2(481, 271));
  EXPECT_FLOAT_EQ(result.uv_scale.x, 1921.0f / 1924.0f);
  EXPECT_FLOAT_EQ(result.uv_scale.y, 1081.0f / 1084.0f);
}

TEST(PixelationExtent, IntegerScaleOffWhenFactorIsOne) {
  const auto result = pixelation_extent({800, 400}, 240, true);

  EXPECT_EQ(result.size, glm::uvec2(800, 400));
  EXPECT_EQ(result.uv_scale, glm::vec2(1.0f, 1.0f));
}

TEST(PixelationExtent, StretchModeUsesExactHeight) {
  const auto result = pixelation_extent({1920, 1080}, 240, false);

  EXPECT_EQ(result.size, glm::uvec2(427, 240));
  EXPECT_EQ(result.uv_scale, glm::vec2(1.0f, 1.0f));
}
