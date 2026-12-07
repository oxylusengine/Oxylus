#include <fstream>
#include <gtest/gtest.h>

#include "Core/ProjectSettings.hpp"

class ProjectSettingsTest : public ::testing::Test {
protected:
  void SetUp() override {
    root = std::filesystem::temp_directory_path() / "ox_project_settings_test";
    std::filesystem::create_directories(root);
  }

  void TearDown() override {
    auto error = std::error_code{};
    std::filesystem::remove_all(root, error);
  }

  auto write_file(std::string_view content) const -> std::filesystem::path {
    const auto path = root / ox::ProjectSettings::FILE_NAME;
    std::ofstream(path, std::ios::trunc) << content;

    return path;
  }

  std::filesystem::path root = {};
};

TEST_F(ProjectSettingsTest, RoundTrips) {
  const auto path = root / ox::ProjectSettings::FILE_NAME;
  const auto settings = ox::ProjectSettings{
    .start_scene = "Scenes/Main.oxscene",
    .default_sampling_mode = ox::SamplingMode::NearestRepeated,
  };
  ASSERT_TRUE(settings.write(path).has_value());

  const auto loaded = ox::ProjectSettings::read(path);
  ASSERT_TRUE(loaded.has_value());
  EXPECT_EQ(loaded->start_scene, "Scenes/Main.oxscene");
  EXPECT_EQ(loaded->default_sampling_mode, ox::SamplingMode::NearestRepeated);
}

TEST_F(ProjectSettingsTest, MissingKeysGiveDefaults) {
  const auto empty = ox::ProjectSettings::read(write_file(""));
  ASSERT_TRUE(empty.has_value());
  EXPECT_TRUE(empty->start_scene.empty());
  EXPECT_EQ(empty->default_sampling_mode, ox::SamplingMode::LinearRepeated);

  const auto partial = ox::ProjectSettings::read(write_file("[game]\nstart_scene = \"A.oxscene\"\n"));
  ASSERT_TRUE(partial.has_value());
  EXPECT_EQ(partial->start_scene, "A.oxscene");
  EXPECT_EQ(partial->default_sampling_mode, ox::SamplingMode::LinearRepeated);
}

TEST_F(ProjectSettingsTest, UnknownSamplerIsAnError) {
  EXPECT_FALSE(ox::ProjectSettings::read(write_file("[import]\ndefault_sampler = \"Bogus\"\n")).has_value());
}

TEST_F(ProjectSettingsTest, ParseErrorIsAnError) {
  EXPECT_FALSE(ox::ProjectSettings::read(write_file("[game\nstart_scene =")).has_value());
}

TEST_F(ProjectSettingsTest, MissingFileIsAnError) {
  EXPECT_FALSE(ox::ProjectSettings::read(root / "nope.toml").has_value());
}

TEST(SamplingModeName, RoundTrips) {
  for (const auto mode : {
         ox::SamplingMode::LinearRepeated,
         ox::SamplingMode::LinearClamped,
         ox::SamplingMode::NearestRepeated,
         ox::SamplingMode::NearestClamped,
         ox::SamplingMode::LinearRepeatedAnisotropy,
       }) {
    const auto parsed = ox::parse_sampling_mode(ox::to_sampling_mode_name(mode));
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(*parsed, mode);
  }

  EXPECT_FALSE(ox::parse_sampling_mode("nope").has_value());
}
