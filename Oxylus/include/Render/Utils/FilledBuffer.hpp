#pragma once

#include <algorithm>
#include <gir/gir.hpp>
#include <span>
#include <string_view>

namespace ox {
// a transient buffer that starts out as `value`
template <typename T>
auto filled_buffer(gir::Module& module, gir::BufferUsage usage, const T& value, std::string_view name) -> gir::ValueId {
  const auto buffer = module.transient_buffer({
    .size = sizeof(T),
    .usage = usage | gir::BufferUsage::TransferDst,
    .location = gir::MemoryLocation::GpuOnly,
    .name = name,
  });
  module.update_buffer(buffer, gir::bytes_of(value));

  return buffer;
}

// the same for the storage buffer of an array, which has room for one element when that is empty
template <typename T>
auto uploaded_buffer(gir::Module& module, std::span<const T> elements, std::string_view name) -> gir::ValueId {
  const auto buffer = module.transient_buffer({
    .size = std::max<u64>(elements.size(), 1) * sizeof(T),
    .usage = gir::BufferUsage::Storage | gir::BufferUsage::TransferDst,
    .location = gir::MemoryLocation::GpuOnly,
    .name = name,
  });
  if (!elements.empty()) {
    module.update_buffer(buffer, gir::bytes_of(elements));
  }

  return buffer;
}
} // namespace ox
