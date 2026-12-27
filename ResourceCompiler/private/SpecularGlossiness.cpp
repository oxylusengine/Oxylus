#include "SpecularGlossiness.hpp"

#include <array>
#include <basisu/encoder/basisu_enc.h>
#include <cmath>
#include <fmt/format.h>
#include <glm/geometric.hpp>

#include "Parallel.hpp"
#include "Session.hpp"
#include "TextureCompiler.hpp"

namespace ox::rc {
// what glTF's metal/rough model and the renderer's opaque shading reflect off anything that isn't metal
constexpr static auto DIELECTRIC_SPECULAR = 0.04f;

// enough texels per job that a small image isn't split into jobs smaller than their dispatch
constexpr static auto TEXELS_PER_JOB = 65536_u32;

static auto perceived_brightness(const glm::vec3& color) -> f32 {
  return std::sqrt(glm::dot(color * color, glm::vec3(0.299f, 0.587f, 0.114f)));
}

// solves metal/rough's own mix for the metallic that gives back this diffuse and specular
static auto solve_metallic(f32 diffuse, f32 specular, f32 one_minus_specular_strength) -> f32 {
  if (specular < DIELECTRIC_SPECULAR) {
    return 0.0f;
  }

  const auto a = DIELECTRIC_SPECULAR;
  const auto b = diffuse * one_minus_specular_strength / (1.0f - DIELECTRIC_SPECULAR) + specular -
                 2.0f * DIELECTRIC_SPECULAR;
  const auto c = DIELECTRIC_SPECULAR - specular;
  const auto discriminant = glm::max(b * b - 4.0f * a * c, 0.0f);

  return glm::clamp((-b + std::sqrt(discriminant)) / (2.0f * a), 0.0f, 1.0f);
}

auto is_dielectric(const glm::vec3& specular) -> bool { return perceived_brightness(specular) < DIELECTRIC_SPECULAR; }

auto to_metallic_base_color(const glm::vec3& diffuse, const glm::vec3& specular) -> MetallicBaseColor {
  constexpr auto EPSILON = 1e-6f;

  const auto one_minus_specular_strength = 1.0f - glm::max(glm::max(specular.r, specular.g), specular.b);
  const auto metallic = solve_metallic(
    perceived_brightness(diffuse),
    perceived_brightness(specular),
    one_minus_specular_strength
  );

  const auto from_diffuse = diffuse * (one_minus_specular_strength / (1.0f - DIELECTRIC_SPECULAR) /
                                       glm::max(1.0f - metallic, EPSILON));
  const auto from_specular = (specular - DIELECTRIC_SPECULAR * (1.0f - metallic)) / glm::max(metallic, EPSILON);

  return {
    .base_color = glm::max(glm::mix(from_diffuse, from_specular, metallic * metallic), glm::vec3(0.0f)),
    .metallic = metallic,
  };
}

auto estimate_conversion_memory(const SpecularGlossinessImages& images) -> u64 {
  auto extent = glm::uvec2(0);
  for (const auto bytes : {images.diffuse, images.specular_glossiness}) {
    if (const auto image_extent = texture_extent(bytes); image_extent.has_value()) {
      extent = glm::max(extent, *image_extent);
    }
  }

  // two RGBA images, and either what scaling one of them up reads or the mips and blocks one is encoded into
  return static_cast<u64>(extent.x) * extent.y * sizeof(basisu::color_rgba) * 3;
}

// decodes one of the two images at the size both are converted at
static auto decode_at(Session& session, std::span<const u8> bytes, const glm::uvec2& extent, std::string_view name)
  -> option<basisu::image> {
  ZoneScoped;

  if (bytes.empty()) {
    auto image = basisu::image(extent.x, extent.y);
    image.set_all(basisu::color_rgba(255, 255, 255, 255));
    return image;
  }

  auto image = decode_texture(session, bytes, name);
  if (!image.has_value() || (image->get_width() == extent.x && image->get_height() == extent.y)) {
    return image;
  }

  // a tent is the bilinear filter the sampler would have scaled it up with
  auto scaled = basisu::image(extent.x, extent.y);
  if (!basisu::image_resample(*image, scaled, true, "tent")) {
    session.push_error(fmt::format("Couldn't scale '{}' to {}x{}.", name, extent.x, extent.y));
    return nullopt;
  }

  return scaled;
}

static auto to_unorm8(f32 value) -> u8 { return static_cast<u8>(glm::clamp(value, 0.0f, 1.0f) * 255.0f + 0.5f); }

auto convert_specular_glossiness(Session& session, const SpecularGlossinessImages& images, std::string_view name)
  -> option<MetallicRoughnessImages> {
  ZoneScoped;

  auto extent = glm::uvec2(1);
  for (const auto bytes : {images.diffuse, images.specular_glossiness}) {
    if (bytes.empty()) {
      continue;
    }

    const auto image_extent = texture_extent(bytes);
    if (!image_extent.has_value()) {
      session.push_error(fmt::format("'{}' reads an image that isn't a PNG, JPEG, DDS or Basis Universal KTX2.", name));
      return nullopt;
    }

    extent = glm::max(extent, *image_extent);
  }

  // converted in place, the first becomes the albedo and the second the metallic roughness
  auto albedo = decode_at(session, images.diffuse, extent, name);
  if (!albedo.has_value()) {
    return nullopt;
  }

  auto metallic_roughness = decode_at(session, images.specular_glossiness, extent, name);
  if (!metallic_roughness.has_value()) {
    return nullopt;
  }

  static const auto SRGB_TO_LINEAR = [] {
    auto table = std::array<f32, 256>{};
    for (auto i = 0_sz; i < table.size(); i++) {
      table[i] = basisu::srgb_to_linear(static_cast<f32>(i) / 255.0f);
    }

    return table;
  }();
  const auto to_linear = [](const basisu::color_rgba& texel) {
    return glm::vec3(SRGB_TO_LINEAR[texel.r], SRGB_TO_LINEAR[texel.g], SRGB_TO_LINEAR[texel.b]);
  };

  {
    const auto rows_per_job = ox::max(TEXELS_PER_JOB / extent.x, 1_u32);
    auto scope = ParallelScope(session->job_manager);
    for (auto first_row = 0_u32; first_row < extent.y; first_row += rows_per_job) {
      scope.dispatch([&, first_row] {
        ZoneScopedN("Convert specular glossiness rows");

        const auto last_row = ox::min(first_row + rows_per_job, extent.y);
        for (auto y = first_row; y < last_row; y++) {
          for (auto x = 0_u32; x < extent.x; x++) {
            auto& diffuse_texel = (*albedo)(x, y);
            auto& specular_texel = (*metallic_roughness)(x, y);

            const auto converted = to_metallic_base_color(
              to_linear(diffuse_texel) * images.diffuse_factor,
              to_linear(specular_texel) * images.specular_factor
            );
            const auto base_color = glm::min(converted.base_color, glm::vec3(1.0f));
            const auto glossiness = static_cast<f32>(specular_texel.a) / 255.0f * images.glossiness_factor;

            diffuse_texel.r = basisu::g_fast_linear_to_srgb.convert(base_color.r);
            diffuse_texel.g = basisu::g_fast_linear_to_srgb.convert(base_color.g);
            diffuse_texel.b = basisu::g_fast_linear_to_srgb.convert(base_color.b);
            // red is where an occlusion would be packed
            specular_texel.set(255, to_unorm8(1.0f - glossiness), to_unorm8(converted.metallic), 255);
          }
        }
      });
    }
  }

  // one after the other, so only one of them has its mips in memory
  auto albedo_data = encode_texture(session, std::move(*albedo), TextureUsage::Color, fmt::format("{}_albedo", name));
  auto metallic_roughness_data = encode_texture(
    session,
    std::move(*metallic_roughness),
    TextureUsage::Linear,
    fmt::format("{}_metallic_roughness", name)
  );
  if (!albedo_data.has_value() || !metallic_roughness_data.has_value()) {
    return nullopt;
  }

  return MetallicRoughnessImages{
    .albedo = std::move(*albedo_data),
    .metallic_roughness = std::move(*metallic_roughness_data),
  };
}
} // namespace ox::rc
