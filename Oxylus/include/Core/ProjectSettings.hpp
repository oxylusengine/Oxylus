#pragma once

#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

#include "Asset/Material.hpp"
#include "Core/Option.hpp"

namespace ox {
struct ProjectSettings {
  static constexpr auto FILE_NAME = "ProjectSettings.toml";

  std::string start_scene = {};
  SamplingMode default_sampling_mode = SamplingMode::LinearRepeated;

  static auto read(const std::filesystem::path& path) -> std::expected<ProjectSettings, std::string>;
  auto write(this const ProjectSettings& self, const std::filesystem::path& path) -> std::expected<void, std::string>;
};

auto to_sampling_mode_name(SamplingMode mode) -> std::string_view;
auto parse_sampling_mode(std::string_view name) -> option<SamplingMode>;
} // namespace ox
