#pragma once

#include <gir/types.hpp>

#include "Core/Types.hpp"

namespace ox {
// what rays are traced against, with the memory it is in. `RenderContext` makes and frees them
struct AccelerationStructure {
  gir::AccelerationStructure handle = {};
  gir::Buffer buffer = {};
  // what an instance of it points at
  u64 device_address = 0;

  auto is_null(this const AccelerationStructure& self) -> bool { return self.handle.handle == 0; }
};
} // namespace ox
