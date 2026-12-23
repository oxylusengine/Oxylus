#pragma once

#include <gir/gir.hpp>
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
} // namespace ox
