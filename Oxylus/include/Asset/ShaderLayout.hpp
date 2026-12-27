#pragma once

#include <array>
#include <string>
#include <vector>
#include <vulkan/vulkan_core.h>

#include "Core/Types.hpp"

namespace ox {
// what a descriptor's declared type allows, a storage buffer declared read only is `Read`
enum class DescriptorUsage : u8 { None, Read, ReadWrite, Sampled, Uniform, AccelerationStructure, InputAttachment };

struct DescriptorBinding {
  u32 set = 0;
  u32 binding = 0;
  VkDescriptorType descriptor_type = VK_DESCRIPTOR_TYPE_MAX_ENUM;
  u32 count = 1;
  bool is_variable_count = false;
  DescriptorUsage usage = DescriptorUsage::None;

  auto operator==(const DescriptorBinding&) const -> bool = default;
};

struct VertexInput {
  u32 location = 0;
  VkFormat format = VK_FORMAT_UNDEFINED;

  auto operator==(const VertexInput&) const -> bool = default;
};

struct SpecConstant {
  u32 id = 0;
  u32 size = 0;

  auto operator==(const SpecConstant&) const -> bool = default;
};

// what one entry point needs from its pipeline, written by the shader compiler next to the SPIR-V
struct ShaderLayout {
  std::string entry_point = {};
  std::vector<DescriptorBinding> bindings = {};
  // sorted by id
  std::vector<SpecConstant> spec_constants = {};
  u32 push_constant_offset = 0;
  u32 push_constant_size = 0;
  // empty for every stage but the vertex stage
  std::vector<VertexInput> vertex_inputs = {};
  // 1x1x1 for stages without one
  std::array<u32, 3> local_size = {1, 1, 1};

  auto operator==(const ShaderLayout&) const -> bool = default;
};
} // namespace ox
