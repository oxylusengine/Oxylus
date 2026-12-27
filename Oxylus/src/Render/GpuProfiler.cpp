#include "Render/GpuProfiler.hpp"

// gir only takes a profiler and tracy only has one in these builds
#if defined(TRACY_ENABLE)

  #include <VkBootstrap.h>
  #include <algorithm>
  #include <array>
  #include <gir/vulkan.hpp>
  #include <tracy/Tracy.hpp>
  #include <tracy/TracyC.h>

  #include "Utils/Log.hpp"

namespace ox {
constexpr static auto QUERIES_PER_PASS = 2_u32;
constexpr static auto MAX_PENDING_PASSES = 4096_u32;

static auto find_timeline(GpuProfiler& profiler, VkQueue queue) -> GpuTimeline* {
  const auto found = std::ranges::find(profiler.timelines, queue, &GpuTimeline::queue);
  return found != profiler.timelines.end() ? &*found : nullptr;
}

static auto device_time(const GpuProfiler& profiler) -> i64 {
  const auto info = VkCalibratedTimestampInfoEXT{
    .sType = VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT,
    .pNext = nullptr,
    .timeDomain = VK_TIME_DOMAIN_DEVICE_EXT,
  };
  auto time = 0_u64;
  auto deviation = 0_u64;
  profiler.table->getCalibratedTimestampsEXT(1, &info, &time, &deviation);
  return static_cast<i64>(time);
}

// the time at which everything recorded before it is done
static auto write_timestamp(
  const GpuProfiler& profiler, const GpuTimeline& timeline, VkCommandBuffer commands, u32 query
) -> void {
  profiler.table->cmdWriteTimestamp(commands, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timeline.pool, query);
}

static auto end_zone(GpuTimeline& timeline) -> void {
  timeline.is_in_pass = false;
  const auto& pass = timeline.recorded.back();
  if (tracy::GetProfiler().ConnectionId() == pass.connection) {
    ___tracy_emit_gpu_zone_end_serial({
      .queryId = static_cast<u16>(pass.query + 1),
      .context = timeline.context,
    });
  }
}

static auto on_begin_pass(void* user, VkQueue queue, VkCommandBuffer commands, const c8* name) -> void {
  auto& profiler = *static_cast<GpuProfiler*>(user);
  auto* timeline = find_timeline(profiler, queue);
  if (!timeline || !tracy::GetProfiler().IsConnected()) {
    return;
  }

  // the queries are a ring, and this would take the ones of a pass that is still waiting
  if (timeline->recorded.size() + timeline->pending.size() >= MAX_PENDING_PASSES) {
    return;
  }

  const auto& pass = timeline->recorded.emplace_back(
    GpuPass{
      .frame = profiler.frame,
      .connection = tracy::GetProfiler().ConnectionId(),
      .query = static_cast<u32>(timeline->num_passes % MAX_PENDING_PASSES) * QUERIES_PER_PASS,
    }
  );
  timeline->num_passes += 1;
  timeline->is_in_pass = true;
  write_timestamp(profiler, *timeline, commands, pass.query);

  constexpr auto file = std::string_view(__FILE__);
  constexpr auto function = std::string_view("gir pass");
  // tracy frees the location
  ___tracy_emit_gpu_zone_begin_alloc_serial({
    .srcloc = ___tracy_alloc_srcloc_name(
      __LINE__,
      file.data(),
      file.size(),
      function.data(),
      function.size(),
      name,
      std::string_view(name).size(),
      0
    ),
    .queryId = static_cast<u16>(pass.query),
    .context = timeline->context,
  });
}

static auto on_end_pass(void* user, VkQueue queue, VkCommandBuffer commands) -> void {
  auto& profiler = *static_cast<GpuProfiler*>(user);
  auto* timeline = find_timeline(profiler, queue);
  if (!timeline || !timeline->is_in_pass) {
    return;
  }

  write_timestamp(profiler, *timeline, commands, timeline->recorded.back().query + 1);
  end_zone(*timeline);
}

static auto on_end_frame(void* user, bool is_submitted) -> void {
  auto& profiler = *static_cast<GpuProfiler*>(user);
  for (auto& timeline : profiler.timelines) {
    // the frame failed inside of a pass
    if (timeline.is_in_pass) {
      end_zone(timeline);
    }

    for (auto& pass : timeline.recorded) {
      pass.is_submitted = is_submitted;
      timeline.pending.push_back(pass);
    }
    timeline.recorded.clear();
  }
}

GpuProfiler::GpuProfiler(const vkb::DispatchTable& table_, f32 timestamp_period_)
    : table(&table_),
      timestamp_period(timestamp_period_) {}

GpuProfiler::~GpuProfiler() {
  for (const auto& timeline : timelines) {
    table->destroyQueryPool(timeline.pool, nullptr);
  }
}

auto GpuProfiler::add_queue(this GpuProfiler& self, const gir::vulkan::Queue& queue, std::string_view name) -> void {
  ZoneScoped;

  const auto pool_info = VkQueryPoolCreateInfo{
    .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
    .pNext = nullptr,
    .flags = 0,
    .queryType = VK_QUERY_TYPE_TIMESTAMP,
    .queryCount = MAX_PENDING_PASSES * QUERIES_PER_PASS,
    .pipelineStatistics = 0,
  };
  auto timeline = GpuTimeline{
    .queue = queue.queue,
    .context = static_cast<u8>(tracy::NextGpuContextId()),
    .last_time = device_time(self),
  };
  if (self.table->createQueryPool(&pool_info, nullptr, &timeline.pool) != VK_SUCCESS) {
    OX_LOG_ERROR("failed to create a query pool, Tracy won't show passes of the {} queue", name);
    return;
  }
  self.table->resetQueryPool(timeline.pool, 0, pool_info.queryCount);

  ___tracy_emit_gpu_new_context_serial({
    .gpuTime = timeline.last_time,
    .period = self.timestamp_period,
    .context = timeline.context,
    .flags = 0,
    .type = static_cast<u8>(tracy::GpuContextType::Vulkan),
  });
  ___tracy_emit_gpu_context_name_serial({
    .context = timeline.context,
    .name = name.data(),
    .len = static_cast<u16>(name.size()),
  });
  self.timelines.push_back(std::move(timeline));
}

auto GpuProfiler::hooks(this GpuProfiler& self) -> gir::vulkan::Profiler {
  return {
    .user = &self,
    .begin_pass = on_begin_pass,
    .end_pass = on_end_pass,
    .end_frame = on_end_frame,
  };
}

auto GpuProfiler::collect(this GpuProfiler& self, u32 num_inflight_frames) -> void {
  ZoneScoped;

  self.frame += 1;
  for (auto& timeline : self.timelines) {
    if (timeline.pending.empty()) {
      continue;
    }

    // the clocks of the GPU and the CPU drift apart
    ___tracy_emit_gpu_time_sync_serial({.gpuTime = device_time(self), .context = timeline.context});

    auto num_done = 0_sz;
    for (const auto& pass : timeline.pending) {
      // what is submitted between two frames is only done along with the later one
      if (pass.frame + num_inflight_frames >= self.frame) {
        break;
      }

      auto times = std::array{timeline.last_time, timeline.last_time};
      if (pass.is_submitted) {
        const auto result = self.table->getQueryPoolResults(
          timeline.pool,
          pass.query,
          QUERIES_PER_PASS,
          sizeof(times),
          times.data(),
          sizeof(i64),
          VK_QUERY_RESULT_64_BIT
        );
        if (result != VK_SUCCESS) {
          break;
        }
        self.table->resetQueryPool(timeline.pool, pass.query, QUERIES_PER_PASS);
        timeline.last_time = times.back();
      }

      if (tracy::GetProfiler().ConnectionId() == pass.connection) {
        for (auto i = 0_u32; i < QUERIES_PER_PASS; i++) {
          ___tracy_emit_gpu_time_serial({
            .gpuTime = times[i],
            .queryId = static_cast<u16>(pass.query + i),
            .context = timeline.context,
          });
        }
      }
      num_done += 1;
    }
    timeline.pending.erase(timeline.pending.begin(), timeline.pending.begin() + num_done);
  }
}
} // namespace ox

#endif
