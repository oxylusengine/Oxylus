#pragma once

#include <vulkan/vulkan_core.h>

#include "Core/Types.hpp"

namespace ox {
struct SamplerInfo {
  VkFilter mag_filter = VK_FILTER_LINEAR;
  VkFilter min_filter = VK_FILTER_LINEAR;
  VkSamplerMipmapMode mipmap_mode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
  VkSamplerAddressMode address_mode_u = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  VkSamplerAddressMode address_mode_v = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  VkSamplerAddressMode address_mode_w = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
  // 0 turns anisotropy off
  f32 max_anisotropy = 0.0f;
  // VK_COMPARE_OP_NEVER turns comparison off
  VkCompareOp compare_op = VK_COMPARE_OP_NEVER;
  f32 min_lod = 0.0f;
  f32 max_lod = VK_LOD_CLAMP_NONE;
  VkBorderColor border_color = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
  VkSamplerReductionMode reduction_mode = VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE;

  auto operator==(const SamplerInfo&) const -> bool = default;
};

inline constexpr auto NearestSamplerClamped = SamplerInfo{
  .mag_filter = VK_FILTER_NEAREST,
  .min_filter = VK_FILTER_NEAREST,
  .mipmap_mode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
  .address_mode_u = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
  .address_mode_v = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
  .address_mode_w = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
};

inline constexpr auto MinReductionSamplerClamped = SamplerInfo{
  .mag_filter = VK_FILTER_LINEAR,
  .min_filter = VK_FILTER_LINEAR,
  .mipmap_mode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
  .address_mode_u = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
  .address_mode_v = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
  .address_mode_w = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
  .reduction_mode = VK_SAMPLER_REDUCTION_MODE_MIN,
};

inline constexpr auto NearestSamplerRepeated = SamplerInfo{
  .mag_filter = VK_FILTER_NEAREST,
  .min_filter = VK_FILTER_NEAREST,
  .mipmap_mode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
  .address_mode_u = VK_SAMPLER_ADDRESS_MODE_REPEAT,
  .address_mode_v = VK_SAMPLER_ADDRESS_MODE_REPEAT,
  .address_mode_w = VK_SAMPLER_ADDRESS_MODE_REPEAT,
};

inline constexpr auto NearestMagLinearMinSamplerClamped = SamplerInfo{
  .mag_filter = VK_FILTER_LINEAR,
  .min_filter = VK_FILTER_NEAREST,
  .mipmap_mode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
  .address_mode_u = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
  .address_mode_v = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
  .address_mode_w = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
};

inline constexpr auto LinearMipmapNearestSamplerClamped = SamplerInfo{
  .mag_filter = VK_FILTER_NEAREST,
  .min_filter = VK_FILTER_NEAREST,
  .mipmap_mode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
  .address_mode_u = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
  .address_mode_v = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
  .address_mode_w = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
};

inline constexpr auto LinearSamplerRepeated = SamplerInfo{
  .mag_filter = VK_FILTER_LINEAR,
  .min_filter = VK_FILTER_LINEAR,
  .mipmap_mode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
  .address_mode_u = VK_SAMPLER_ADDRESS_MODE_REPEAT,
  .address_mode_v = VK_SAMPLER_ADDRESS_MODE_REPEAT,
  .address_mode_w = VK_SAMPLER_ADDRESS_MODE_REPEAT,
};

inline constexpr auto LinearSamplerRepeatedAnisotropy = SamplerInfo{
  .mag_filter = VK_FILTER_LINEAR,
  .min_filter = VK_FILTER_LINEAR,
  .mipmap_mode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
  .address_mode_u = VK_SAMPLER_ADDRESS_MODE_REPEAT,
  .address_mode_v = VK_SAMPLER_ADDRESS_MODE_REPEAT,
  .address_mode_w = VK_SAMPLER_ADDRESS_MODE_REPEAT,
  .max_anisotropy = 16.0f,
};

inline constexpr auto LinearSamplerClamped = SamplerInfo{
  .mag_filter = VK_FILTER_LINEAR,
  .min_filter = VK_FILTER_LINEAR,
  .mipmap_mode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
  .address_mode_u = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
  .address_mode_v = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
  .address_mode_w = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
};

inline constexpr auto LinearSamplerBorder = SamplerInfo{
  .mag_filter = VK_FILTER_LINEAR,
  .min_filter = VK_FILTER_LINEAR,
  .mipmap_mode = VK_SAMPLER_MIPMAP_MODE_LINEAR,
  .address_mode_u = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
  .address_mode_v = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
  .address_mode_w = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
  .border_color = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK,
};

inline constexpr auto CmpDepthSampler = SamplerInfo{
  .mag_filter = VK_FILTER_LINEAR,
  .min_filter = VK_FILTER_LINEAR,
  .mipmap_mode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
  .address_mode_u = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
  .address_mode_v = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
  .address_mode_w = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
  .compare_op = VK_COMPARE_OP_GREATER_OR_EQUAL,
  .min_lod = 0.0f,
  .max_lod = 0.0f,
};

} // namespace ox
