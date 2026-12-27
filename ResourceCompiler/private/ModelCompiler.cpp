#include "ModelCompiler.hpp"

#include <algorithm>
#include <ankerl/unordered_dense.h>
#include <atomic>
#include <cmath>
#include <expected>
#include <fastgltf/core.hpp>
#include <fastgltf/tools.hpp>
#include <fastgltf/types.hpp>
#include <fmt/format.h>
#include <fmt/std.h>
#include <functional>
#include <glm/ext/vector_uint2_sized.hpp>
#include <glm/ext/vector_uint4_sized.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <glm/gtx/matrix_decompose.hpp>
#include <glm/gtx/quaternion.hpp>
#include <limits>
#include <mutex>
#include <numeric>
#include <queue>
#include <ranges>

#include "AnimationCompiler.hpp"
#include "GltfBufferReader.hpp"
#include "GltfElementTraits.hpp"
#include "GltfUri.hpp"
#include "Parallel.hpp"
#include "Session.hpp"
#include "SpecularGlossiness.hpp"
#include "TextureCompiler.hpp"

#if !FASTGLTF_ENABLE_DEPRECATED_EXT
  #error "fastgltf-ox was built without deprecated_ext, run `xmake repo -u` and then `xmake f --check`"
#endif

namespace ox::rc {
auto get_default_gltf_extensions() -> fastgltf::Extensions {
  auto extensions = fastgltf::Extensions::None;
  extensions |= fastgltf::Extensions::KHR_mesh_quantization;
  extensions |= fastgltf::Extensions::KHR_texture_transform;
  extensions |= fastgltf::Extensions::KHR_texture_basisu;
  extensions |= fastgltf::Extensions::KHR_lights_punctual;
  extensions |= fastgltf::Extensions::KHR_materials_specular;
  extensions |= fastgltf::Extensions::KHR_materials_ior;
  extensions |= fastgltf::Extensions::KHR_materials_iridescence;
  extensions |= fastgltf::Extensions::KHR_materials_volume;
  extensions |= fastgltf::Extensions::KHR_materials_transmission;
  extensions |= fastgltf::Extensions::KHR_materials_clearcoat;
  extensions |= fastgltf::Extensions::KHR_materials_emissive_strength;
  extensions |= fastgltf::Extensions::KHR_materials_sheen;
  extensions |= fastgltf::Extensions::KHR_materials_unlit;
  extensions |= fastgltf::Extensions::KHR_materials_anisotropy;
  extensions |= fastgltf::Extensions::KHR_materials_pbrSpecularGlossiness;
  extensions |= fastgltf::Extensions::EXT_meshopt_compression;
  extensions |= fastgltf::Extensions::EXT_texture_webp;
  extensions |= fastgltf::Extensions::MSFT_texture_dds;

  return extensions;
}

// parsed so a file that requires one still opens, but no material of ours can express them
constexpr static auto INEXPRESSIBLE_EXTENSIONS = fastgltf::Extensions::KHR_materials_specular |
                                                 fastgltf::Extensions::KHR_materials_iridescence |
                                                 fastgltf::Extensions::KHR_materials_clearcoat |
                                                 fastgltf::Extensions::KHR_materials_sheen |
                                                 fastgltf::Extensions::KHR_materials_unlit |
                                                 fastgltf::Extensions::KHR_materials_anisotropy;

// a model that comes out wrong because of an extension looks like a broken import unless something names it
static auto report_dropped_extensions(Session& session, const fastgltf::Asset& asset, const std::filesystem::path& path)
  -> void {
  const auto honoured = get_default_gltf_extensions() & ~INEXPRESSIBLE_EXTENSIONS;
  auto dropped = std::string();
  for (const auto& used : asset.extensionsUsed) {
    const auto name = std::string_view(used);
    const auto known = std::ranges::find(fastgltf::extensionStrings, name, [](const auto& entry) {
      return entry.first;
    });
    if (known != fastgltf::extensionStrings.end() && fastgltf::hasBit(honoured, known->second)) {
      continue;
    }

    dropped += dropped.empty() ? "" : ", ";
    dropped += name;
  }

  if (!dropped.empty()) {
    session.push_message(
      fmt::format("'{}' uses glTF extensions that aren't supported and are ignored: {}.", path, dropped)
    );
  }
}

// no LoadExternalBuffers and no LoadExternalImages: fastgltf reads nothing but the json (and what the file itself
// embeds, a GLB's chunk and data uris). External buffers are mapped by `GltfBufferFiles`, and an external image is a
// sibling asset the importer cooks on its own
auto get_default_gltf_options() -> fastgltf::Options { return fastgltf::Options::None; }

// Priority: DDS > KTX2/basisu > WebP > base imageIndex
auto get_effective_image_index(const fastgltf::Texture& texture) -> option<usize> {
  if (texture.ddsImageIndex.has_value())
    return texture.ddsImageIndex.value();
  if (texture.basisuImageIndex.has_value())
    return texture.basisuImageIndex.value();
  if (texture.webpImageIndex.has_value())
    return texture.webpImageIndex.value();
  if (texture.imageIndex.has_value())
    return texture.imageIndex.value();
  return nullopt;
}

auto gltf_alpha_mode_to_alpha_mode(fastgltf::AlphaMode mode) -> AlphaMode {
  switch (mode) {
    case fastgltf::AlphaMode::Opaque: return AlphaMode::Opaque;
    case fastgltf::AlphaMode::Mask  : return AlphaMode::Mask;
    case fastgltf::AlphaMode::Blend : return AlphaMode::Blend;
  }

  return AlphaMode::Opaque;
}

auto texture_index_of(const fastgltf::TextureInfo& info, usize texture_count) -> u32 {
  if (info.textureIndex >= texture_count) {
    return ModelData::INVALID_INDEX;
  }

  return static_cast<u32>(info.textureIndex);
}

// a material whose specular/glossiness textures become an albedo and a metallic roughness texture of the model's own.
// Conversion `i` fills texture slots `2i` and `2i + 1` after the glTF's, so a recook finds their UUIDs again
struct TextureConversion {
  // glTF textures, INVALID_INDEX for one the material doesn't have
  u32 diffuse_texture_index = ModelData::INVALID_INDEX;
  u32 specular_glossiness_texture_index = ModelData::INVALID_INDEX;
  glm::vec3 diffuse_factor = {};
  glm::vec3 specular_factor = {};
  f32 glossiness_factor = 0.0f;

  auto operator==(const TextureConversion&) const -> bool = default;
};

// null for a material that is read as metal/rough, because it is one or because its author put a textured metal/rough
// version next to the specular/glossiness one, which beats converting
static auto specular_glossiness_of(const fastgltf::Material& gltf_material)
  -> const fastgltf::MaterialSpecularGlossiness* {
  return gltf_material.pbrData.baseColorTexture.has_value() ? nullptr : gltf_material.specularGlossiness.get();
}

// the conversion a material needs, nullopt when factors can say the same and its diffuse texture can stay as it is
static auto texture_conversion_of(const fastgltf::MaterialSpecularGlossiness& source, usize texture_count)
  -> option<TextureConversion> {
  auto conversion = TextureConversion{
    .diffuse_factor = {source.diffuseFactor.x(), source.diffuseFactor.y(), source.diffuseFactor.z()},
    .specular_factor = {source.specularFactor.x(), source.specularFactor.y(), source.specularFactor.z()},
  };
  if (source.diffuseTexture.has_value()) {
    conversion.diffuse_texture_index = texture_index_of(source.diffuseTexture.value(), texture_count);
  }
  if (source.specularGlossinessTexture.has_value()) {
    conversion.specular_glossiness_texture_index = texture_index_of(
      source.specularGlossinessTexture.value(),
      texture_count
    );
  }

  if (conversion.specular_glossiness_texture_index != ModelData::INVALID_INDEX) {
    conversion.glossiness_factor = source.glossinessFactor;
    return conversion;
  }

  // one specular colour for the whole surface. How metallic it is still depends on the diffuse of each texel, unless it
  // is too dark for any metal. The glossiness is a number, so it stays the material's roughness factor
  if (conversion.diffuse_texture_index != ModelData::INVALID_INDEX && !is_dielectric(conversion.specular_factor)) {
    return conversion;
  }

  return nullopt;
}

static auto apply_specular_glossiness(
  const fastgltf::MaterialSpecularGlossiness& source,
  usize texture_count,
  std::vector<TextureConversion>& conversions,
  ModelData::Material& material
) -> void {
  material.albedo_color[3] = source.diffuseFactor.w();
  material.roughness_factor = 1.0f - source.glossinessFactor;

  const auto conversion = texture_conversion_of(source, texture_count);
  if (!conversion.has_value()) {
    const auto converted = to_metallic_base_color(
      {source.diffuseFactor.x(), source.diffuseFactor.y(), source.diffuseFactor.z()},
      {source.specularFactor.x(), source.specularFactor.y(), source.specularFactor.z()}
    );
    material.albedo_color[0] = converted.base_color.r;
    material.albedo_color[1] = converted.base_color.g;
    material.albedo_color[2] = converted.base_color.b;
    material.metallic_factor = converted.metallic;
    if (source.diffuseTexture.has_value()) {
      material.albedo_texture_index = texture_index_of(source.diffuseTexture.value(), texture_count);
    }

    return;
  }

  // materials that only differ in what isn't converted share the result
  const auto found = std::ranges::find(conversions, *conversion);
  const auto conversion_index = static_cast<usize>(found - conversions.begin());
  if (found == conversions.end()) {
    conversions.push_back(*conversion);
  }

  // the factors are in the texels now, all but the ones no texture went into
  material.metallic_factor = 1.0f;
  if (conversion->specular_glossiness_texture_index != ModelData::INVALID_INDEX) {
    material.roughness_factor = 1.0f;
  }

  material.albedo_texture_index = static_cast<u32>(texture_count + conversion_index * 2);
  material.metallic_roughness_texture_index = material.albedo_texture_index + 1;
}

auto gltf_material_to_material(
  Session& session,
  const fastgltf::Material& gltf_material,
  usize texture_count,
  std::vector<TextureConversion>& conversions
) -> ModelData::Material {
  auto material = ModelData::Material{};
  material.name = std::string(gltf_material.name);

  material.alpha_mode = gltf_alpha_mode_to_alpha_mode(gltf_material.alphaMode);
  material.alpha_cutoff = gltf_material.alphaCutoff;

  material.emissive_color[0] = gltf_material.emissiveFactor.x() * gltf_material.emissiveStrength;
  material.emissive_color[1] = gltf_material.emissiveFactor.y() * gltf_material.emissiveStrength;
  material.emissive_color[2] = gltf_material.emissiveFactor.z() * gltf_material.emissiveStrength;

  // Material carries one uv_offset/uv_size for every slot, so only base colour's KHR_texture_transform
  // can be honoured. A transform on any other slot is dropped rather than fought over.
  auto resolve_uv_transform = [&](const fastgltf::TextureInfo& info) {
    if (info.transform) {
      material.uv_offset[0] = info.transform->uvOffset[0];
      material.uv_offset[1] = info.transform->uvOffset[1];
      material.uv_size[0] = info.transform->uvScale[0];
      material.uv_size[1] = info.transform->uvScale[1];
    }
  };

  if (const auto* specular_glossiness = specular_glossiness_of(gltf_material)) {
    apply_specular_glossiness(*specular_glossiness, texture_count, conversions, material);
    if (specular_glossiness->diffuseTexture.has_value()) {
      resolve_uv_transform(specular_glossiness->diffuseTexture.value());
    } else if (specular_glossiness->specularGlossinessTexture.has_value()) {
      resolve_uv_transform(specular_glossiness->specularGlossinessTexture.value());
    }
  } else {
    const auto& pbr = gltf_material.pbrData;
    material.albedo_color[0] = pbr.baseColorFactor.x();
    material.albedo_color[1] = pbr.baseColorFactor.y();
    material.albedo_color[2] = pbr.baseColorFactor.z();
    material.albedo_color[3] = pbr.baseColorFactor.w();
    material.roughness_factor = pbr.roughnessFactor;
    material.metallic_factor = pbr.metallicFactor;

    if (pbr.baseColorTexture.has_value()) {
      material.albedo_texture_index = texture_index_of(pbr.baseColorTexture.value(), texture_count);
      resolve_uv_transform(pbr.baseColorTexture.value());
    }

    if (pbr.metallicRoughnessTexture.has_value()) {
      material.metallic_roughness_texture_index = texture_index_of(pbr.metallicRoughnessTexture.value(), texture_count);
    }
  }

  if (gltf_material.normalTexture.has_value()) {
    material.normal_texture_index = texture_index_of(gltf_material.normalTexture.value(), texture_count);
    material.normal_scale = gltf_material.normalTexture->scale;
  }

  if (gltf_material.occlusionTexture.has_value()) {
    material.occlusion_texture_index = texture_index_of(gltf_material.occlusionTexture.value(), texture_count);
    material.occlusion_strength = gltf_material.occlusionTexture->strength;
  }

  if (gltf_material.emissiveTexture.has_value()) {
    material.emissive_texture_index = texture_index_of(gltf_material.emissiveTexture.value(), texture_count);
  }

  material.double_sided = gltf_material.doubleSided;

  // ior 0 is glTF's compatibility value for a material that opts out of specular, which our fixed f0 can't express
  material.ior = gltf_material.ior;
  if (material.ior == 0.0f) {
    material.ior = 1.0f;
    session.push_message(
      fmt::format("Material '{}' has ior 0, which isn't supported. Using 1.0 instead.", gltf_material.name)
    );
  }

  if (gltf_material.transmission) {
    const auto& transmission = *gltf_material.transmission;
    material.transmission_factor = transmission.transmissionFactor;
    if (transmission.transmissionTexture.has_value()) {
      material.transmission_texture_index = texture_index_of(transmission.transmissionTexture.value(), texture_count);
    }
  }

  if (gltf_material.volume) {
    const auto& volume = *gltf_material.volume;
    material.thickness_factor = volume.thicknessFactor;
    material
      .attenuation_color = {volume.attenuationColor.x(), volume.attenuationColor.y(), volume.attenuationColor.z()};
    if (std::isfinite(volume.attenuationDistance)) {
      material.attenuation_distance = volume.attenuationDistance;
    }

    if (volume.thicknessTexture.has_value()) {
      material.thickness_texture_index = texture_index_of(volume.thicknessTexture.value(), texture_count);
    }
  }

  return material;
}

// lowest first: when materials disagree about a texture, the one needing the most from it wins
static auto usage_rank(TextureUsage usage) -> u32 {
  switch (usage) {
    case TextureUsage::Mask  : return 0;
    case TextureUsage::Color : return 1;
    case TextureUsage::Linear: return 2;
    case TextureUsage::Normal: return 3;
    case TextureUsage::Lut   : return 4;
  }

  return 0;
}

// what every material slot reading a texture needs from it. a texture only occlusion reads (its red channel) can
// drop to one channel, any packed data slot needs all of them unencoded by sRGB
auto extract_texture_usages(const fastgltf::Asset& asset) -> ankerl::unordered_dense::map<usize, TextureUsage> {
  ZoneScoped;

  auto result = ankerl::unordered_dense::map<usize, TextureUsage>{};
  const auto claim = [&result](const auto& info, TextureUsage usage) {
    if (!info.has_value()) {
      return;
    }

    auto [it, inserted] = result.try_emplace(info->textureIndex, usage);
    if (!inserted && usage_rank(usage) > usage_rank(it->second)) {
      it->second = usage;
    }
  };

  for (const auto& material : asset.materials) {
    if (const auto* specular_glossiness = specular_glossiness_of(material)) {
      // what a conversion reads isn't in any slot, only what it writes is
      if (!texture_conversion_of(*specular_glossiness, asset.textures.size()).has_value()) {
        claim(specular_glossiness->diffuseTexture, TextureUsage::Color);
      }
    } else {
      claim(material.pbrData.baseColorTexture, TextureUsage::Color);
      claim(material.pbrData.metallicRoughnessTexture, TextureUsage::Linear);
    }

    claim(material.emissiveTexture, TextureUsage::Color);
    claim(material.normalTexture, TextureUsage::Normal);
    claim(material.occlusionTexture, TextureUsage::Mask);

    if (material.clearcoat) {
      claim(material.clearcoat->clearcoatRoughnessTexture, TextureUsage::Linear);
      claim(material.clearcoat->clearcoatNormalTexture, TextureUsage::Normal);
    }
    if (material.sheen) {
      claim(material.sheen->sheenRoughnessTexture, TextureUsage::Linear);
    }
    if (material.specular) {
      claim(material.specular->specularTexture, TextureUsage::Linear);
    }
    if (material.transmission) {
      claim(material.transmission->transmissionTexture, TextureUsage::Linear);
    }
    if (material.volume) {
      claim(material.volume->thicknessTexture, TextureUsage::Linear);
    }
    if (material.anisotropy) {
      claim(material.anisotropy->anisotropyTexture, TextureUsage::Linear);
    }
  }

  return result;
}

auto read_gltf(Session& session, const std::filesystem::path& path) -> option<fastgltf::Asset> {
  ZoneScoped;

  auto gltf_buffer = fastgltf::GltfDataBuffer::FromPath(path);
  if (fastgltf::determineGltfFileType(gltf_buffer.get()) == fastgltf::GltfType::Invalid) {
    session.push_error(fmt::format("'{}' is not a glTF file.", path));
    return nullopt;
  }

  auto gltf_parser = fastgltf::Parser(get_default_gltf_extensions());
  auto gltf_result = gltf_parser.loadGltf(gltf_buffer.get(), path.parent_path(), get_default_gltf_options());
  if (!gltf_result) {
    session.push_error(fmt::format("Failed to parse '{}': {}", path, fastgltf::getErrorMessage(gltf_result.error())));
    return nullopt;
  }

  return std::move(gltf_result.get());
}

// writes only the two slots it is handed, so a whole model's textures can be decoded at once
auto compile_gltf_texture(
  Session& session,
  const fastgltf::Asset& asset,
  const GltfBufferFiles& buffer_files,
  usize texture_index,
  TextureUsage usage,
  std::string_view model_name,
  ModelData::Texture& entry,
  CompiledTexture& compiled
) -> void {
  ZoneScoped;

  const auto& gltf_texture = asset.textures[texture_index];
  entry.is_srgb = usage == TextureUsage::Color;
  compiled.usage = usage;

  auto image_index = get_effective_image_index(gltf_texture);
  if (!image_index.has_value()) {
    entry.name = fmt::format("{}_texture_{}", model_name, texture_index);
    return;
  }

  const auto& image = asset.images[image_index.value()];
  entry.name = image.name.empty() ? fmt::format("{}_texture_{}", model_name, texture_index) : std::string(image.name);

  if (const auto* uri = std::get_if<fastgltf::sources::URI>(&image.data)) {
    compiled.kind = CompiledTexture::Kind::External;
    compiled.external_path = uri->uri.fspath();
    return;
  }

  const auto bytes = gltf_image_bytes(buffer_files, asset, image);
  if (bytes.empty()) {
    session.push_error(fmt::format("Unsupported image source for texture '{}'.", entry.name));
    return;
  }

  auto data = compile_texture(session, bytes, entry.name, usage);
  if (!data.has_value()) {
    return;
  }

  compiled.kind = CompiledTexture::Kind::Compiled;
  compiled.data = std::move(data.value());
}

// an encoded image, and the file it is mapped from when it isn't part of the glTF
struct GltfImage {
  File file = {};
  std::span<const u8> bytes = {};
};

// `file` stays unopened and `bytes` empty for INVALID_INDEX
static auto open_gltf_image(
  const fastgltf::Asset& asset,
  const GltfBufferFiles& buffer_files,
  const std::filesystem::path& gltf_path,
  u32 texture_index
) -> std::expected<GltfImage, std::string> {
  ZoneScoped;

  auto result = GltfImage{};
  if (texture_index == ModelData::INVALID_INDEX) {
    return result;
  }

  // a glTF's own image is a PNG or JPEG, the ones its extensions add are smaller versions of it that lost more
  const auto& texture = asset.textures[texture_index];
  const auto image_index = texture.imageIndex.has_value() ? option<usize>(texture.imageIndex.value())
                                                          : get_effective_image_index(texture);
  if (!image_index.has_value() || *image_index >= asset.images.size()) {
    return std::unexpected(fmt::format("Texture {} of '{}' has no image.", texture_index, gltf_path));
  }

  const auto& image = asset.images[*image_index];
  const auto* uri = std::get_if<fastgltf::sources::URI>(&image.data);
  if (!uri) {
    result.bytes = gltf_image_bytes(buffer_files, asset, image);
    if (result.bytes.empty()) {
      return std::unexpected(fmt::format("Image {} of '{}' has no bytes.", *image_index, gltf_path));
    }

    return result;
  }

  const auto path = gltf_uri_path(gltf_path.parent_path(), uri->uri.string());
  // checked first, `File` logs every failed open
  auto exists_error = std::error_code{};
  if (!uri->uri.isLocalPath() || !std::filesystem::is_regular_file(path, exists_error)) {
    return std::unexpected(
      fmt::format("Image {} of '{}' names '{}', which doesn't exist.", *image_index, gltf_path, uri->uri.string())
    );
  }

  result.file = File(path, FileAccess::Read);
  const auto* mapped = result.file ? static_cast<const u8*>(result.file.map()) : nullptr;
  if (!mapped) {
    return std::unexpected(fmt::format("Couldn't map image '{}'.", path));
  }

  result.bytes = std::span(mapped, result.file.size);

  return result;
}

// both images of a conversion, mapped but not decoded
struct ConversionSource {
  GltfImage diffuse = {};
  GltfImage specular_glossiness = {};
  SpecularGlossinessImages images = {};
};

static auto open_conversion_source(
  const fastgltf::Asset& asset,
  const GltfBufferFiles& buffer_files,
  const std::filesystem::path& gltf_path,
  const TextureConversion& conversion
) -> std::expected<ConversionSource, std::string> {
  auto diffuse = open_gltf_image(asset, buffer_files, gltf_path, conversion.diffuse_texture_index);
  if (!diffuse.has_value()) {
    return std::unexpected(std::move(diffuse.error()));
  }

  auto specular = open_gltf_image(asset, buffer_files, gltf_path, conversion.specular_glossiness_texture_index);
  if (!specular.has_value()) {
    return std::unexpected(std::move(specular.error()));
  }

  auto source = ConversionSource{.diffuse = std::move(*diffuse), .specular_glossiness = std::move(*specular)};
  source.images = {
    .diffuse = source.diffuse.bytes,
    .specular_glossiness = source.specular_glossiness.bytes,
    .diffuse_factor = conversion.diffuse_factor,
    .specular_factor = conversion.specular_factor,
    .glossiness_factor = conversion.glossiness_factor,
  };

  return source;
}

// fills the two texture slots a conversion owns, so any number of them run at once
static auto compile_texture_conversion(
  Session& session,
  const fastgltf::Asset& asset,
  const GltfBufferFiles& buffer_files,
  const std::filesystem::path& gltf_path,
  const TextureConversion& conversion,
  std::string_view name,
  std::span<ModelData::Texture, 2> entries,
  std::span<CompiledTexture, 2> compiled
) -> void {
  ZoneScoped;

  const auto source = open_conversion_source(asset, buffer_files, gltf_path, conversion);
  if (!source.has_value()) {
    session.push_error(source.error());
    return;
  }

  auto converted = convert_specular_glossiness(session, source->images, name);
  if (!converted.has_value()) {
    return;
  }

  entries[0] = {.name = converted->albedo.name, .is_srgb = true};
  compiled[0] = {
    .kind = CompiledTexture::Kind::Compiled,
    .data = std::move(converted->albedo),
    .usage = TextureUsage::Color,
  };
  entries[1] = {.name = converted->metallic_roughness.name, .is_srgb = false};
  compiled[1] = {
    .kind = CompiledTexture::Kind::Compiled,
    .data = std::move(converted->metallic_roughness),
    .usage = TextureUsage::Linear,
  };
}

auto compile_gltf_lights(const fastgltf::Asset& asset, ModelData& model) -> void {
  model.lights.reserve(asset.lights.size());
  for (const auto& gltf_light : asset.lights) {
    auto& light = model.lights.emplace_back();
    light.name = std::string(gltf_light.name);
    light.type = static_cast<ModelLightType>(gltf_light.type);
    light.color[0] = gltf_light.color.x();
    light.color[1] = gltf_light.color.y();
    light.color[2] = gltf_light.color.z();
    light.intensity = gltf_light.intensity;
    light.has_range = gltf_light.range.has_value();
    light.range = gltf_light.range.value_or(0.0f);
    light.has_inner_cone_angle = gltf_light.innerConeAngle.has_value();
    light.inner_cone_angle = gltf_light.innerConeAngle.value_or(0.0f);
    light.has_outer_cone_angle = gltf_light.outerConeAngle.has_value();
    light.outer_cone_angle = gltf_light.outerConeAngle.value_or(0.0f);
  }
}

struct PendingMesh {
  usize gltf_mesh_index = 0;
  usize gltf_primitive_index = 0;
};

auto flatten_gltf_nodes(
  Session& session,
  const fastgltf::Asset& asset,
  const ankerl::unordered_dense::set<usize>& joint_nodes,
  ModelData& model
) -> std::vector<PendingMesh> {
  ZoneScoped;

  auto pending_meshes = std::vector<PendingMesh>();
  // a glTF mesh is shared by every node that names it, so each primitive is built once and every such node points at
  // the same mesh. Keyed by mesh << 32 | primitive, INVALID_INDEX for a primitive that was rejected and reported
  auto built_primitives = ankerl::unordered_dense::map<u64, u32>();
  // older cooks built one mesh per node primitive and scenes saved then still name meshes that way, this maps each such
  // index to the shared one. Only kept when some primitive repeats, because otherwise the numbering is the same
  auto legacy_mesh_indices = std::vector<u32>();
  auto has_repeated_primitive = false;

  const auto& gltf_default_scene = asset.scenes[asset.defaultScene.value_or(0_sz)];
  struct ProcessingNode {
    usize gltf_node_index = 0;
    usize parent_mesh_group_index = 0;
  };
  auto processing_gltf_nodes = std::queue<ProcessingNode>();

  auto& root_mesh_group = model.mesh_groups.emplace_back();
  root_mesh_group.name = gltf_default_scene.name;
  for (auto node_index : gltf_default_scene.nodeIndices) {
    processing_gltf_nodes.push({node_index, 0});
  }

  while (!processing_gltf_nodes.empty()) {
    auto [gltf_node_index, parent_mesh_group_index] = processing_gltf_nodes.front();
    const auto& node = asset.nodes[gltf_node_index];
    processing_gltf_nodes.pop();

    // joints live in the Skeleton, not the scene graph, because an entity per joint would make
    // hundreds of them per character whose transforms would fight the pose every frame
    if (joint_nodes.contains(gltf_node_index)) {
      if (node.meshIndex.has_value()) {
        session.push_message(
          fmt::format("Bone '{}' carries a mesh; meshes on bones are not supported yet, so it is dropped.", node.name)
        );
      }

      // a prop parented to a bone would need a socket to follow the pose, and there is none yet, so
      // say so rather than letting it vanish
      for (auto child_node_index : node.children) {
        if (!joint_nodes.contains(child_node_index)) {
          session.push_message(
            fmt::format(
              "Node '{}' is parented to bone '{}'; bone attachments are not supported yet, so it is dropped.",
              asset.nodes[child_node_index].name,
              node.name
            )
          );
          continue;
        }

        processing_gltf_nodes.push({child_node_index, parent_mesh_group_index});
      }

      continue;
    }

    const auto mesh_group_index = static_cast<u32>(model.mesh_groups.size());
    model.mesh_groups[parent_mesh_group_index].child_indices.push_back(mesh_group_index);

    auto& mesh_group = model.mesh_groups.emplace_back();
    mesh_group.name = node.name;

    for (auto child_node_index : node.children) {
      processing_gltf_nodes.push({child_node_index, mesh_group_index});
    }

    auto translation = glm::vec3{};
    auto rotation = glm::quat::wxyz(1.0f, 0.0f, 0.0f, 0.0f);
    auto scale = glm::vec3{1.0f, 1.0f, 1.0f};
    if (const auto* trs = std::get_if<fastgltf::TRS>(&node.transform)) {
      translation = glm::make_vec3(trs->translation.data());
      rotation = glm::quat::wxyz(trs->rotation.w(), trs->rotation.x(), trs->rotation.y(), trs->rotation.z());
      scale = glm::make_vec3(trs->scale.data());
    } else if (const auto* mat = std::get_if<fastgltf::math::fmat4x4>(&node.transform)) {
      auto transform_mat = glm::make_mat4x4(mat->data());
      auto skew = glm::vec3{};
      auto perspective = glm::vec4{};
      glm::decompose(transform_mat, scale, rotation, translation, skew, perspective);
    }

    mesh_group.translation[0] = translation.x;
    mesh_group.translation[1] = translation.y;
    mesh_group.translation[2] = translation.z;
    mesh_group.rotation[0] = rotation.x;
    mesh_group.rotation[1] = rotation.y;
    mesh_group.rotation[2] = rotation.z;
    mesh_group.rotation[3] = rotation.w;
    mesh_group.scale[0] = scale.x;
    mesh_group.scale[1] = scale.y;
    mesh_group.scale[2] = scale.z;

    if (node.lightIndex.has_value()) {
      mesh_group.light_indices.push_back(static_cast<u32>(node.lightIndex.value()));
    }

    if (!node.meshIndex.has_value()) {
      continue;
    }

    const auto gltf_mesh_index = node.meshIndex.value();
    const auto& gltf_mesh = asset.meshes[gltf_mesh_index];
    for (const auto& [gltf_primitive, gltf_primitive_index] :
         std::views::zip(gltf_mesh.primitives, std::views::iota(0_sz))) {
      const auto key = (static_cast<u64>(gltf_mesh_index) << 32_u64) | static_cast<u64>(gltf_primitive_index);
      const auto [built, is_first_use] = built_primitives.try_emplace(key, ModelData::INVALID_INDEX);
      if (is_first_use) {
        // dropping a primitive silently is how a whole model goes missing with nothing in the log
        // to say why, so both of these report, once per primitive however many nodes use it
        if (gltf_primitive.findAttribute("POSITION") == gltf_primitive.attributes.end()) {
          session.push_message(
            fmt::format("Primitive {} of mesh '{}' has no POSITION attribute.", gltf_primitive_index, gltf_mesh.name)
          );
          continue;
        }

        // meshlets are triangle lists; strips, fans, lines and points have nothing to build from
        if (gltf_primitive.type != fastgltf::PrimitiveType::Triangles) {
          session.push_message(
            fmt::format("Primitive {} of mesh '{}' is not a triangle list.", gltf_primitive_index, gltf_mesh.name)
          );
          continue;
        }

        built->second = static_cast<u32>(pending_meshes.size());
        pending_meshes.push_back({gltf_mesh_index, gltf_primitive_index});
      } else if (built->second != ModelData::INVALID_INDEX) {
        has_repeated_primitive = true;
      }

      if (built->second == ModelData::INVALID_INDEX) {
        continue;
      }

      mesh_group.mesh_indices.push_back(built->second);
      legacy_mesh_indices.push_back(built->second);
    }
  }

  if (has_repeated_primitive) {
    model.legacy_mesh_indices = std::move(legacy_mesh_indices);
  }

  return pending_meshes;
}

auto read_gltf_primitive(
  Session& session,
  const fastgltf::Asset& asset,
  const GltfBufferFiles& buffer_files,
  const fastgltf::Primitive& primitive,
  std::string name
) -> MeshSource {
  ZoneScoped;

  auto source = MeshSource{};
  source.name = std::move(name);

  const auto position_attrib = primitive.findAttribute("POSITION");
  if (position_attrib == primitive.attributes.end()) {
    return source;
  }

  // decodes meshopt-compressed views, which only this primitive's accessors share, so it lives as long as the read
  const auto reader = GltfBufferReader{.files = &buffer_files};
  const auto readable = [&](const fastgltf::Accessor& accessor, std::string_view what, fastgltf::AccessorType type) {
    if (accessor.type != type) {
      session.push_error(
        fmt::format(
          "Primitive '{}' has {} data of the wrong type (expected {}, got {}), it is skipped.",
          source.name,
          what,
          fastgltf::getAccessorTypeName(type),
          fastgltf::getAccessorTypeName(accessor.type)
        )
      );

      return false;
    }

    if (reader.can_read(asset, accessor)) {
      return true;
    }

    session.push_error(fmt::format("Primitive '{}' has unreadable {} data, it is skipped.", source.name, what));

    return false;
  };

  {
    const auto& accessor = asset.accessors[position_attrib->accessorIndex];
    if (!readable(accessor, "POSITION", fastgltf::AccessorType::Vec3)) {
      return source;
    }

    source.positions.resize(accessor.count);
    fastgltf::iterateAccessorWithIndex<glm::vec3>(
      asset,
      accessor,
      [&](glm::vec3 pos, usize i) { source.positions[i] = pos; },
      reader
    );
  }

  if (primitive.indicesAccessor.has_value()) {
    const auto& index_accessor = asset.accessors[primitive.indicesAccessor.value()];
    if (!readable(index_accessor, "index", fastgltf::AccessorType::Scalar)) {
      source.positions.clear();
      return source;
    }

    source.indices.resize(index_accessor.count);
    fastgltf::iterateAccessorWithIndex<u32>(
      asset,
      index_accessor,
      [&](u32 index, usize i) { source.indices[i] = index; },
      reader
    );
  } else {
    // glTF allows a non-indexed triangle soup but the rest of this pipeline does not, and a
    // sequential index buffer costs one pass while letting meshopt, the meshlet builder and the
    // BLAS work unchanged, leaving vertices unwelded so such a mesh simply gets no LOD chain
    source.indices.resize(source.positions.size());
    std::iota(source.indices.begin(), source.indices.end(), 0_u32);
  }

  if (auto attrib = primitive.findAttribute("NORMAL"); attrib != primitive.attributes.end()) {
    const auto& accessor = asset.accessors[attrib->accessorIndex];
    if (readable(accessor, "NORMAL", fastgltf::AccessorType::Vec3)) {
      source.normals.resize(accessor.count);
      fastgltf::iterateAccessorWithIndex<glm::vec3>(
        asset,
        accessor,
        [&](glm::vec3 normal, usize i) { source.normals[i] = normal; },
        reader
      );
    }
  }

  if (auto attrib = primitive.findAttribute("TEXCOORD_0"); attrib != primitive.attributes.end()) {
    const auto& accessor = asset.accessors[attrib->accessorIndex];
    if (readable(accessor, "TEXCOORD_0", fastgltf::AccessorType::Vec2)) {
      source.texcoords.resize(accessor.count);
      fastgltf::iterateAccessorWithIndex<glm::vec2>(
        asset,
        accessor,
        [&](glm::vec2 uv, usize i) { source.texcoords[i] = uv; },
        reader
      );
    }
  }

  const auto joints_attrib = primitive.findAttribute("JOINTS_0");
  const auto weights_attrib = primitive.findAttribute("WEIGHTS_0");
  if (joints_attrib != primitive.attributes.end() && weights_attrib != primitive.attributes.end()) {
    const auto& joints_accessor = asset.accessors[joints_attrib->accessorIndex];
    const auto& weights_accessor = asset.accessors[weights_attrib->accessorIndex];
    if (
      readable(joints_accessor, "JOINTS_0", fastgltf::AccessorType::Vec4) &&
      readable(weights_accessor, "WEIGHTS_0", fastgltf::AccessorType::Vec4)
    ) {
      source.joints.resize(joints_accessor.count);
      fastgltf::iterateAccessorWithIndex<glm::u16vec4>(
        asset,
        joints_accessor,
        [&](glm::u16vec4 joint, usize i) { source.joints[i] = joint; },
        reader
      );

      source.weights.resize(weights_accessor.count);
      fastgltf::iterateAccessorWithIndex<glm::vec4>(
        asset,
        weights_accessor,
        [&](glm::vec4 weight, usize i) { source.weights[i] = weight; },
        reader
      );
    }
  }

  return source;
}

// writes only the slot it is handed, so a whole model's primitives can be built at once. `on_memory_bound` is
// `MeshBuildOptions::on_memory_bound`, for a caller that keeps count of what the build holds
auto build_pending_mesh(
  Session& session,
  const fastgltf::Asset& asset,
  const GltfBufferFiles& buffer_files,
  const PendingMesh& pending,
  const SkinBinding& skin,
  ModelData::Mesh& out,
  std::function<void(u64)> on_memory_bound = {}
) -> void {
  ZoneScoped;

  const auto& gltf_mesh = asset.meshes[pending.gltf_mesh_index];
  const auto& gltf_primitive = gltf_mesh.primitives[pending.gltf_primitive_index];

  auto name = fmt::format("{}_{}", std::string(gltf_mesh.name), pending.gltf_primitive_index);
  // the build takes the source over and frees it once it is welded, well before its memory peaks
  auto built = build_mesh(
    read_gltf_primitive(session, asset, buffer_files, gltf_primitive, name),
    skin,
    {.on_memory_bound = std::move(on_memory_bound)}
  );
  if (!built.has_value()) {
    session.push_message(fmt::format("Primitive '{}' produced no renderable geometry.", name));
    // The slot has to stay so `MeshGroup::mesh_indices` keeps pointing at the right mesh.
    built = ModelData::Mesh{.name = std::move(name)};
  }

  if (gltf_primitive.materialIndex.has_value()) {
    built->material_index = static_cast<u32>(gltf_primitive.materialIndex.value());
  }

  out = std::move(built.value());
}

// what `build_mesh` will be handed for a primitive, read off its accessors, so both the dispatch order and the memory
// estimate are known before a byte of it is read. A skinned model's primitive only counts as skinned when it carries
// both joint streams
static auto pending_mesh_shape(const fastgltf::Asset& asset, const PendingMesh& pending, bool is_model_skinned)
  -> MeshBuildShape {
  const auto& primitive = asset.meshes[pending.gltf_mesh_index].primitives[pending.gltf_primitive_index];
  const auto has_attribute = [&primitive](std::string_view attribute) {
    return primitive.findAttribute(attribute) != primitive.attributes.end();
  };
  const auto accessor_count = [&asset](usize accessor_index) {
    return accessor_index < asset.accessors.size() ? static_cast<u64>(asset.accessors[accessor_index].count) : 0_u64;
  };

  auto shape = MeshBuildShape{};
  const auto position = primitive.findAttribute("POSITION");
  if (position == primitive.attributes.end()) {
    return shape;
  }

  shape.vertex_count = accessor_count(position->accessorIndex);
  // a primitive without an index buffer gets one index a vertex
  shape.index_count = primitive.indicesAccessor.has_value() ? accessor_count(primitive.indicesAccessor.value())
                                                            : shape.vertex_count;
  shape.has_normals = has_attribute("NORMAL");
  shape.has_texcoords = has_attribute("TEXCOORD_0");
  shape.has_skin = is_model_skinned && has_attribute("JOINTS_0") && has_attribute("WEIGHTS_0");

  return shape;
}

// takes `estimate` bytes of the session's memory budget, and waits while the meshes and texture conversions in flight
// leave too little of it. Nothing in flight always passes, so one bigger than the whole budget runs alone instead of
// never
static auto reserve_cook_memory(Session& session, u64 estimate) -> void {
  ZoneScoped;

  auto& in_flight = session->cook_bytes_in_flight;
  const auto budget = session->memory_budget;
  auto current = in_flight.load(std::memory_order_acquire);
  while (true) {
    const auto fits = current == 0 || (current <= budget && estimate <= budget - current);
    if (fits) {
      if (in_flight.compare_exchange_weak(current, current + estimate, std::memory_order_acq_rel)) {
        return;
      }

      continue;
    }

    // a pool worker that sleeps here takes a thread the queued mesh jobs may need, so it runs them itself first, the
    // way a barrier wait does. A thread outside the pool can only wait
    if (this_thread_worker.id != ~0_u32 && session->job_manager.try_execute_one()) {
      current = in_flight.load(std::memory_order_acquire);
      continue;
    }

    in_flight.wait(current, std::memory_order_acquire);
    current = in_flight.load(std::memory_order_acquire);
  }
}

// hands back whatever `charge` holds of the budget above `bytes`, and wakes the dispatcher that may be waiting for
// it. A mesh's charge is taken whole before it is dispatched and only ever shrinks after that, so a mesh in flight
// never waits for memory and the ones in flight can always finish
static auto shrink_cook_charge(Session& session, u64& charge, u64 bytes) -> void {
  if (bytes >= charge) {
    return;
  }

  session->cook_bytes_in_flight.fetch_sub(charge - bytes, std::memory_order_release);
  session->cook_bytes_in_flight.notify_all();
  charge = bytes;
}

// a mesh that is built and compressed and waits for its turn to be written
struct MeshStreamSlot {
  CompressedMesh chunks = {};
  u32 mesh_index = 0;
  // what the mesh still holds of the budget, its chunks by the time it is ready
  u64 charge = 0;
  // false for a mesh that was skipped or failed, it still takes its turn so the ones after it are not held up
  bool has_chunks = false;
  bool is_ready = false;
};

// where finished meshes meet the file. Jobs finish in any order, `slots` are in dispatch order, and the chunks are
// appended strictly in that order: whoever finishes the mesh next in line writes it and every consecutive one that is
// already waiting. No job ever blocks on another here, a mesh that is early just leaves its chunks in its slot
struct MeshStream {
  Session& session;
  AssetFileWriter& writer;
  ModelData& model;
  std::mutex mutex = {};
  std::vector<MeshStreamSlot> slots = {};
  // the slot to write next, and whether a thread is writing right now. Both belong to `mutex`
  usize next = 0;
  bool is_draining = false;
  std::atomic<bool> has_failed = false;

  MeshStream(Session& session_, AssetFileWriter& writer_, ModelData& model_)
      : session(session_),
        writer(writer_),
        model(model_) {}
};

// writes every slot that is ready and next in line, then returns. One thread at a time does this, the others leave
// their slot and go
static auto drain_mesh_stream(MeshStream& stream) -> void {
  ZoneScoped;

  {
    auto lock = std::unique_lock(stream.mutex);
    if (stream.is_draining) {
      return;
    }

    stream.is_draining = true;
  }

  while (true) {
    auto slot = MeshStreamSlot{};
    {
      auto lock = std::unique_lock(stream.mutex);
      if (stream.next >= stream.slots.size() || !stream.slots[stream.next].is_ready) {
        stream.is_draining = false;
        return;
      }

      slot = std::move(stream.slots[stream.next]);
      stream.next++;
    }

    if (slot.has_chunks && !stream.has_failed.load(std::memory_order_relaxed)) {
      auto& mesh = stream.model.meshes[slot.mesh_index];
      if (auto appended = stream.writer.append_compressed_mesh(slot.chunks, mesh); !appended) {
        stream.session.push_error(fmt::format("Failed to write mesh '{}': {}", mesh.name, appended.error()));
        stream.has_failed.store(true, std::memory_order_relaxed);
      }
    }

    // the mesh is written and its chunks are gone, which were the last of its share of the budget
    slot.chunks = {};
    shrink_cook_charge(stream.session, slot.charge, 0);
  }
}

// the job of one mesh of a streaming cook: build it, compress it, hand it over. `slot_index` is its place in dispatch
// order, and `charge` is what the dispatcher took of the budget for it, the most the build can need. It is handed back
// as the mesh gets past what needed it: the build reports each drop, a built mesh is down to its blob, and a
// compressed one to its chunks, which is all that waits for its turn in the file
static auto stream_pending_mesh(
  MeshStream& stream,
  const fastgltf::Asset& asset,
  const GltfBufferFiles& buffer_files,
  const PendingMesh& pending,
  const SkinBinding& skin,
  u32 mesh_index,
  usize slot_index,
  u64 charge
) -> void {
  ZoneScoped;

  auto chunks = CompressedMesh{};
  auto has_chunks = false;
  // a cook that already failed is thrown away, so the rest of it isn't worth building
  if (!stream.has_failed.load(std::memory_order_relaxed)) {
    auto& mesh = stream.model.meshes[mesh_index];
    build_pending_mesh(stream.session, asset, buffer_files, pending, skin, mesh, [&stream, &charge](u64 bytes) {
      shrink_cook_charge(stream.session, charge, bytes);
    });

    // the blob and the collision positions, and the chunks they are compressed into one after another, each in a
    // buffer that is a little over the size of what goes into it
    const auto mesh_bytes = mesh.blob.size() + mesh.collision_positions.size() * sizeof(f32);
    shrink_cook_charge(stream.session, charge, mesh_bytes * 2 + mesh_bytes / 128 + 4096);

    auto compressed = stream.writer.compress_mesh(mesh, true);
    if (compressed) {
      chunks = std::move(*compressed);
      has_chunks = true;
    } else {
      stream.session.push_error(fmt::format("Failed to compress mesh '{}': {}", mesh.name, compressed.error()));
      stream.has_failed.store(true, std::memory_order_relaxed);
    }
  }

  // nothing but the chunks is left, and a mesh that was skipped or failed holds nothing at all
  shrink_cook_charge(stream.session, charge, has_chunks ? chunks.stored_bytes() : 0_u64);

  {
    auto lock = std::unique_lock(stream.mutex);
    auto& slot = stream.slots[slot_index];
    slot.chunks = std::move(chunks);
    slot.charge = charge;
    slot.has_chunks = has_chunks;
    slot.is_ready = true;
  }

  drain_mesh_stream(stream);
}

auto compile_model(Session& session, const ModelCompileRequest& request) -> option<ModelCompileResult> {
  ZoneScoped;

  auto gltf_asset = read_gltf(session, request.path);
  if (!gltf_asset.has_value()) {
    return nullopt;
  }

  const auto& asset = gltf_asset.value();
  const auto default_scene_index = asset.defaultScene.value_or(0_sz);
  if (default_scene_index >= asset.scenes.size()) {
    session.push_error(
      fmt::format(
        "'{}' has no scene to import, it asks for scene {} and has {}.",
        request.path,
        default_scene_index,
        asset.scenes.size()
      )
    );
    return nullopt;
  }

  // exporters leave extra scenes behind, and only the default one is what the file is meant to show
  if (asset.scenes.size() > 1) {
    session.push_message(
      fmt::format(
        "'{}' has {} scenes, only the default one is supported, importing scene {} ('{}').",
        request.path,
        asset.scenes.size(),
        default_scene_index,
        asset.scenes[default_scene_index].name
      )
    );
  }

  // before anything reads a byte of the model, and it stays until every job below is done
  const auto buffer_files = GltfBufferFiles::build(session, asset, request.path);
  if (!buffer_files.has_value()) {
    return nullopt;
  }

  auto result = ModelCompileResult{};
  auto& model = result.model;
  model.name = request.name.empty() ? request.path.filename().string() : request.name;
  model.default_scene_index = static_cast<u32>(default_scene_index);

  report_dropped_extensions(session, asset, request.path);

  auto conversions = std::vector<TextureConversion>();
  model.materials.reserve(asset.materials.size());
  for (const auto& gltf_material : asset.materials) {
    model.materials.push_back(gltf_material_to_material(session, gltf_material, asset.textures.size(), conversions));
  }

  compile_gltf_lights(asset, model);

  // a clip names the nodes it drives, so more than one skin makes "which skeleton does this clip
  // target" ambiguous. Such a file still imports, just static, the way it did before skinning existed
  if (asset.skins.size() > 1) {
    session.push_message(
      fmt::format("'{}' has {} skins; only one is supported, importing it static.", request.path, asset.skins.size())
    );
  }

  auto skin = option<SkinBuildData>(nullopt);
  auto joint_nodes = ankerl::unordered_dense::set<usize>();
  if (asset.skins.size() == 1) {
    skin = build_gltf_skeleton(session, asset, buffer_files.value(), asset.skins[0]);
    if (!skin.has_value()) {
      return nullopt;
    }

    joint_nodes.insert(skin->bone_to_node.begin(), skin->bone_to_node.end());
    model.skeleton = to_model_skeleton(skin->skeleton);
  }

  const auto skin_binding = skin.has_value() ? SkinBinding{skin->joint_to_bone, skin->skeleton.inverse_bind_pose}
                                             : SkinBinding{};

  // has to stay serial: it walks the node graph breadth-first and grows `model.mesh_groups`
  const auto pending_meshes = flatten_gltf_nodes(session, asset, joint_nodes, model);

  const auto texture_usages = extract_texture_usages(asset);
  auto converted_textures = ankerl::unordered_dense::set<usize>();
  for (const auto& conversion : conversions) {
    converted_textures.insert({conversion.diffuse_texture_index, conversion.specular_glossiness_texture_index});
  }

  // sized up front and filled by index, so the jobs below never touch a growing vector
  model.textures.resize(asset.textures.size() + conversions.size() * 2);
  result.textures.resize(model.textures.size());
  model.meshes.resize(pending_meshes.size());
  // one slot per glTF animation, so a clip that resamples to nothing leaves a `frame_count == 0`
  // hole rather than shifting every UUID the sidecar has recorded after it
  model.animations.resize(skin.has_value() ? asset.animations.size() : 0_sz);

  // a streaming cook builds the biggest meshes first, so the budget is spent on them while little else is competing for
  // it, and that order, with ties broken by index, only depends on the model. It is also the order the chunks reach the
  // file in, so the pack is the same whatever the thread count or the budget
  auto dispatch_order = std::vector<u32>(pending_meshes.size());
  std::iota(dispatch_order.begin(), dispatch_order.end(), 0_u32);
  auto index_counts = std::vector<u64>();
  // the most each mesh's build keeps alive at once, which is what it takes of the budget when it is dispatched
  auto estimates = std::vector<u64>();
  auto stream = option<MeshStream>(nullopt);
  if (request.mesh_writer) {
    index_counts.resize(pending_meshes.size());
    estimates.resize(pending_meshes.size());
    for (auto mesh_index = 0_sz; mesh_index < pending_meshes.size(); mesh_index++) {
      const auto shape = pending_mesh_shape(asset, pending_meshes[mesh_index], skin.has_value());
      index_counts[mesh_index] = shape.index_count;
      estimates[mesh_index] = estimate_mesh_build_memory(shape);
    }

    std::ranges::sort(dispatch_order, [&index_counts](u32 lhs, u32 rhs) {
      return index_counts[lhs] != index_counts[rhs] ? index_counts[lhs] > index_counts[rhs] : lhs < rhs;
    });

    stream.emplace(session, *request.mesh_writer, model);
    stream->slots.resize(pending_meshes.size());
  }

  {
    // texture decodes and mesh builds only read the parsed asset, so they share one barrier and
    // balance a texture-heavy model against a primitive-heavy one
    auto scope = ParallelScope(session->job_manager);

    for (auto texture_index = 0_sz; texture_index < asset.textures.size(); texture_index++) {
      const auto usage_it = texture_usages.find(texture_index);
      // nothing samples what only a conversion reads, so its slot stays empty instead of being cooked and loaded
      if (usage_it == texture_usages.end() && converted_textures.contains(texture_index)) {
        continue;
      }

      // a texture no material reads is most likely colour
      const auto usage = usage_it != texture_usages.end() ? usage_it->second : TextureUsage::Color;
      scope.dispatch([&session, &asset, &buffer_files, &model, &result, texture_index, usage] {
        compile_gltf_texture(
          session,
          asset,
          buffer_files.value(),
          texture_index,
          usage,
          model.name,
          model.textures[texture_index],
          result.textures[texture_index]
        );
      });
    }

    for (auto conversion_index = 0_sz; conversion_index < conversions.size(); conversion_index++) {
      const auto& conversion = conversions[conversion_index];
      // a source that doesn't open is reported by the job, it only costs nothing here
      const auto source = open_conversion_source(asset, buffer_files.value(), request.path, conversion);
      const auto estimate = source.has_value() ? estimate_conversion_memory(source->images) : 0_u64;
      reserve_cook_memory(session, estimate);
      scope.dispatch([&, conversion_index, estimate] {
        const auto first_slot = asset.textures.size() + conversion_index * 2;
        compile_texture_conversion(
          session,
          asset,
          buffer_files.value(),
          request.path,
          conversions[conversion_index],
          fmt::format("{}_material_textures_{}", model.name, conversion_index),
          std::span(model.textures).subspan(first_slot).first<2>(),
          std::span(result.textures).subspan(first_slot).first<2>()
        );

        auto charge = estimate;
        shrink_cook_charge(session, charge, 0);
      });
    }

    for (auto slot_index = 0_sz; slot_index < dispatch_order.size(); slot_index++) {
      const auto mesh_index = dispatch_order[slot_index];
      if (stream.has_value()) {
        // the dispatcher is what waits for room, a job never does, so the jobs in flight can always finish
        const auto estimate = estimates[mesh_index];
        reserve_cook_memory(session, estimate);
        stream->slots[slot_index].mesh_index = mesh_index;
        scope.dispatch(
          [&stream, &asset, &buffer_files, &pending_meshes, &skin_binding, mesh_index, slot_index, estimate] {
            stream_pending_mesh(
              stream.value(),
              asset,
              buffer_files.value(),
              pending_meshes[mesh_index],
              skin_binding,
              mesh_index,
              slot_index,
              estimate
            );
          }
        );
        continue;
      }

      scope.dispatch([&session, &asset, &buffer_files, &model, &pending_meshes, &skin_binding, mesh_index] {
        build_pending_mesh(
          session,
          asset,
          buffer_files.value(),
          pending_meshes[mesh_index],
          skin_binding,
          model.meshes[mesh_index]
        );
      });
    }

    for (auto animation_index = 0_sz; animation_index < model.animations.size(); animation_index++) {
      scope.dispatch([&asset, &buffer_files, &model, &skin, animation_index] {
        auto clip = build_gltf_animation(asset, buffer_files.value(), asset.animations[animation_index], skin.value());
        if (clip.has_value()) {
          model.animations[animation_index] = std::move(clip.value());
        }
      });
    }
  }

  // the jobs are all done, so this is final. The error was reported by whoever hit it
  if (stream.has_value() && stream->has_failed.load(std::memory_order_relaxed)) {
    return nullopt;
  }

  for (const auto& mesh : model.meshes) {
    model.skeleton.max_bone_influence_radius = glm::max(
      model.skeleton.max_bone_influence_radius,
      mesh.max_bone_influence_radius
    );
  }

  return result;
}

auto compile_procedural_mesh(Session& session, const ProceduralMeshRequest& request) -> option<ModelData> {
  ZoneScoped;

  if (request.vertices.empty() || request.indices.empty()) {
    session.push_error("Cannot compile a procedural mesh from empty vertices or indices.");
    return nullopt;
  }

  auto source = MeshSource{};
  source.name = request.name;
  source.indices = request.indices;
  source.positions.reserve(request.vertices.size());
  source.normals.reserve(request.vertices.size());
  source.texcoords.reserve(request.vertices.size());
  for (const auto& vertex : request.vertices) {
    source.positions.emplace_back(vertex.position[0], vertex.position[1], vertex.position[2]);
    source.normals.emplace_back(vertex.normal[0], vertex.normal[1], vertex.normal[2]);
    source.texcoords.emplace_back(vertex.uv[0], vertex.uv[1]);
  }

  auto mesh = build_mesh(source);
  if (!mesh.has_value()) {
    session.push_error(fmt::format("Procedural mesh '{}' produced no renderable geometry.", request.name));
    return nullopt;
  }

  auto model = ModelData{};
  model.name = request.name;
  model.meshes.push_back(std::move(mesh.value()));

  auto& root_group = model.mesh_groups.emplace_back();
  root_group.name = "Root";
  root_group.mesh_indices.push_back(0);

  return model;
}
} // namespace ox::rc
