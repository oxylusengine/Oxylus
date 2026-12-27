#include "Asset/Texture.hpp"

#include <ankerl/svector.h>
#include <basisu/encoder/basisu_enc.h>
#include <cstring>
#include <gir/vulkan.hpp>
#include <utility>

#include "Asset/AssetFile.hpp"
#include "Core/App.hpp"
#include "Memory/SlotMap.hpp"
#include "Memory/Stack.hpp"
#include "OS/File.hpp"
#include "Render/RenderContext.hpp"
#include "Utils/Log.hpp"

namespace ox {
struct ProcessedTexture {
  gir::Format format = gir::Format::Undefined;
  gir::Extent3D extent = {};
  std::vector<u8> pixels = {};
};

// the signatures basisu's in-memory loaders understand
static auto decode_image(std::span<const u8> bytes, basisu::image& image) -> bool {
  constexpr static u8 PNG[] = {0x89, 'P', 'N', 'G'};
  constexpr static u8 JPEG[] = {0xFF, 0xD8, 0xFF};
  constexpr static u8 QOI[] = {'q', 'o', 'i', 'f'};
  const auto starts_with = [bytes](std::span<const u8> signature) {
    return bytes.size() >= signature.size() && std::memcmp(bytes.data(), signature.data(), signature.size()) == 0;
  };

  if (starts_with(PNG)) {
    return basisu::load_png(bytes.data(), bytes.size(), image);
  }
  if (starts_with(JPEG)) {
    return basisu::load_jpg(bytes.data(), bytes.size(), image);
  }
  if (starts_with(QOI)) {
    return basisu::load_qoi(bytes.data(), bytes.size(), image);
  }

  return false;
}

// a PNG, JPEG or QOI handed over at runtime (UI images, sources nothing cooked), decoded by the same library the cook
// uses
static auto process_generic(std::span<const u8> bytes, bool is_srgb, gir::Extent2D desired_extent)
  -> option<ProcessedTexture> {
  ZoneScoped;

  // the resampler's sRGB tables come from here; it returns straight away once they exist
  basisu::basisu_encoder_init();

  auto image = basisu::image{};
  if (!decode_image(bytes, image)) {
    return nullopt;
  }

  const auto target_w = ox::min(image.get_width(), desired_extent.width);
  const auto target_h = ox::min(image.get_height(), desired_extent.height);
  if (target_w != image.get_width() || target_h != image.get_height()) {
    auto resized = basisu::image(target_w, target_h);
    if (!basisu::image_resample(image, resized, is_srgb)) {
      return nullopt;
    }

    image = std::move(resized);
  }

  // color_rgba is laid out r, g, b, a, which is the RGBA8 the upload expects
  const auto pixels_size = static_cast<usize>(image.get_width()) * image.get_height() * 4;
  const auto* pixels = reinterpret_cast<const u8*>(image.get_ptr());
  return ProcessedTexture{
    .format = is_srgb ? gir::Format::RGBA8Srgb : gir::Format::RGBA8Unorm,
    .extent = {image.get_width(), image.get_height(), 1_u32},
    .pixels = {pixels, pixels + pixels_size},
  };
}

Texture::~Texture() noexcept { destroy(); }

Texture::Texture(Texture&& other) noexcept
    : image(std::exchange(other.image, {})),
      view_id(std::exchange(other.view_id, ImageViewID::Invalid)),
      access(std::exchange(other.access, gir::Access::None)) {}

Texture& Texture::operator=(Texture&& other) noexcept {
  if (this != &other) {
    destroy();

    image = std::exchange(other.image, {});
    view_id = std::exchange(other.view_id, ImageViewID::Invalid);
    access = std::exchange(other.access, gir::Access::None);
  }

  return *this;
}

auto Texture::create(const TextureCreateInfo& info, OX_CALLSTACK) -> Texture {
  ZoneScoped;
  memory::ScopedStack stack;

  auto& render_context = App::get_rendercontext();

  auto usage = info.usage | gir::ImageUsage::TransferDst;
  if (info.level_count > 1) {
    usage |= gir::ImageUsage::TransferSrc;
  }

  const auto debug_name = stack.format("{}:{}", LOC.file_name(), LOC.line());
  const auto image = render_context.allocator().allocate_image({
    .extent = info.extent,
    .format = info.format,
    .usage = usage,
    .image_type = info.image_type,
    .view_type = info.view_type,
    .flags = info.image_flags,
    .mip_levels = info.level_count,
    .array_layers = info.layer_count,
    .name = debug_name,
  });
  if (!image) {
    OX_LOG_ERROR("Failed to create Texture({}), image allocation failed ({}).", LOC, gir::to_string(image.error()));
    return {};
  }

  auto texture = Texture{};
  texture.image = *image;
  texture.view_id = render_context.create_image_view(
    *image,
    {.view_type = info.view_type, .components = info.components, .name = debug_name}
  );
  if (texture.view_id == ImageViewID::Invalid) {
    return {};
  }

  return texture;
}

auto Texture::create(const TextureLoadInfo& info, OX_CALLSTACK) -> Texture {
  ZoneScoped;

  auto bytes = std::span<const u8>{};
  auto file = File();
  if (auto* path = std::get_if<std::filesystem::path>(&info.source)) {
    if (!std::filesystem::exists(*path)) {
      OX_LOG_ERROR("Failed to create Texture({}). Specified path '{}' does not exist.", LOC, *path);
      return {};
    }

    file = File(*path, FileAccess::Read);
    const auto* mapped_data = file.map();
    bytes = std::span{static_cast<const u8*>(mapped_data), file.size};
  } else if (auto* span = std::get_if<std::span<const u8>>(&info.source)) {
    bytes = *span;
  }

  // compressed sources are cooked into a TextureData by the resource compiler, whatever reaches here
  // is a plain image
  const auto desired_extent = gir::Extent2D{info.target_width.value_or(~0_u32), info.target_height.value_or(~0_u32)};
  auto processed_texture = process_generic(bytes, info.is_srgb, desired_extent);
  if (!processed_texture) {
    OX_LOG_ERROR("Failed to create Texture({}). Couldn't process the source data.", LOC);
    return {};
  }

  const auto requested_level_count = info.level_count.value_or(calculate_mip_count(processed_texture->extent));
  auto result = create({
    .format = processed_texture->format,
    .extent = processed_texture->extent,
    .level_count = ox::max(requested_level_count, 1_u32),
    .usage = gir::ImageUsage::Sampled,
  });
  if (!result) {
    return {};
  }

  const std::span<const u8> mip0[] = {processed_texture->pixels};
  result.upload(mip0, gir::Access::FragmentSampled, requested_level_count > 1);

  return result;
}

auto Texture::create(const TextureData& data, const TextureLoadInfo& info, OX_CALLSTACK) -> Texture {
  ZoneScoped;

  if (data.mips.empty()) {
    OX_LOG_ERROR("Failed to create Texture({}). Compiled texture '{}' has no mips.", LOC, data.name);
    return {};
  }

  const auto format = App::get_rendercontext().vulkan->to_format(static_cast<VkFormat>(data.vk_format));
  if (!format) {
    OX_LOG_ERROR("Failed to create Texture({}). '{}' has unsupported format {}.", LOC, data.name, data.vk_format);
    return {};
  }

  auto result = create({
    .format = *format,
    .extent = {data.width, data.height, 1_u32},
    .layer_count = data.layer_count,
    .level_count = static_cast<u32>(data.mips.size()),
    .usage = gir::ImageUsage::Sampled,
    .components = {
      .r = static_cast<VkComponentSwizzle>(data.components[0]),
      .g = static_cast<VkComponentSwizzle>(data.components[1]),
      .b = static_cast<VkComponentSwizzle>(data.components[2]),
      .a = static_cast<VkComponentSwizzle>(data.components[3]),
    },
  });
  if (!result) {
    return {};
  }

  auto per_mip_pixels = ankerl::svector<std::span<const u8>, 16>();
  per_mip_pixels.reserve(data.mips.size());
  for (const auto& mip : data.mips) {
    per_mip_pixels.emplace_back(mip.pixels);
  }

  result.upload(per_mip_pixels, gir::Access::FragmentSampled);

  return result;
}

auto Texture::destroy(this Texture& self) -> void {
  ZoneScoped;

  // never created, so there is nothing to free and possibly no renderer to ask
  if (self.image.is_null()) {
    return;
  }

  // frames still in flight keep both until they are done
  auto& render_context = App::get_rendercontext();
  render_context.destroy_image_view(self.view_id);
  render_context.free(self.image);

  self.image = {};
  self.view_id = ImageViewID::Invalid;
  self.access = gir::Access::None;
}

auto Texture::clear(this Texture& self, const gir::ClearValue& value, gir::Access rests_at) -> void {
  ZoneScoped;

  if (!self) {
    return;
  }

  App::get_rendercontext().queue_upload({
    .target = self.image,
    .last_access = self.access,
    .rests_at = rests_at,
    .clear = value,
  });
  self.access = rests_at;
}

auto Texture::upload(
  this Texture& self, std::span<const std::span<const u8>> per_mip_pixels, gir::Access rests_at, bool generate_remaining
) -> void {
  ZoneScoped;

  // the largest texel block, which a copy's offset has to be aligned to
  constexpr static auto MIP_ALIGNMENT = 16_u64;

  const auto uploaded_count = std::min(static_cast<u32>(per_mip_pixels.size()), self.image.level_count);
  auto staging_size = 0_u64;
  for (const auto pixels : per_mip_pixels.first(uploaded_count)) {
    staging_size += ox::align_up(pixels.size_bytes(), MIP_ALIGNMENT);
  }
  if (staging_size == 0) {
    return;
  }

  auto& render_context = App::get_rendercontext();
  const auto staging = render_context.allocator().allocate_buffer({
    .size = staging_size,
    .usage = gir::BufferUsage::TransferSrc,
    .location = gir::MemoryLocation::CpuToGpu,
    .name = "texture staging",
  });
  if (!staging) {
    OX_LOG_ERROR("Failed to upload a texture, staging allocation failed ({}).", gir::to_string(staging.error()));
    return;
  }

  auto upload = PendingUpload{
    .target = self.image,
    .last_access = self.access,
    .rests_at = rests_at,
    .staging = *staging,
  };
  auto offset = 0_u64;
  for (auto level = 0_u32; level < uploaded_count; level++) {
    const auto pixels = per_mip_pixels[level];
    if (pixels.empty()) {
      continue;
    }

    std::memcpy(static_cast<u8*>(staging->mapped) + offset, pixels.data(), pixels.size_bytes());
    upload.image_regions.push_back({
      .buffer_offset = offset,
      .image_extent =
        {
          std::max(self.image.extent.width >> level, 1_u32),
          std::max(self.image.extent.height >> level, 1_u32),
          std::max(self.image.extent.depth >> level, 1_u32),
        },
      .mip_level = level,
      .layer_count = self.image.layer_count,
    });
    offset += ox::align_up(pixels.size_bytes(), MIP_ALIGNMENT);
  }

  if (generate_remaining && self.image.level_count > uploaded_count) {
    upload.generate_mips_from = uploaded_count - 1;
  }

  render_context.queue_upload(std::move(upload));
  self.access = rests_at;
}

auto Texture::upload(this Texture& self, std::span<const u8> pixels, gir::Access rests_at, bool generate_remaining)
  -> void {
  self.upload(std::span(&pixels, 1), rests_at, generate_remaining);
}

auto Texture::set_name(this const Texture& self, std::string_view name) -> void {
  ZoneScoped;

  const auto& render_context = App::get_rendercontext();
  const auto image = gir::vulkan::to_handle(gir::vulkan::image_handle(self.image));
  render_context.set_name(VK_OBJECT_TYPE_IMAGE, image, name);
  const auto view = gir::vulkan::to_handle(render_context.image_view(self.view_id));
  render_context.set_name(VK_OBJECT_TYPE_IMAGE_VIEW, view, name);
}

auto Texture::view(this const Texture& self) -> TextureView {
  return {.extent = self.image.extent, .image_view_id = self.view_id};
}

auto Texture::view_index(this const Texture& self) -> u32 { return SlotMap_decode_id(self.view_id).index; }
} // namespace ox
