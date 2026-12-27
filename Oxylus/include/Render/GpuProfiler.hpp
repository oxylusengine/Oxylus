#pragma once

#include <ankerl/svector.h>
#include <string_view>
#include <vulkan/vulkan_core.h>

#include "Core/Types.hpp"

namespace gir::vulkan {
struct Profiler;
struct Queue;
} // namespace gir::vulkan

namespace vkb {
struct DispatchTable;
}

namespace ox {
struct GpuPass {
  // the profiler's when the pass was recorded
  u64 frame = 0;
  // the one that was told of the pass, a later one wouldn't know what the times are of
  u64 connection = 0;
  // when it begins, the next one is when it ends
  u32 query = 0;
  // a frame can be dropped after its passes were recorded, and then they never run
  bool is_submitted = false;
};

// what Tracy shows of one queue
struct GpuTimeline {
  VkQueue queue = VK_NULL_HANDLE;
  VkQueryPool pool = VK_NULL_HANDLE;
  u8 context = 0;
  bool is_in_pass = false;
  u64 num_passes = 0;
  i64 last_time = 0;
  // of the frame that is being recorded
  ankerl::svector<GpuPass, 64> recorded = {};
  // waiting for their times, oldest first
  ankerl::svector<GpuPass, 64> pending = {};
};

// shows in Tracy how long gir's passes take on the GPU. Only builds with `--profile=y` have it
struct GpuProfiler {
  const vkb::DispatchTable* table = nullptr;
  // nanoseconds per tick
  f32 timestamp_period = 1.0f;
  u64 frame = 0;
  ankerl::svector<GpuTimeline, 2> timelines = {};

  GpuProfiler(const vkb::DispatchTable& table_, f32 timestamp_period_);
  // the GPU has to be done with everything
  ~GpuProfiler();
  GpuProfiler(const GpuProfiler&) = delete;
  auto operator=(const GpuProfiler&) -> GpuProfiler& = delete;

  // passes on queues that weren't added are left out. Needs VK_EXT_calibrated_timestamps
  auto add_queue(this GpuProfiler& self, const gir::vulkan::Queue& queue, std::string_view name) -> void;
  // for gir to call while it records, valid for as long as this is
  auto hooks(this GpuProfiler& self) -> gir::vulkan::Profiler;
  // tells Tracy the times that are in. Once a frame, after waiting for the oldest one in flight
  auto collect(this GpuProfiler& self, u32 num_inflight_frames) -> void;
};
} // namespace ox
