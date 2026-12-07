#include "ModelCompiler.hpp"

#include <ankerl/unordered_dense.h>
#include <cmath>
#include <fastgltf/core.hpp>
#include <fastgltf/tools.hpp>
#include <fastgltf/types.hpp>
#include <fmt/format.h>
#include <fmt/std.h>
#include <glm/ext/vector_uint2_sized.hpp>
#include <glm/ext/vector_uint4_sized.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <glm/gtx/matrix_decompose.hpp>
#include <glm/gtx/quaternion.hpp>
#include <limits>
#include <numeric>
#include <queue>
#include <ranges>

#include "AnimationCompiler.hpp"
#include "GltfElementTraits.hpp"
#include "Parallel.hpp"
#include "Session.hpp"
#include "TextureCompiler.hpp"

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
  extensions |= fastgltf::Extensions::EXT_meshopt_compression;
  extensions |= fastgltf::Extensions::EXT_texture_webp;
  extensions |= fastgltf::Extensions::MSFT_texture_dds;

  return extensions;
}

auto get_default_gltf_options() -> fastgltf::Options {
  auto options = fastgltf::Options::None;
  options |= fastgltf::Options::LoadExternalBuffers;

  return options;
}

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

// only an explicit nearest filter counts as a choice, exporters write linear samplers by default
static auto resolve_sampling_mode(
  const fastgltf::Asset& asset, const fastgltf::Material& gltf_material, SamplingMode default_sampling_mode
) -> SamplingMode {
  const auto& base_color = gltf_material.pbrData.baseColorTexture;
  if (!base_color.has_value() || base_color->textureIndex >= asset.textures.size()) {
    return default_sampling_mode;
  }

  const auto& sampler_index = asset.textures[base_color->textureIndex].samplerIndex;
  if (!sampler_index.has_value() || *sampler_index >= asset.samplers.size()) {
    return default_sampling_mode;
  }

  const auto& sampler = asset.samplers[*sampler_index];
  if (!sampler.magFilter.has_value() || *sampler.magFilter != fastgltf::Filter::Nearest) {
    return default_sampling_mode;
  }

  return sampler.wrapS == fastgltf::Wrap::ClampToEdge ? SamplingMode::NearestClamped : SamplingMode::NearestRepeated;
}

auto gltf_material_to_material(
  Session& session,
  const fastgltf::Asset& asset,
  const fastgltf::Material& gltf_material,
  SamplingMode default_sampling_mode
) -> ModelData::Material {
  const auto texture_count = asset.textures.size();
  auto material = ModelData::Material{};
  material.name = std::string(gltf_material.name);

  const auto& pbr = gltf_material.pbrData;
  material.albedo_color[0] = pbr.baseColorFactor.x();
  material.albedo_color[1] = pbr.baseColorFactor.y();
  material.albedo_color[2] = pbr.baseColorFactor.z();
  material.albedo_color[3] = pbr.baseColorFactor.w();
  material.roughness_factor = pbr.roughnessFactor;
  material.metallic_factor = pbr.metallicFactor;

  material.sampling_mode = resolve_sampling_mode(asset, gltf_material, default_sampling_mode);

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

  if (pbr.baseColorTexture.has_value()) {
    material.albedo_texture_index = texture_index_of(pbr.baseColorTexture.value(), texture_count);
    resolve_uv_transform(pbr.baseColorTexture.value());
  }

  if (pbr.metallicRoughnessTexture.has_value()) {
    material.metallic_roughness_texture_index = texture_index_of(pbr.metallicRoughnessTexture.value(), texture_count);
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
    claim(material.pbrData.baseColorTexture, TextureUsage::Color);
    claim(material.emissiveTexture, TextureUsage::Color);
    claim(material.normalTexture, TextureUsage::Normal);
    claim(material.pbrData.metallicRoughnessTexture, TextureUsage::Linear);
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

// Pulls the encoded bytes of an embedded image out of whichever glTF source it lives in.
auto gltf_image_bytes(const fastgltf::Asset& asset, const fastgltf::Image& image) -> std::span<const u8> {
  auto bytes = std::span<const u8>{};

  std::visit(
    ox::match{
      [](const auto&) {},
      [&](const fastgltf::sources::BufferView& v) {
        const auto& buffer_view = asset.bufferViews[v.bufferViewIndex];
        const auto& buffer = asset.buffers[buffer_view.bufferIndex];
        std::visit(
          ox::match{
            [](const auto&) {},
            [&](const fastgltf::sources::Array& array) {
              bytes = std::span(
                reinterpret_cast<const u8*>(array.bytes.data() + buffer_view.byteOffset),
                buffer_view.byteLength
              );
            },
          },
          buffer.data
        );
      },
      [&](const fastgltf::sources::Array& v) {
        bytes = std::span(reinterpret_cast<const u8*>(v.bytes.data()), v.bytes.size_bytes());
      },
    },
    image.data
  );

  return bytes;
}

// writes only the two slots it is handed, so a whole model's textures can be decoded at once
auto compile_gltf_texture(
  Session& session,
  const fastgltf::Asset& asset,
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

  const auto bytes = gltf_image_bytes(asset, image);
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
      // dropping a primitive silently is how a whole model goes missing with nothing in the log
      // to say why, so both of these report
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

      mesh_group.mesh_indices.push_back(static_cast<u32>(pending_meshes.size()));
      pending_meshes.push_back({gltf_mesh_index, gltf_primitive_index});
    }
  }

  return pending_meshes;
}

auto read_gltf_primitive(const fastgltf::Asset& asset, const fastgltf::Primitive& primitive, std::string name)
  -> MeshSource {
  ZoneScoped;

  auto source = MeshSource{};
  source.name = std::move(name);

  const auto position_attrib = primitive.findAttribute("POSITION");
  if (position_attrib == primitive.attributes.end()) {
    return source;
  }

  {
    const auto& accessor = asset.accessors[position_attrib->accessorIndex];
    source.positions.resize(accessor.count);
    fastgltf::iterateAccessorWithIndex<glm::vec3>(asset, accessor, [&](glm::vec3 pos, usize i) {
      source.positions[i] = pos;
    });
  }

  if (primitive.indicesAccessor.has_value()) {
    const auto& index_accessor = asset.accessors[primitive.indicesAccessor.value()];
    source.indices.resize(index_accessor.count);
    fastgltf::iterateAccessorWithIndex<u32>(asset, index_accessor, [&](u32 index, usize i) {
      source.indices[i] = index;
    });
  } else {
    // glTF allows a non-indexed triangle soup but the rest of this pipeline does not, and a
    // sequential index buffer costs one pass while letting meshopt, the meshlet builder and the
    // BLAS work unchanged, leaving vertices unwelded so such a mesh simply gets no LOD chain
    source.indices.resize(source.positions.size());
    std::iota(source.indices.begin(), source.indices.end(), 0_u32);
  }

  if (auto attrib = primitive.findAttribute("NORMAL"); attrib != primitive.attributes.end()) {
    const auto& accessor = asset.accessors[attrib->accessorIndex];
    source.normals.resize(accessor.count);
    fastgltf::iterateAccessorWithIndex<glm::vec3>(asset, accessor, [&](glm::vec3 normal, usize i) {
      source.normals[i] = normal;
    });
  }

  if (auto attrib = primitive.findAttribute("TEXCOORD_0"); attrib != primitive.attributes.end()) {
    const auto& accessor = asset.accessors[attrib->accessorIndex];
    source.texcoords.resize(accessor.count);
    fastgltf::iterateAccessorWithIndex<glm::vec2>(asset, accessor, [&](glm::vec2 uv, usize i) {
      source.texcoords[i] = uv;
    });
  }

  const auto joints_attrib = primitive.findAttribute("JOINTS_0");
  const auto weights_attrib = primitive.findAttribute("WEIGHTS_0");
  if (joints_attrib != primitive.attributes.end() && weights_attrib != primitive.attributes.end()) {
    const auto& joints_accessor = asset.accessors[joints_attrib->accessorIndex];
    source.joints.resize(joints_accessor.count);
    fastgltf::iterateAccessorWithIndex<glm::u16vec4>(asset, joints_accessor, [&](glm::u16vec4 joint, usize i) {
      source.joints[i] = joint;
    });

    const auto& weights_accessor = asset.accessors[weights_attrib->accessorIndex];
    source.weights.resize(weights_accessor.count);
    fastgltf::iterateAccessorWithIndex<glm::vec4>(asset, weights_accessor, [&](glm::vec4 weight, usize i) {
      source.weights[i] = weight;
    });
  }

  return source;
}

// writes only the slot it is handed, so a whole model's primitives can be built at once
auto build_pending_mesh(
  Session& session,
  const fastgltf::Asset& asset,
  const PendingMesh& pending,
  const SkinBinding& skin,
  ModelData::Mesh& out
) -> void {
  ZoneScoped;

  const auto& gltf_mesh = asset.meshes[pending.gltf_mesh_index];
  const auto& gltf_primitive = gltf_mesh.primitives[pending.gltf_primitive_index];

  auto name = fmt::format("{}_{}", std::string(gltf_mesh.name), pending.gltf_primitive_index);
  auto built = build_mesh(read_gltf_primitive(asset, gltf_primitive, name), skin);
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

auto compile_model(Session& session, const ModelCompileRequest& request) -> option<ModelCompileResult> {
  ZoneScoped;

  auto gltf_asset = read_gltf(session, request.path);
  if (!gltf_asset.has_value()) {
    return nullopt;
  }

  const auto& asset = gltf_asset.value();
  if (asset.scenes.size() != 1) {
    session.push_error(fmt::format("'{}' must contain exactly one scene.", request.path));
    return nullopt;
  }

  auto result = ModelCompileResult{};
  auto& model = result.model;
  model.name = request.name.empty() ? request.path.filename().string() : request.name;
  model.default_scene_index = static_cast<u32>(asset.defaultScene.value_or(0_sz));

  model.materials.reserve(asset.materials.size());
  for (const auto& gltf_material : asset.materials) {
    model.materials.push_back(gltf_material_to_material(session, asset, gltf_material, request.default_sampling_mode));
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
    skin = build_gltf_skeleton(session, asset, asset.skins[0]);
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

  // sized up front and filled by index, so the jobs below never touch a growing vector
  model.textures.resize(asset.textures.size());
  result.textures.resize(asset.textures.size());
  model.meshes.resize(pending_meshes.size());
  // one slot per glTF animation, so a clip that resamples to nothing leaves a `frame_count == 0`
  // hole rather than shifting every UUID the sidecar has recorded after it
  model.animations.resize(skin.has_value() ? asset.animations.size() : 0_sz);

  {
    // texture decodes and mesh builds only read the parsed asset, so they share one barrier and
    // balance a texture-heavy model against a primitive-heavy one
    auto scope = ParallelScope(session->job_manager);

    for (auto texture_index = 0_sz; texture_index < asset.textures.size(); texture_index++) {
      // a texture no material reads is most likely colour
      const auto usage_it = texture_usages.find(texture_index);
      const auto usage = usage_it != texture_usages.end() ? usage_it->second : TextureUsage::Color;
      scope.dispatch([&session, &asset, &model, &result, texture_index, usage] {
        compile_gltf_texture(
          session,
          asset,
          texture_index,
          usage,
          model.name,
          model.textures[texture_index],
          result.textures[texture_index]
        );
      });
    }

    for (auto mesh_index = 0_sz; mesh_index < pending_meshes.size(); mesh_index++) {
      scope.dispatch([&session, &asset, &model, &pending_meshes, &skin_binding, mesh_index] {
        build_pending_mesh(session, asset, pending_meshes[mesh_index], skin_binding, model.meshes[mesh_index]);
      });
    }

    for (auto animation_index = 0_sz; animation_index < model.animations.size(); animation_index++) {
      scope.dispatch([&asset, &model, &skin, animation_index] {
        auto clip = build_gltf_animation(asset, asset.animations[animation_index], skin.value());
        if (clip.has_value()) {
          model.animations[animation_index] = std::move(clip.value());
        }
      });
    }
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
