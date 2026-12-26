#pragma once

#include <expected>
#include <gir/types.hpp>
#include <string_view>

#include "Core/Option.hpp"
#include "Render/Fwd.hpp"

namespace ox {
// memory the CPU can read, which the frame being recorded copies into
struct FrameReadback {
  enum class State : u8 {
    Pending,
    Done,
    // the frame never ran, a resize can do that
    Dropped,
  };

  gir::Buffer buffer = {};
  // the frame that copies into it, and once that was submitted, the point it is done at
  u64 frame = 0;
  option<gir::SyncPoint> done_at = nullopt;

  static auto create(u64 size, std::string_view name) -> std::expected<FrameReadback, gir::Error>;
  auto destroy(this FrameReadback& self) -> void;

  // for a later frame than the one that copies
  auto poll(this FrameReadback& self) -> State;
};
} // namespace ox
