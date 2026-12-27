#include "FrameReadback.hpp"

#include <gir/gir.hpp>

#include "Core/App.hpp"
#include "Render/RenderContext.hpp"

namespace ox {
auto FrameReadback::create(u64 size, std::string_view name) -> std::expected<FrameReadback, gir::Error> {
  ZoneScoped;

  auto& render_context = App::get_rendercontext();
  const auto buffer = render_context.allocator().allocate_buffer({
    .size = size,
    .usage = gir::BufferUsage::TransferDst,
    .location = gir::MemoryLocation::GpuToCpu,
    .name = name,
  });
  if (!buffer) {
    return std::unexpected(buffer.error());
  }

  return FrameReadback{.buffer = *buffer, .frame = render_context.num_frames};
}

auto FrameReadback::destroy(this FrameReadback& self) -> void {
  App::get_rendercontext().free(self.buffer);
  self = {};
}

auto FrameReadback::poll(this FrameReadback& self) -> State {
  auto& render_context = App::get_rendercontext();
  if (self.frame <= render_context.last_dropped_frame) {
    return State::Dropped;
  }

  if (!self.done_at) {
    self.done_at = render_context.frame_context->last_sync_point().value_or(gir::SyncPoint{});
  }

  return render_context.is_reached(*self.done_at) ? State::Done : State::Pending;
}
} // namespace ox
