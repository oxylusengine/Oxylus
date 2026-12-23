#include "Render/Renderer.hpp"

#include <algorithm>
#include <cstring>
#include <gir/vulkan.hpp>
#include <glm/gtc/packing.hpp>

#include "Asset/AssetManager.hpp"
#include "Core/App.hpp"
#include "Core/Enum.hpp"
#include "Core/ModuleRegistry.hpp"
#include "Core/VFS.hpp"
#include "Render/RenderContext.hpp"
#include "Render/RendererInstance.hpp"
#include "Render/Utils/Samplers.hpp"

namespace ox {
static_assert(ModuleHasUpdate<Renderer>, "Renderer::update must be registered as a module update");

static auto is_two_component_format(gir::Format format) -> bool {
  switch (format) {
    case gir::Format::BC5RGUnorm  :
    case gir::Format::BC5RGSnorm  :
    case gir::Format::EACRG11Unorm:
    case gir::Format::EACRG11Snorm:
    case gir::Format::RG8Unorm    :
    case gir::Format::RG8Snorm    :
    case gir::Format::RG16Unorm   :
    case gir::Format::RG16Snorm   :
    case gir::Format::RG16Float   : return true;
    default                       : return false;
  }
}

static auto gpu_material_class(const GPU::Material& material) -> GPU::MaterialClass {
  const auto is_transmissive = glm::unpackHalf1x16(material.transmission_factor) > 0.0f;
  if (static_cast<bool>(material.flags & GPU::MaterialFlag::Water) || is_transmissive) {
    return GPU::MaterialClass::Refractor;
  }

  if (static_cast<bool>(material.flags & GPU::MaterialFlag::AlphaBlend)) {
    return GPU::MaterialClass::Blend;
  }

  return GPU::MaterialClass::Opaque;
}

static auto to_gpu_material(AssetManager& asset_man, RenderContext& render_context, const Material& material)
  -> GPU::Material {
  ZoneScoped;

  const auto uuid_to_image_index = [&asset_man](const UUID& uuid) -> option<u32> {
    if (!uuid || !asset_man.is_loaded(uuid)) {
      return nullopt;
    }

    auto texture = asset_man.get_texture(uuid);
    return texture->view_index();
  };

  const auto albedo_image_index = uuid_to_image_index(material.albedo_texture);
  const auto normal_image_index = uuid_to_image_index(material.normal_texture);
  const auto emissive_image_index = uuid_to_image_index(material.emissive_texture);
  const auto metallic_roughness_image_index = uuid_to_image_index(material.metallic_roughness_texture);
  const auto occlusion_image_index = uuid_to_image_index(material.occlusion_texture);
  const auto transmission_image_index = uuid_to_image_index(material.transmission_texture);
  const auto thickness_image_index = uuid_to_image_index(material.thickness_texture);
  auto sampler_info = SamplerInfo{};
  switch (material.sampling_mode) {
    case SamplingMode::LinearRepeated          : sampler_info = LinearSamplerRepeated; break;
    case SamplingMode::LinearClamped           : sampler_info = LinearSamplerClamped; break;
    case SamplingMode::NearestRepeated         : sampler_info = NearestSamplerRepeated; break;
    case SamplingMode::NearestClamped          : sampler_info = NearestSamplerClamped; break;
    case SamplingMode::LinearRepeatedAnisotropy: sampler_info = LinearSamplerRepeatedAnisotropy; break;
  }
  // every image of the material is sampled with it, so it can't depend on which ones there are
  const auto sampler_index = SlotMap_decode_id(render_context.sampler(sampler_info)).index;

  auto flags = GPU::MaterialFlag::None;
  flags |= albedo_image_index.has_value() ? GPU::MaterialFlag::HasAlbedoImage : GPU::MaterialFlag::None;
  if (normal_image_index.has_value()) {
    flags |= GPU::MaterialFlag::HasNormalImage;

    auto texture = asset_man.get_texture(material.normal_texture);
    if (texture && is_two_component_format(texture->image.format)) {
      flags |= GPU::MaterialFlag::NormalTwoComponent;
    }
  }
  switch (material.alpha_mode) {
    case AlphaMode::Opaque: flags |= GPU::MaterialFlag::AlphaOpaque; break;
    case AlphaMode::Mask  : flags |= GPU::MaterialFlag::AlphaMask; break;
    case AlphaMode::Blend : flags |= GPU::MaterialFlag::AlphaBlend; break;
  }

  flags |= material.flip_normal_y ? GPU::MaterialFlag::NormalFlipY : GPU::MaterialFlag::None;
  flags |= emissive_image_index.has_value() ? GPU::MaterialFlag::HasEmissiveImage : GPU::MaterialFlag::None;
  flags |= metallic_roughness_image_index.has_value() ? GPU::MaterialFlag::HasMetallicRoughnessImage
                                                      : GPU::MaterialFlag::None;
  flags |= occlusion_image_index.has_value() ? GPU::MaterialFlag::HasOcclusionImage : GPU::MaterialFlag::None;
  flags |= transmission_image_index.has_value() ? GPU::MaterialFlag::HasTransmissionImage : GPU::MaterialFlag::None;
  flags |= thickness_image_index.has_value() ? GPU::MaterialFlag::HasThicknessImage : GPU::MaterialFlag::None;
  flags |= material.double_sided ? GPU::MaterialFlag::DoubleSided : GPU::MaterialFlag::None;
  flags |= material.shading_model == ShadingModel::Water ? GPU::MaterialFlag::Water : GPU::MaterialFlag::None;

  constexpr auto MAX_HALF = 65504.0f;
  const auto attenuation_distance = material.attenuation_distance > MAX_HALF ? 0.0f : material.attenuation_distance;

  return GPU::Material{
    .albedo_color =
      glm::u16vec4{
        glm::packHalf1x16(material.albedo_color.x),
        glm::packHalf1x16(material.albedo_color.y),
        glm::packHalf1x16(material.albedo_color.z),
        glm::packHalf1x16(material.albedo_color.w),
      },
    .emissive_color =
      glm::u16vec3{
        glm::packHalf1x16(material.emissive_color.x),
        glm::packHalf1x16(material.emissive_color.y),
        glm::packHalf1x16(material.emissive_color.z),
      },
    .roughness_factor = glm::packHalf1x16(material.roughness_factor),
    .metallic_factor = glm::packHalf1x16(material.metallic_factor),
    .alpha_cutoff = glm::packHalf1x16(material.alpha_cutoff),
    .normal_scale = glm::packHalf1x16(material.normal_scale),
    .occlusion_strength = glm::packHalf1x16(material.occlusion_strength),
    .flags = flags,
    .sampler_index = sampler_index,
    .albedo_image_index = albedo_image_index.value_or(0_u32),
    .normal_image_index = normal_image_index.value_or(0_u32),
    .emissive_image_index = emissive_image_index.value_or(0_u32),
    .metallic_roughness_image_index = metallic_roughness_image_index.value_or(0_u32),
    .occlusion_image_index = occlusion_image_index.value_or(0_u32),
    .uv_size =
      glm::u16vec2{
        glm::packHalf1x16(material.uv_size.x),
        glm::packHalf1x16(material.uv_size.y),
      },
    .uv_offset =
      glm::u16vec2{
        glm::packHalf1x16(material.uv_offset.x),
        glm::packHalf1x16(material.uv_offset.y),
      },
    .transmission_factor = glm::packHalf1x16(material.transmission_factor),
    .ior = glm::packHalf1x16(material.ior),
    .thickness_factor = glm::packHalf1x16(material.thickness_factor),
    .attenuation_distance = glm::packHalf1x16(attenuation_distance),
    .attenuation_color =
      glm::u16vec3{
        glm::packHalf1x16(material.attenuation_color.x),
        glm::packHalf1x16(material.attenuation_color.y),
        glm::packHalf1x16(material.attenuation_color.z),
      },
    .water_detail_scale = glm::packHalf1x16(material.water_detail_scale),
    .water_scatter_color =
      glm::u16vec3{
        glm::packHalf1x16(material.water_scatter_color.x),
        glm::packHalf1x16(material.water_scatter_color.y),
        glm::packHalf1x16(material.water_scatter_color.z),
      },
    .water_shore_fade = glm::packHalf1x16(material.water_shore_fade),
    .water_flow =
      glm::u16vec2{
        glm::packHalf1x16(material.water_flow.x),
        glm::packHalf1x16(material.water_flow.y),
      },
    .transmission_image_index = transmission_image_index.value_or(0_u32),
    .thickness_image_index = thickness_image_index.value_or(0_u32),
  };
}

// queues the dirty materials, or all of them once the buffer had to grow
static auto upload_materials(
  RenderContext& render_context,
  gir::Buffer& buffer,
  std::span<const GPU::Material> materials,
  std::span<const usize> dirty_indices
) -> bool {
  ZoneScoped;

  const auto allocator = render_context.allocator();
  const auto is_growing = buffer.size < materials.size_bytes();
  if (is_growing) {
    const auto grown = allocator.allocate_buffer({
      .size = std::max(materials.size_bytes(), buffer.size * 2),
      .usage = gir::BufferUsage::Storage | gir::BufferUsage::TransferDst,
      .location = gir::MemoryLocation::GpuOnly,
      .name = "materials",
    });
    if (!grown) {
      OX_LOG_ERROR("Failed to allocate the materials buffer ({}).", gir::to_string(grown.error()));
      return false;
    }

    render_context.free(buffer);
    buffer = *grown;
  }

  constexpr auto element_size = sizeof(GPU::Material);
  const auto staged_count = is_growing ? materials.size() : dirty_indices.size();
  const auto staging = allocator.allocate_buffer({
    .size = staged_count * element_size,
    .usage = gir::BufferUsage::TransferSrc,
    .location = gir::MemoryLocation::CpuToGpu,
    .name = "material staging",
  });
  if (!staging) {
    OX_LOG_ERROR("Failed to allocate material staging ({}).", gir::to_string(staging.error()));
    return false;
  }

  auto upload = PendingUpload{
    .target = buffer,
    .last_access = is_growing ? gir::Access::None : gir::Access::MemoryRead,
    .rests_at = gir::Access::MemoryRead,
    .staging = *staging,
  };
  auto* staged = static_cast<GPU::Material*>(staging->mapped);
  if (is_growing) {
    std::ranges::copy(materials, staged);
    upload.buffer_regions.push_back({.src_offset = 0, .dst_offset = 0, .size = materials.size_bytes()});
  } else {
    for (usize i = 0; i < staged_count; i++) {
      const auto index = dirty_indices[i];
      staged[i] = materials[index];

      // sorted, so neighbors join the copy before them
      if (i > 0 && dirty_indices[i - 1] + 1 == index) {
        upload.buffer_regions.back().size += element_size;
        continue;
      }

      upload.buffer_regions.push_back({
        .src_offset = i * element_size,
        .dst_offset = index * element_size,
        .size = element_size,
      });
    }
  }

  render_context.queue_upload(std::move(upload));
  return true;
}

auto Renderer::new_instance(Scene& scene) -> std::unique_ptr<RendererInstance> {
  ZoneScoped;

  if (!initalized) {
    OX_LOG_ERROR("Renderer must be initialized before creating instances!");
    return nullptr;
  }

  return std::make_unique<RendererInstance>(scene);
}

auto Renderer::init(this Renderer& self) -> std::expected<void, std::string> {
  if (self.initalized)
    return std::unexpected("Renderer already initialized!");

  self.initalized = true;

  self.render_context = &App::get_rendercontext();

  // --- Shaders ---
  auto& vfs = App::get_vfs();
  auto shaders_dir = vfs.resolve_physical_dir(VFS::APP_DIR, "Shaders");
  auto shader_file = AssetFile::unpack(shaders_dir / "engine.oxpack");
  if (!shader_file.has_value()) {
    return std::unexpected("Cannot initialize renderer shaders!");
  }

  self.render_context->create_pipelines(*shader_file);

  return {};
}

auto Renderer::update(this Renderer& self, const Timestep&) -> void {
  ZoneScoped;

  self.sync_materials();
}

auto Renderer::sync_materials(this Renderer& self) -> void {
  ZoneScoped;

  if (!self.initalized || !App::has_mod<AssetManager>()) {
    return;
  }

  auto& asset_man = App::mod<AssetManager>();
  // read before the drain, so a change landing in between is counted by the next sync
  const auto revision = asset_man.get_materials_revision();
  const auto dirty_material_ids = asset_man.get_dirty_material_ids();

  for (const auto dirty_id : dirty_material_ids) {
    const auto material = asset_man.get_material(dirty_id);
    if (!material) {
      continue;
    }

    const auto index = static_cast<usize>(SlotMap_decode_id(dirty_id).index);
    if (index >= self.gpu_materials.size()) {
      self.gpu_materials.resize(index + 1, {});
    }

    self.gpu_materials[index] = to_gpu_material(asset_man, *self.render_context, *material.value);
    self.pending_material_indices.emplace_back(index);
  }

  if (revision != self.counted_materials_revision) {
    self.counted_materials_revision = revision;
    self.blend_material_count = 0;
    self.refractor_material_count = 0;
    asset_man.for_each_material_index([&self](usize index) {
      if (index >= self.gpu_materials.size()) {
        return;
      }

      const auto material_class = gpu_material_class(self.gpu_materials[index]);
      self.blend_material_count += material_class == GPU::MaterialClass::Blend;
      self.refractor_material_count += material_class == GPU::MaterialClass::Refractor;
    });
  }

  if (self.pending_material_indices.empty()) {
    return;
  }

  std::ranges::sort(self.pending_material_indices);
  const auto unique_end = std::ranges::unique(self.pending_material_indices);
  self.pending_material_indices.erase(unique_end.begin(), unique_end.end());

  // what couldn't be allocated is tried again next frame
  if (
    upload_materials(*self.render_context, self.materials_buffer, self.gpu_materials, self.pending_material_indices)
  ) {
    self.pending_material_indices.clear();
  }
}

auto Renderer::deinit(this Renderer& self) -> std::expected<void, std::string> {
  ZoneScoped;

  self.render_context->free(self.materials_buffer);
  self.materials_buffer = {};

  return {};
}

} // namespace ox
