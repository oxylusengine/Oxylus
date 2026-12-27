#include <algorithm>
#include <gir/gir.hpp>
#include <glm/common.hpp>
#include <gtest/gtest.h>
#include <random>
#include <span>
#include <vector>

#include "../GPUTest.hpp"
#include "Render/Passes/CullGeometry.hpp"

namespace ox {
struct DepthLevel {
  glm::uvec2 size = {};
  std::vector<f32> depths = {};

  // what is past the edge counts as the edge
  auto at(this const DepthLevel& self, glm::ivec2 texel) -> f32 {
    const auto inside = glm::clamp(texel, glm::ivec2(0), glm::ivec2(self.size) - 1);
    return self.depths[static_cast<usize>(inside.y) * self.size.x + inside.x];
  }

  // of every texel from `first` to `last`
  auto furthest(this const DepthLevel& self, glm::ivec2 first, glm::ivec2 last) -> f32 {
    auto depth = 1.0f;
    for (auto y = first.y; y <= last.y; y++) {
      for (auto x = first.x; x <= last.x; x++) {
        depth = std::min(depth, self.at({x, y}));
      }
    }

    return depth;
  }
};

class HiZGPU : public GPUTest {
protected:
  void SetUp() override {
    GPUTest::SetUp();
    if (IsSkipped() || HasFatalFailure()) {
      return;
    }

    const auto pack = shader_pack("engine.oxpack");
    ASSERT_TRUE(pack);
    for (const auto& entry : pack->entries) {
      const auto* pipeline = std::get_if<ShaderPipelineData>(&entry.data);
      if (pipeline && pipeline->module_name == "hiz") {
        ASSERT_TRUE(App::get_rendercontext().create_pipeline(*pipeline));
      }
    }
  }

  static auto allocate(u64 size, gir::BufferUsage usage, gir::MemoryLocation location) -> gir::Buffer {
    const auto buffer = App::get_rendercontext().allocator().allocate_buffer({
      .size = size,
      .usage = usage,
      .location = location,
      .name = "hiz test",
    });
    EXPECT_TRUE(buffer);
    return buffer.value_or(gir::Buffer{});
  }

  static auto build(const DepthLevel& depth) -> std::vector<DepthLevel> {
    auto& context = App::get_rendercontext();
    const auto depth_bytes = std::as_bytes(std::span(depth.depths));
    const auto staging = allocate(depth_bytes.size(), gir::BufferUsage::TransferSrc, gir::MemoryLocation::CpuToGpu);
    EXPECT_TRUE(staging.write(0, std::span(reinterpret_cast<const u8*>(depth_bytes.data()), depth_bytes.size())));

    auto module = context.begin_upload();
    EXPECT_TRUE(module);
    const auto image = module->transient_image({
      .extent = {depth.size.x, depth.size.y, 1},
      .format = gir::Format::R32Float,
      .usage = gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst,
      .name = "depth",
    });
    module->copy_buffer_to_image(module->import_buffer(staging, gir::Access::HostWrite), image);
    const auto hiz = generate_hiz(*module, context, image);

    const auto info = module->image_info(hiz);
    auto levels = std::vector<DepthLevel>(info.mip_levels);
    auto texel_count = 0_sz;
    for (auto level = 0_u32; level < levels.size(); level++) {
      levels[level].size = glm::max(glm::uvec2(info.extent.width, info.extent.height) >> level, 1u);
      levels[level].depths.resize(static_cast<usize>(levels[level].size.x) * levels[level].size.y);
      texel_count += levels[level].depths.size();
    }

    const auto readback = allocate(
      texel_count * sizeof(f32),
      gir::BufferUsage::TransferDst,
      gir::MemoryLocation::GpuToCpu
    );
    const auto copy = module->import_buffer(readback, gir::Access::None);
    auto offset = 0_u64;
    for (auto level = 0_u32; level < levels.size(); level++) {
      module->copy_image_to_buffer_region(
        hiz,
        copy,
        {
          .buffer_offset = offset,
          .image_extent = {levels[level].size.x, levels[level].size.y, 1},
          .mip_level = level,
          .aspect = gir::Aspect::Color,
        }
      );
      offset += levels[level].depths.size() * sizeof(f32);
    }
    module->export_to(copy, gir::Access::HostRead);
    EXPECT_TRUE(context.end_upload(std::move(*module)));

    offset = 0;
    for (auto& level : levels) {
      const auto bytes = std::as_writable_bytes(std::span(level.depths));
      EXPECT_TRUE(readback.read(offset, std::span(reinterpret_cast<u8*>(bytes.data()), bytes.size())));
      offset += bytes.size();
    }

    context.free(staging);
    context.free(readback);
    return levels;
  }
};

TEST_F(HiZGPU, EveryTexelIsTheFurthestDepthOfWhatItCovers) {
  auto random = std::mt19937(7);
  auto distribution = std::uniform_real_distribution(0.0f, 1.0f);
  // smaller than a group, not a power of two, more than 7 levels, and so wide that the rows run out long before the
  // columns do
  for (const auto size : {
         glm::uvec2(1, 1),
         glm::uvec2(3, 2),
         glm::uvec2(64, 64),
         glm::uvec2(65, 33),
         glm::uvec2(150, 90),
         glm::uvec2(1000, 700),
         glm::uvec2(1920, 1080),
         glm::uvec2(4000, 16),
         glm::uvec2(40, 2100),
       }) {
    SCOPED_TRACE(fmt::format("{}x{}", size.x, size.y));
    auto depth = DepthLevel{.size = size, .depths = std::vector<f32>(static_cast<usize>(size.x) * size.y)};
    std::ranges::generate(depth.depths, [&]() -> f32 { return distribution(random); });

    const auto levels = build(depth);
    ASSERT_EQ(levels.back().size, glm::uvec2(1));
    EXPECT_EQ(levels.back().depths[0], std::ranges::min(depth.depths));

    // a pixel belongs to the texel its center is in. A texel may take in a neighbor of its own pixels, which only makes
    // it further away, but nothing past that
    const auto& first = levels.front();
    auto wrong_count = 0;
    for (auto y = 0_u32; y < first.size.y; y++) {
      for (auto x = 0_u32; x < first.size.x; x++) {
        const auto texel = glm::dvec2(x, y);
        const auto scale = glm::dvec2(size) / glm::dvec2(first.size);
        const auto own_begin = glm::ivec2(glm::ceil(texel * scale - 0.5));
        const auto own_end = glm::ivec2(glm::ceil((texel + 1.0) * scale - 0.5)) - 1;
        const auto tap = glm::ivec2(glm::floor((texel + 0.5) * scale - 0.5));
        const auto value = first.at({x, y});
        wrong_count += value > depth.furthest(own_begin, own_end) || value < depth.furthest(tap, tap + 1);
      }
    }
    EXPECT_EQ(wrong_count, 0) << "in the first level";

    for (auto level = 1_sz; level < levels.size(); level++) {
      const auto& above = levels[level - 1];
      const auto& current = levels[level];
      wrong_count = 0;
      for (auto y = 0_u32; y < current.size.y; y++) {
        for (auto x = 0_u32; x < current.size.x; x++) {
          const auto corner = glm::ivec2(x, y) * 2;
          wrong_count += current.at({x, y}) != above.furthest(corner, corner + 1);
        }
      }
      EXPECT_EQ(wrong_count, 0) << "in level " << level;
    }
  }
}
} // namespace ox
