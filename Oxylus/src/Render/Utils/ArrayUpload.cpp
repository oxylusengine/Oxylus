#include "Render/Utils/ArrayUpload.hpp"

#include <algorithm>
#include <gir/vulkan.hpp>

#include "Utils/Log.hpp"

namespace ox {
auto stage_array(
  RenderContext& render_context,
  gir::Buffer& buffer,
  usize count,
  usize element_size,
  std::span<u32> dirty_indices,
  bool is_full,
  std::string_view name
) -> option<StagedArray> {
  ZoneScoped;

  const auto allocator = render_context.allocator();
  const auto size = count * element_size;
  const auto is_growing = buffer.size < size;
  auto staged = StagedArray{.is_full = is_full || is_growing};
  auto staged_count = count;
  if (!staged.is_full) {
    std::ranges::sort(dirty_indices);
    const auto unique_end = std::ranges::unique(dirty_indices).begin();
    const auto end = std::lower_bound(dirty_indices.begin(), unique_end, count);
    staged_count = static_cast<usize>(end - dirty_indices.begin());
    staged.indices = dirty_indices.first(staged_count);
    if (staged_count == 0) {
      return staged;
    }
  }

  const auto staging = allocator.allocate_buffer({
    .size = staged_count * element_size,
    .usage = gir::BufferUsage::TransferSrc,
    .location = gir::MemoryLocation::CpuToGpu,
    .name = "array staging",
  });
  if (!staging) {
    OX_LOG_ERROR("Failed to allocate staging for the {} buffer ({}).", name, gir::to_string(staging.error()));
    return nullopt;
  }

  // last, so a failure leaves the old buffer and what is in it alone
  if (is_growing) {
    const auto grown = allocator.allocate_buffer({
      .size = std::max<u64>(size, buffer.size * 2),
      .usage = gir::BufferUsage::Storage | gir::BufferUsage::TransferSrc | gir::BufferUsage::TransferDst,
      .location = gir::MemoryLocation::GpuOnly,
      .name = name,
    });
    if (!grown) {
      OX_LOG_ERROR("Failed to allocate the {} buffer ({}).", name, gir::to_string(grown.error()));
      render_context.free(*staging);
      return nullopt;
    }

    render_context.free(buffer);
    buffer = *grown;
  }

  staged.upload = PendingUpload{
    .target = buffer,
    .last_access = is_growing ? gir::Access::None : gir::Access::MemoryRead,
    .rests_at = gir::Access::MemoryRead,
    .staging = *staging,
  };

  auto& regions = staged.upload.buffer_regions;
  if (staged.is_full) {
    regions.push_back({.src_offset = 0, .dst_offset = 0, .size = size});
    return staged;
  }

  for (usize i = 0; i < staged_count; i++) {
    const auto index = staged.indices[i];
    // sorted, so neighbors join the copy before them
    if (i > 0 && staged.indices[i - 1] + 1 == index) {
      regions.back().size += element_size;
      continue;
    }

    regions.push_back({
      .src_offset = i * element_size,
      .dst_offset = index * element_size,
      .size = element_size,
    });
  }

  return staged;
}
} // namespace ox
