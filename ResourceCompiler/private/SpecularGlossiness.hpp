#pragma once

#include <glm/common.hpp>
#include <glm/vec3.hpp>
#include <span>
#include <string_view>

#include "ResourceCompiler.hpp"

namespace ox::rc {
// KHR_materials_pbrSpecularGlossiness describes a surface by its diffuse and specular colours, the renderer by a base
// colour and how metallic it is. The two meet per texel, with the conversion Khronos publishes for the extension

// bump when the same source converts to something else. Only the hashes of models that use the extension have it mixed
// in, so unlike `ASSET_COMPILER_VERSION` it leaves every other pack alone
constexpr static auto SPECULAR_GLOSSINESS_VERSION = 1_u64;

struct MetallicBaseColor {
  // a little over one for a white that reflects less than any dielectric does, the 0.04 the renderer reflects on top
  // makes up for it
  glm::vec3 base_color = {};
  f32 metallic = 0.0f;
};

struct SpecularGlossinessImages {
  // encoded images, one that is empty reads as white
  std::span<const u8> diffuse = {};
  std::span<const u8> specular_glossiness = {};
  glm::vec3 diffuse_factor = glm::vec3(1.0f);
  glm::vec3 specular_factor = glm::vec3(1.0f);
  f32 glossiness_factor = 1.0f;
};

struct MetallicRoughnessImages {
  TextureData albedo = {};
  TextureData metallic_roughness = {};
};

// whether a surface with this specular colour has no metal in it whatever its diffuse is, which makes its base colour
// the diffuse times a constant
auto is_dielectric(const glm::vec3& specular) -> bool;

// linear colours
auto to_metallic_base_color(const glm::vec3& diffuse, const glm::vec3& specular) -> MetallicBaseColor;

// what one conversion keeps in memory at its worst, from the headers of its images
auto estimate_conversion_memory(const SpecularGlossinessImages& images) -> u64;

// both results are as big as the bigger image, and the albedo keeps the diffuse's alpha
auto convert_specular_glossiness(Session& session, const SpecularGlossinessImages& images, std::string_view name)
  -> option<MetallicRoughnessImages>;
} // namespace ox::rc
