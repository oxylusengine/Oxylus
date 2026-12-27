#include <array>
#include <gtest/gtest.h>
#include <span>
#include <string_view>
#include <vector>

#include "../GPUTest.hpp"
#include "Asset/Texture.hpp"
#include "Render/GPU/Shared.hpp"

namespace ox {
class RenderContextGPU : public GPUTest {
protected:
  static auto end_frame(gir::Module&& module) -> void {
    auto& context = App::get_rendercontext();
    const auto image = context.acquire_next_image(module);
    module.clear(image, gir::ClearValue::color(0.0f, 0.0f, 0.0f, 1.0f));
    context.end_frame(std::move(module), image);
  }

  static auto readback_buffer(u64 size) -> gir::Buffer {
    const auto buffer = App::get_rendercontext().allocator().allocate_buffer({
      .size = size,
      .usage = gir::BufferUsage::TransferDst | gir::BufferUsage::Storage,
      .location = gir::MemoryLocation::GpuToCpu,
      .name = "test readback",
    });
    EXPECT_TRUE(buffer);
    return buffer.value_or(gir::Buffer{});
  }

  template <typename T>
  static auto read(const gir::Buffer& buffer) -> T {
    auto value = T{};
    EXPECT_TRUE(buffer.read(0, std::span(reinterpret_cast<u8*>(&value), sizeof(T))));
    return value;
  }
};

TEST_F(RenderContextGPU, EveryPipelineOfTheShaderPacksIsCreated) {
  auto& context = App::get_rendercontext();
  for (const auto* name : {"engine.oxpack", "editor.oxpack"}) {
    const auto pack = shader_pack(name);
    ASSERT_TRUE(pack) << name << " was not built next to the test";

    auto created = 0_u32;
    for (const auto& entry : pack->entries) {
      if (const auto* pipeline = std::get_if<ShaderPipelineData>(&entry.data)) {
        SCOPED_TRACE(pipeline->module_name);
        EXPECT_TRUE(context.create_pipeline(*pipeline));
        // the ones this device can't run are skipped
        created += context.pipeline(pipeline->module_name) != gir::PipelineId::Invalid;
      }
    }

    EXPECT_GT(created, 0u) << name;
  }
}

TEST_F(RenderContextGPU, RecordsAnEnginePassEveryFrame) {
  auto& context = App::get_rendercontext();
  const auto pack = shader_pack("engine.oxpack");
  ASSERT_TRUE(pack);
  for (const auto& entry : pack->entries) {
    const auto* pipeline = std::get_if<ShaderPipelineData>(&entry.data);
    if (pipeline && pipeline->module_name == "particle_build_dispatch_args") {
      ASSERT_TRUE(context.create_pipeline(*pipeline));
    }
  }

  const auto args = readback_buffer(sizeof(GPU::DispatchIndirectCommand));
  // more frames than are in flight, so what they allocate from comes round again
  const auto frame_count = context.num_inflight_frames * 2 + 1;
  for (auto frame = 0_u32; frame < frame_count; frame++) {
    SCOPED_TRACE(frame);
    auto module = context.begin_frame();
    ASSERT_TRUE(module);

    const auto alive_count = frame * 1000 + 1;
    const auto counters_data = std::array{GPU::ParticleCounters{.alive_count = alive_count}};
    const auto uploaded = context.frame_context->frame_allocator()
                            .upload(gir::BufferUsage::Storage, counters_data, "counters");
    ASSERT_TRUE(uploaded) << gir::to_string(uploaded.error());

    const auto counters = module->import_buffer(*uploaded, gir::Access::HostWrite);
    const auto simulate_args = module->import_buffer(args, gir::Access::None);
    module->begin_compute({{counters, gir::Access::ComputeRead}, {simulate_args, gir::Access::ComputeRW}})
      .with_name("build dispatch args")
      .bind_compute_pipeline(context.pipeline("particle_build_dispatch_args"))
      .bind_buffer(0, 0, counters)
      .bind_buffer(0, 1, simulate_args)
      .dispatch(1)
      .end_compute();
    context.leave_at(simulate_args, gir::Access::HostRead);
    end_frame(std::move(*module));
    context.wait_idle();

    const auto result = read<GPU::DispatchIndirectCommand>(args);
    EXPECT_EQ(result.x, (alive_count + GPU::PARTICLE_SIMULATE_GROUP - 1) / GPU::PARTICLE_SIMULATE_GROUP);
    EXPECT_EQ(result.y, 1u);
    EXPECT_EQ(result.z, 1u);
  }

  EXPECT_EQ(context.last_dropped_frame, 0u);
  EXPECT_EQ(context.frame_context->stats().record_errors, 0u);
  context.free(args);
}

TEST_F(RenderContextGPU, AFrameReadsWhatWasQueuedWhileItRecorded) {
  auto& context = App::get_rendercontext();
  const auto readback = readback_buffer(4);

  auto module = context.begin_frame();
  ASSERT_TRUE(module);

  auto texture = Texture::create({
    .format = gir::Format::RGBA8Unorm,
    .extent = {1, 1, 1},
    .usage = gir::ImageUsage::Sampled | gir::ImageUsage::TransferSrc,
  });
  const auto pixel = std::array<u8, 4>{10, 20, 30, 40};
  texture.upload(pixel, gir::Access::FragmentSampled);

  const auto image = module->import_image(texture.image, texture.access);
  const auto copy = module->import_buffer(readback, gir::Access::None);
  module->copy_image_to_buffer(image, copy);
  context.leave_at(copy, gir::Access::HostRead);
  context.leave_at(image, texture.access);
  end_frame(std::move(*module));
  context.wait_idle();

  EXPECT_EQ((read<std::array<u8, 4>>(readback)), pixel);
  context.free(readback);
}

// the second upload expects its target the way the first one leaves it
TEST_F(RenderContextGPU, OneTargetTakesSeveralUploadsAtOnce) {
  auto& context = App::get_rendercontext();
  const auto readback = readback_buffer(4);

  auto module = context.begin_frame();
  ASSERT_TRUE(module);

  auto texture = Texture::create({
    .format = gir::Format::RGBA8Unorm,
    .extent = {1, 1, 1},
    .usage = gir::ImageUsage::Sampled | gir::ImageUsage::TransferSrc | gir::ImageUsage::TransferDst,
  });
  texture.clear(gir::ClearValue::color(1.0f, 1.0f, 1.0f, 1.0f), gir::Access::FragmentSampled);
  const auto pixel = std::array<u8, 4>{10, 20, 30, 40};
  texture.upload(pixel, gir::Access::FragmentSampled);

  const auto image = module->import_image(texture.image, texture.access);
  const auto copy = module->import_buffer(readback, gir::Access::None);
  module->copy_image_to_buffer(image, copy);
  context.leave_at(copy, gir::Access::HostRead);
  context.leave_at(image, texture.access);
  end_frame(std::move(*module));
  context.wait_idle();

  EXPECT_EQ((read<std::array<u8, 4>>(readback)), pixel);
  context.free(readback);
}

TEST_F(RenderContextGPU, WorkOfItsOwnRunsWhileAFrameRecords) {
  auto& context = App::get_rendercontext();
  const auto readback = readback_buffer(4);

  auto frame = context.begin_frame();
  ASSERT_TRUE(frame);

  auto upload = context.begin_upload();
  ASSERT_TRUE(upload);
  const auto image = upload->transient_image({
    .extent = {1, 1, 1},
    .format = gir::Format::RGBA8Unorm,
    .usage = gir::ImageUsage::TransferSrc | gir::ImageUsage::TransferDst,
    .name = "cleared",
  });
  upload->clear(image, gir::ClearValue::color(1.0f, 0.0f, 0.0f, 1.0f));
  const auto copy = upload->import_buffer(readback, gir::Access::None);
  upload->copy_image_to_buffer(image, copy).export_to(copy, gir::Access::HostRead);
  ASSERT_TRUE(context.end_upload(std::move(*upload)));
  EXPECT_EQ((read<std::array<u8, 4>>(readback)), (std::array<u8, 4>{255, 0, 0, 255}));

  end_frame(std::move(*frame));
  context.free(readback);
}
} // namespace ox
