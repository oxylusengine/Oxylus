#pragma once

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <gir/types.hpp>
#include <limits>
#include <source_location>
#include <span>
#include <string_view>
#include <variant>
#include <vulkan/vulkan_core.h>

#include "Core/Base.hpp"
#include "Core/Option.hpp"
#include "Core/Types.hpp"
#include "Render/Fwd.hpp"

namespace ox {
struct TextureData;

enum class TextureID : u64 { Invalid = std::numeric_limits<u64>::max() };

using TextureDataSource = std::variant<std::filesystem::path, std::span<const u8>>;

struct TextureCreateInfo {
  gir::Format format = gir::Format::RGBA8Srgb;
  gir::Extent3D extent = {};
  u32 layer_count = 1;
  u32 level_count = 1;
  gir::ImageFlags image_flags = gir::ImageFlags::None;
  gir::ImageType image_type = gir::ImageType::e2D;
  gir::ImageUsage usage = gir::ImageUsage::None;
  gir::ImageViewType view_type = gir::ImageViewType::Auto;
  VkComponentMapping components = {};
};

struct TextureLoadInfo {
  TextureDataSource source = {};
  option<u32> level_count = nullopt;
  bool is_srgb = true;
  option<u32> target_width = nullopt;
  option<u32> target_height = nullopt;
};

// what drawing a texture in the UI needs of it
struct TextureView {
  gir::Extent3D extent = {};
  ImageViewID image_view_id = ImageViewID::Invalid;

  operator bool() const { return image_view_id != ImageViewID::Invalid; }
};

// an image with a view in the bindless set
struct Texture {
  gir::Image image = {};
  ImageViewID view_id = ImageViewID::Invalid;
  // how the last module that used the image left it, None while it has no contents. Whoever exports it at something
  // else writes that here
  gir::Access access = gir::Access::None;

  Texture() = default;
  ~Texture() noexcept;
  Texture(const Texture&) = delete;
  Texture& operator=(const Texture&) = delete;

  Texture(Texture&&) noexcept;
  Texture& operator=(Texture&&) noexcept;

  static auto create(const TextureCreateInfo& info, OX_THISCALL) -> Texture;
  static auto create(const TextureLoadInfo& info, OX_THISCALL) -> Texture;
  static auto create(const TextureData& data, const TextureLoadInfo& info, OX_THISCALL) -> Texture;
  auto destroy(this Texture&) -> void;

  // both are queued on the render context, and later frames find the image at `rests_at`
  auto clear(this Texture& self, const gir::ClearValue& value, gir::Access rests_at) -> void;
  // tightly packed, every layer of a mip after the other. `generate_remaining` blits the mips past the given ones
  auto upload(
    this Texture& self,
    std::span<const std::span<const u8>> per_mip_pixels,
    gir::Access rests_at,
    bool generate_remaining = false
  ) -> void;

  auto upload(this Texture& self, std::span<const u8> pixels, gir::Access rests_at, bool generate_remaining = false)
    -> void;

  auto set_name(this const Texture& self, std::string_view name) -> void;

  auto view(this const Texture& self) -> TextureView;
  auto view_index(this const Texture& self) -> u32;

  operator bool() const { return !image.is_null(); }

  static auto calculate_mip_count(const gir::Extent3D& extent) -> u32 {
    return static_cast<u32>(log2f(static_cast<f32>(std::max({extent.width, extent.height, extent.depth})))) + 1;
  }
};
} // namespace ox
