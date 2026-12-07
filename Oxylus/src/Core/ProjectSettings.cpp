#include "Core/ProjectSettings.hpp"

#include <array>
#include <format>
#include <fstream>
#include <sstream>
#include <toml++/toml.hpp>

namespace ox {
static constexpr auto SAMPLING_MODE_NAMES = std::array{
  std::pair{SamplingMode::LinearRepeated, std::string_view("LinearRepeated")},
  std::pair{SamplingMode::LinearClamped, std::string_view("LinearClamped")},
  std::pair{SamplingMode::NearestRepeated, std::string_view("NearestRepeated")},
  std::pair{SamplingMode::NearestClamped, std::string_view("NearestClamped")},
  std::pair{SamplingMode::LinearRepeatedAnisotropy, std::string_view("LinearRepeatedAnisotropy")},
};

auto to_sampling_mode_name(SamplingMode mode) -> std::string_view {
  for (const auto& [value, name] : SAMPLING_MODE_NAMES) {
    if (value == mode) {
      return name;
    }
  }

  return "LinearRepeated";
}

auto parse_sampling_mode(std::string_view name) -> option<SamplingMode> {
  for (const auto& [value, mode_name] : SAMPLING_MODE_NAMES) {
    if (mode_name == name) {
      return value;
    }
  }

  return nullopt;
}

auto ProjectSettings::read(const std::filesystem::path& path) -> std::expected<ProjectSettings, std::string> {
  ZoneScoped;

  auto file = std::ifstream(path, std::ios::binary);
  if (!file.is_open()) {
    return std::unexpected(std::format("Couldn't open {}", path.string()));
  }

  auto content = std::stringstream{};
  content << file.rdbuf();

  auto settings = ProjectSettings{};
  try {
    const auto root = toml::parse(content.str());

    if (const auto v = root["game"]["start_scene"].as_string()) {
      settings.start_scene = v->get();
    }

    if (const auto v = root["import"]["default_sampler"].as_string()) {
      const auto mode = parse_sampling_mode(v->get());
      if (!mode.has_value()) {
        return std::unexpected(std::format("Unknown default_sampler '{}'", v->get()));
      }

      settings.default_sampling_mode = *mode;
    }
  } catch (const std::exception& exc) {
    return std::unexpected(std::format("Couldn't parse {}: {}", path.string(), exc.what()));
  }

  return settings;
}

auto ProjectSettings::write(this const ProjectSettings& self, const std::filesystem::path& path)
  -> std::expected<void, std::string> {
  ZoneScoped;

  const auto root = toml::table{
    {"game", toml::table{{"start_scene", self.start_scene}}},
    {"import", toml::table{{"default_sampler", std::string(to_sampling_mode_name(self.default_sampling_mode))}}},
  };

  auto file = std::ofstream(path, std::ios::binary | std::ios::trunc);
  if (!file.is_open()) {
    return std::unexpected(std::format("Couldn't open {} for writing", path.string()));
  }

  file << root << '\n';
  file.flush();
  if (!file) {
    return std::unexpected(std::format("Couldn't write {}", path.string()));
  }

  return {};
}
} // namespace ox
