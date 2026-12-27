#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <gir/gir.hpp>
#include <glm/gtc/quaternion.hpp>
#include <gtest/gtest.h>
#include <memory>
#include <tuple>
#include <vector>

#include "../GPUTest.hpp"
#include "Animation/AnimationClip.hpp"
#include "Animation/BoneTransform.hpp"
#include "Animation/Skeleton.hpp"
#include "Asset/AssetFile.hpp"
#include "Asset/AssetManager.hpp"
#include "Asset/Material.hpp"
#include "Asset/MeshBuilder.hpp"
#include "Asset/ParticleSystem.hpp"
#include "Audio/AudioEngine.hpp"
#include "Core/Input.hpp"
#include "Core/VFS.hpp"
#include "Physics/Physics.hpp"
#include "Render/Passes/AccelerationStructures.hpp"
#include "Render/Renderer.hpp"
#include "Render/RendererInstance.hpp"
#include "Scene/Components.hpp"
#include "Scene/Scene.hpp"
#include "Scene/Terrain.hpp"

namespace ox {
using Pixel = std::array<u8, 4>;

constexpr static auto SIZE = 64_u32;
constexpr static auto BLACK = Pixel{0, 0, 0, 255};
constexpr static auto RED = Pixel{255, 0, 0, 255};
constexpr static auto GREEN = Pixel{0, 255, 0, 255};
constexpr static auto BLUE = Pixel{0, 0, 255, 255};
constexpr static auto OPAQUE_RED = glm::vec4(1.0f, 0.0f, 0.0f, 1.0f);
constexpr static auto OPAQUE_BLUE = glm::vec4(0.0f, 0.0f, 1.0f, 1.0f);

struct Frame {
  std::vector<Pixel> pixels = std::vector<Pixel>(SIZE * SIZE);

  auto at(this const Frame& self, u32 x, u32 y) -> Pixel { return self.pixels[y * SIZE + x]; }

  auto count(this const Frame& self, Pixel pixel) -> i64 { return std::ranges::count(self.pixels, pixel); }
};

// a scene seen through a camera at the origin that looks down -z, read back after every frame
class SceneRenderGPU : public GPUTest {
protected:
  std::unique_ptr<Scene> scene = nullptr;
  flecs::entity camera = {};
  gir::Buffer readback = {};

  void SetUp() override {
    GPUTest::SetUp();
    if (IsSkipped() || HasFatalFailure()) {
      return;
    }

    auto error = std::error_code{};
    App::get_vfs().mount_dir(
      VFS::APP_DIR,
      std::filesystem::canonical("/proc/self/exe", error).parent_path() / "Assets"
    );
    app->with<AudioEngine>().with<AssetManager>().with<Physics>().with<Input>().with<Renderer>();
    ASSERT_TRUE(App::mod<AssetManager>().init().has_value());
    ASSERT_TRUE(App::mod<Physics>().init().has_value());
    ASSERT_TRUE(App::mod<Renderer>().init().has_value());

    const auto buffer = App::get_rendercontext().allocator().allocate_buffer({
      .size = SIZE * SIZE * sizeof(Pixel),
      .usage = gir::BufferUsage::TransferDst,
      .location = gir::MemoryLocation::GpuToCpu,
      .name = "scene readback",
    });
    ASSERT_TRUE(buffer);
    readback = *buffer;

    scene = std::make_unique<Scene>("drawn");
    camera = scene->create_entity("camera");
    camera.set<TransformComponent>({}).set<CameraComponent>({.fov = 90.0f});
    // every pixel should only depend on what is in the scene
    scene->renderer_cvar.cvar_upscaler_backend.set(0);
    // plain colors, for the tests that are about what is where
    scene->renderer_cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::Albedo));
    scene->runtime_start();
  }

  void TearDown() override {
    if (scene) {
      auto& context = App::get_rendercontext();
      context.wait_idle();
      EXPECT_EQ(context.last_dropped_frame, 0u);
      EXPECT_EQ(context.frame_context->stats().record_errors, 0u);
      EXPECT_EQ(context.upload_context->stats().record_errors, 0u);

      scene->runtime_stop();
      scene.reset();
      context.free(readback);
      std::ignore = App::mod<Renderer>().deinit();
      std::ignore = App::mod<Physics>().deinit();
      std::ignore = App::mod<AssetManager>().deinit();
    }

    GPUTest::TearDown();
  }

  static auto create_material(const Material& surface) -> AssetHandle<Material> {
    auto& asset_man = App::mod<AssetManager>();
    const auto material = asset_man.create_asset(AssetType::Material);
    EXPECT_TRUE(asset_man.load_asset(material, surface));

    // takes over the reference the load took
    auto handle = AssetHandle<Material>();
    handle.take_over(material);

    return handle;
  }

  // a square that faces the camera, `half_size` from its middle to an edge
  auto add_square(std::string_view name, glm::vec3 position, f32 half_size, glm::vec3 color) -> flecs::entity {
    return add_square(name, position, half_size, Material{.albedo_color = glm::vec4(color, 1.0f)});
  }

  auto add_square(std::string_view name, glm::vec3 position, f32 half_size, const Material& surface) -> flecs::entity {
    auto material = create_material(surface);
    auto model = create_square_model(half_size, material.uuid());

    auto entity = scene->create_entity(std::string(name));
    entity.set<TransformComponent>({.position = position});
    entity.set<MeshComponent>({
      .model_uuid = std::move(model),
      .mesh_index = 0,
      .material_uuid = std::move(material),
    });

    return entity;
  }

  static auto create_square_model(f32 half_size, const UUID& material) -> AssetHandle<Model> {
    const auto positions = std::array{
      glm::vec3(-half_size, -half_size, 0.0f),
      glm::vec3(half_size, -half_size, 0.0f),
      glm::vec3(half_size, half_size, 0.0f),
      glm::vec3(-half_size, half_size, 0.0f),
    };
    const auto normals = std::array{
      glm::vec3(0.0f, 0.0f, 1.0f),
      glm::vec3(0.0f, 0.0f, 1.0f),
      glm::vec3(0.0f, 0.0f, 1.0f),
      glm::vec3(0.0f, 0.0f, 1.0f),
    };
    const auto texcoords = std::array{
      glm::vec2(0.0f, 1.0f),
      glm::vec2(1.0f, 1.0f),
      glm::vec2(1.0f, 0.0f),
      glm::vec2(0.0f, 0.0f),
    };
    const auto indices = std::array{0_u32, 1_u32, 2_u32, 0_u32, 2_u32, 3_u32};
    auto data = build_runtime_model(
      std::array{RuntimeMeshSource{
        .positions = positions,
        .normals = normals,
        .texcoords = texcoords,
        .indices = indices,
        .material = material,
      }}
    );
    EXPECT_TRUE(data.has_value());

    // `create_model` needs a window of the app's own
    auto& asset_man = App::mod<AssetManager>();
    const auto model = asset_man.create_asset(AssetType::Model);
    EXPECT_TRUE(asset_man.load_asset(model, std::move(*data)));

    auto handle = AssetHandle<Model>();
    handle.take_over(model);

    return handle;
  }

  static auto create_target(gir::Module& module) -> gir::ValueId {
    return module.transient_image({
      .extent = {SIZE, SIZE, 1},
      .format = gir::Format::RGBA8Srgb,
      .usage = gir::ImageUsage::ColorAttachment | gir::ImageUsage::TransferSrc | gir::ImageUsage::TransferDst,
      .name = "scene target",
    });
  }

  auto read_frame() -> Frame {
    auto frame = Frame{};
    EXPECT_TRUE(readback.read(0, std::span(reinterpret_cast<u8*>(frame.pixels.data()), SIZE * SIZE * sizeof(Pixel))));

    return frame;
  }

  // the clock of the app stands still in a test
  auto draw_frame(const Timestep& step = App::get_timestep()) -> Frame {
    submit_frame(step, true);
    App::get_rendercontext().wait_idle();

    return read_frame();
  }

  // without waiting for it, so a frame that isn't read back can overlap the ones around it
  auto submit_frame(const Timestep& step, bool is_read_back) -> void {
    auto& context = App::get_rendercontext();
    App::mod<AssetManager>().commit();
    scene->runtime_update(step);

    auto module = context.begin_frame();
    EXPECT_TRUE(module);
    const auto target = create_target(*module);
    const auto size = glm::ivec2(SIZE);
    scene->render(*module, target, {}, size, size, true);

    if (is_read_back) {
      const auto copy = module->import_buffer(readback, gir::Access::None);
      module->copy_image_to_buffer(target, copy);
      context.leave_at(copy, gir::Access::HostRead);
    }
    const auto swapchain_image = context.acquire_next_image(*module);
    module->clear(swapchain_image, gir::ClearValue::color(0.0f, 0.0f, 0.0f, 1.0f));
    context.end_frame(std::move(*module), swapchain_image);
  }

  // how thumbnails are made, next to the frame instead of in it
  auto draw_upload(const Timestep& step = App::get_timestep()) -> Frame {
    auto& context = App::get_rendercontext();
    App::mod<AssetManager>().commit();
    scene->runtime_update(step);
    scene->prepare_render();

    auto module = context.begin_upload();
    EXPECT_TRUE(module);
    const auto target = create_target(*module);
    scene->get_renderer_instance()->render(*module, target, {}, glm::ivec2(SIZE));
    const auto copy = module->import_buffer(readback, gir::Access::None);
    module->copy_image_to_buffer(target, copy).export_to(copy, gir::Access::HostRead);
    EXPECT_TRUE(context.end_upload(std::move(*module)));

    return read_frame();
  }
};

TEST_F(SceneRenderGPU, ShowsTheNearestMeshOfEveryPixel) {
  // the near one is added first, so draw order alone would put the far one over it
  add_square("near", {0.0f, 0.0f, -5.0f}, 1.5f, {0.0f, 1.0f, 0.0f});
  add_square("far", {0.0f, 0.0f, -10.0f}, 7.0f, {1.0f, 0.0f, 0.0f});

  const auto frame = draw_frame();
  EXPECT_EQ(frame.at(32, 32), GREEN);
  EXPECT_EQ(frame.at(32, 14), RED);
  EXPECT_EQ(frame.at(14, 32), RED);
  EXPECT_EQ(frame.at(2, 2), BLACK);
}

TEST_F(SceneRenderGPU, FollowsWhatMovesTurnsAndLeaves) {
  auto square = add_square("square", {0.0f, 0.0f, -5.0f}, 1.5f, {1.0f, 0.0f, 0.0f});
  EXPECT_EQ(draw_frame().at(32, 32), RED);

  // up and to the right of the camera, which is up and to the right on screen
  square.set<TransformComponent>({.position = {3.0f, 3.0f, -5.0f}});
  auto frame = draw_frame();
  EXPECT_EQ(frame.at(32, 32), BLACK);
  EXPECT_EQ(frame.at(51, 12), RED);

  // its back is culled
  square.set<TransformComponent>({
    .position = {0.0f, 0.0f, -5.0f},
    .rotation = glm::angleAxis(glm::pi<f32>(), glm::vec3(0.0f, 1.0f, 0.0f)),
  });
  EXPECT_EQ(draw_frame().at(32, 32), BLACK);

  square.set<TransformComponent>({.position = {0.0f, 0.0f, -5.0f}});
  EXPECT_EQ(draw_frame().at(32, 32), RED);

  square.destruct();
  EXPECT_EQ(draw_frame().at(32, 32), BLACK);
}

// every frame appends to buffers that sometimes have the room and sometimes have to grow
TEST_F(SceneRenderGPU, KeepsWhatItHadAsTheSceneGrows) {
  constexpr auto CELLS = 8_u32;
  constexpr auto CELL_PIXELS = SIZE / CELLS;
  for (auto added = 0_u32; added < CELLS * CELLS; added++) {
    // a cell is 1 unit at a distance of 4, where the view is 8 units across
    const auto cell = glm::vec2(added % CELLS, added / CELLS);
    const auto position = glm::vec3(cell.x - 3.5f, 3.5f - cell.y, -4.0f);
    const auto is_red = added % 3 == 0;
    add_square(
      fmt::format("square {}", added),
      position,
      0.4f,
      is_red ? glm::vec3(1.0f, 0.0f, 0.0f) : glm::vec3(0.0f, 1.0f, 0.0f)
    );

    const auto frame = draw_frame();
    for (auto index = 0_u32; index < CELLS * CELLS; index++) {
      const auto pixel = frame.at(
        index % CELLS * CELL_PIXELS + CELL_PIXELS / 2,
        index / CELLS * CELL_PIXELS + CELL_PIXELS / 2
      );
      const auto expected = index > added ? BLACK : index % 3 == 0 ? RED : GREEN;
      ASSERT_EQ(pixel, expected) << "square " << index << " after adding " << added;
    }
  }
}

TEST_F(SceneRenderGPU, AFrozenCullingFrustumStaysBehind) {
  add_square("ahead", {0.0f, 0.0f, -5.0f}, 1.5f, {1.0f, 0.0f, 0.0f});
  add_square("aside", {20.0f, 0.0f, -5.0f}, 1.5f, {0.0f, 1.0f, 0.0f});
  EXPECT_EQ(draw_frame().at(32, 32), RED);

  // looking at what the frozen frustum doesn't reach
  scene->renderer_cvar.cvar_freeze_culling_frustum.set(1);
  camera.set<TransformComponent>({.position = {20.0f, 0.0f, 0.0f}});
  EXPECT_EQ(draw_frame().at(32, 32), BLACK);

  scene->renderer_cvar.cvar_freeze_culling_frustum.set(0);
  EXPECT_EQ(draw_frame().at(32, 32), GREEN);
}

TEST_F(SceneRenderGPU, ShowsTheFrozenCullingFrustum) {
  auto& cvar = scene->renderer_cvar;
  camera.set<CameraComponent>({.fov = 90.0f, .far_clip = 20.0f, .near_clip = 1.0f});
  draw_frame();

  // from behind it, the far plane is 40 units wide where the view is 80
  cvar.cvar_freeze_culling_frustum.set(1);
  camera.set<TransformComponent>({.position = {0.0f, 0.0f, 20.0f}});
  camera.set<CameraComponent>({.fov = 90.0f});
  const auto frame = draw_frame();
  EXPECT_EQ(frame.at(32, 32), BLACK);
  EXPECT_GT(frame.count(GREEN), 100);
  for (auto x = 18_u32; x < 46; x++) {
    EXPECT_TRUE(frame.at(x, 15) == GREEN || frame.at(x, 16) == GREEN) << "column " << x;
  }

  cvar.cvar_draw_camera_frustum.set(0);
  EXPECT_EQ(draw_frame().count(BLACK), SIZE * SIZE);
}

TEST_F(SceneRenderGPU, WhatIsHiddenIsNotDrawn) {
  auto& cvar = scene->renderer_cvar;
  cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::Overdraw));
  auto front = add_square("front", {0.0f, 0.0f, -5.0f}, 4.0f, {0.0f, 1.0f, 0.0f});
  draw_frame();
  const auto drawn_once = draw_frame().at(32, 32);
  front.destruct();

  // from back to front, so every one of them passes the depth test when all are drawn
  for (auto i = 0; i < 8; i++) {
    add_square(fmt::format("hidden {}", i), {0.0f, 0.0f, -20.0f + static_cast<f32>(i)}, 1.0f, {1.0f, 0.0f, 0.0f});
  }
  front = add_square("front", {0.0f, 0.0f, -5.0f}, 4.0f, {0.0f, 1.0f, 0.0f});

  cvar.cvar_culling_occlusion.set(0);
  EXPECT_NE(draw_frame().at(32, 32), drawn_once);

  // the first frame has no depth to test against and the second still draws what the first saw
  cvar.cvar_culling_occlusion.set(1);
  draw_frame();
  draw_frame();
  EXPECT_EQ(draw_frame().at(32, 32), drawn_once);

  // the frame that uncovers them already shows them
  cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::Albedo));
  EXPECT_EQ(draw_frame().at(32, 32), GREEN);
  front.set<TransformComponent>({.position = {20.0f, 0.0f, -5.0f}});
  EXPECT_EQ(draw_frame().at(32, 32), RED);
}

// what the camera sees says nothing about what is hidden from where the frustum stayed
TEST_F(SceneRenderGPU, AFrozenCullingFrustumTestsNoOcclusion) {
  add_square("near", {6.0f, 0.0f, -5.0f}, 1.5f, {0.0f, 1.0f, 0.0f});
  add_square("far", {0.0f, 0.0f, -20.0f}, 3.0f, {1.0f, 0.0f, 0.0f});
  EXPECT_EQ(draw_frame().at(32, 32), RED);

  // the near one is now where the far one was on screen, and next to it
  scene->renderer_cvar.cvar_freeze_culling_frustum.set(1);
  camera.set<TransformComponent>({.position = {6.0f, 0.0f, 0.0f}});
  for (auto i = 0; i < 4; i++) {
    const auto frame = draw_frame();
    EXPECT_EQ(frame.at(32, 32), GREEN);
    EXPECT_EQ(frame.at(20, 32), RED);
  }
}

// squares that pass in front of each other with gaps down to less than a pixel, seen by a camera that moves too
TEST_F(SceneRenderGPU, OcclusionCullingNeverShows) {
  constexpr auto SQUARE_COUNT = 150;
  constexpr auto FRAME_COUNT = 40;

  auto& cvar = scene->renderer_cvar;
  cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::MeshInstances));
  auto squares = std::vector<flecs::entity>();
  for (auto i = 0; i < SQUARE_COUNT; i++) {
    const auto half_size = 0.1f + 0.35f * static_cast<f32>(i % 7);
    squares.push_back(add_square(fmt::format("square {}", i), {}, half_size, {1.0f, 0.0f, 0.0f}));
  }

  const auto run = [&](bool is_culling) -> std::vector<Frame> {
    cvar.cvar_culling_occlusion.set(is_culling ? 1 : 0);
    auto frames = std::vector<Frame>();
    for (auto frame = 0; frame < FRAME_COUNT; frame++) {
      const auto time = static_cast<f32>(frame);
      for (auto i = 0; i < SQUARE_COUNT; i++) {
        const auto seed = static_cast<f32>(i);
        squares[i].set<TransformComponent>({
          .position = {
            4.0f * std::sin(seed * 1.7f + time * 0.11f * static_cast<f32>(i % 3)),
            4.0f * std::cos(seed * 2.3f + time * 0.07f * static_cast<f32>(i % 4)),
            // no two are equally far, mesh shaders may draw those in any order
            -3.0f - static_cast<f32>(i * 37 % SQUARE_COUNT) * 0.066f,
          },
        });
      }
      // a jump every now and then uncovers everything at once
      const auto shift = frame % 10 == 9 ? 3.0f : 0.05f * time;
      camera.set<TransformComponent>({
        .position = {shift, 0.0f, 0.0f},
        .rotation = glm::angleAxis(0.3f * std::sin(time * 0.4f), glm::vec3(0.0f, 1.0f, 0.0f)),
      });
      frames.push_back(draw_frame());
    }

    return frames;
  };

  const auto all = run(false);
  const auto culled = run(true);
  for (auto i = 0_sz; i < all.size(); i++) {
    EXPECT_EQ(all[i].pixels, culled[i].pixels) << "in frame " << i;
  }
  EXPECT_NE(all.front().pixels, all.back().pixels);
}

TEST_F(SceneRenderGPU, NothingIsDrawnWithoutACamera) {
  add_square("square", {0.0f, 0.0f, -5.0f}, 1.5f, {1.0f, 0.0f, 0.0f});
  EXPECT_EQ(draw_frame().at(32, 32), RED);

  camera.remove<CameraComponent>();
  scene->debug_renderer.draw_sphere(2.0f, {0.0f, 0.0f, -5.0f}, OPAQUE_RED);
  EXPECT_EQ(draw_frame().count(BLACK), SIZE * SIZE);
}

TEST_F(SceneRenderGPU, EveryDebugViewLeavesTheBackgroundAlone) {
  add_square("square", {0.0f, 0.0f, -5.0f}, 2.5f, {1.0f, 0.0f, 0.0f});
  for (auto view = 0; view < std::to_underlying(GPU::DebugView::Count); view++) {
    SCOPED_TRACE(view);
    scene->renderer_cvar.cvar_debug_view.set(view);
    const auto frame = draw_frame();
    EXPECT_EQ(frame.at(2, 2), BLACK);

    switch (static_cast<GPU::DebugView>(view)) {
      // one color per triangle, and the diagonal between the two runs from the bottom left to the top right
      case GPU::DebugView::Triangles      : EXPECT_NE(frame.at(28, 24), frame.at(36, 40)); break;
      case GPU::DebugView::Overdraw       : EXPECT_NE(frame.at(32, 32), BLACK); break;
      case GPU::DebugView::GeometricNormal: {
        // +z, 0.5 0.5 1.0 before the target's sRGB
        const auto pixel = frame.at(32, 32);
        EXPECT_NEAR(pixel[0], 188, 2);
        EXPECT_NEAR(pixel[1], 188, 2);
        EXPECT_EQ(pixel[2], 255);
        break;
      }
      case GPU::DebugView::Roughness: EXPECT_EQ(frame.at(32, 32), (Pixel{255, 255, 255, 255})); break;
      case GPU::DebugView::Albedo   : EXPECT_EQ(frame.at(32, 32), RED); break;
      // 0.5 in every channel, nothing moves
      case GPU::DebugView::Motion   : EXPECT_EQ(frame.at(32, 32), (Pixel{188, 188, 188, 255})); break;
      default                       : break;
    }
  }
}

TEST_F(SceneRenderGPU, DebugLinesLastForAFrame) {
  // through the middle of the pixels in row 32, from column 8 to column 56
  const auto draw_line = [this](f32 z, glm::vec4 color, bool depth_tested) -> void {
    const auto row = 0.5f / 32.0f * z;
    const auto end = 0.75f * z;
    scene->debug_renderer.draw_line({end, row, z}, {-end, row, z}, 1.0f, color, depth_tested);
  };
  add_square("square", {0.0f, 0.0f, -5.0f}, 1.5f, {0.0f, 1.0f, 0.0f});

  draw_line(-4.0f, OPAQUE_RED, true);
  auto frame = draw_frame();
  EXPECT_EQ(frame.at(32, 32), RED);
  EXPECT_EQ(frame.at(10, 32), RED);
  EXPECT_EQ(frame.at(32, 31), GREEN);
  EXPECT_EQ(frame.at(32, 33), GREEN);
  EXPECT_EQ(frame.at(4, 32), BLACK);
  EXPECT_EQ(draw_frame().at(32, 32), GREEN);

  // behind the square
  draw_line(-8.0f, OPAQUE_RED, true);
  frame = draw_frame();
  EXPECT_EQ(frame.at(32, 32), GREEN);
  EXPECT_EQ(frame.at(10, 32), RED);
  draw_line(-8.0f, OPAQUE_RED, false);
  frame = draw_frame();
  EXPECT_EQ(frame.at(32, 32), (Pixel{170, 0, 0, 255}));
  EXPECT_EQ(frame.at(10, 32), RED);

  // the one that is never hidden stays on top
  draw_line(-4.0f, OPAQUE_BLUE, false);
  draw_line(-3.0f, OPAQUE_RED, true);
  EXPECT_EQ(draw_frame().at(32, 32), BLUE);

  draw_line(-4.0f, {1.0f, 0.0f, 0.0f, 0.5f}, false);
  frame = draw_frame();
  EXPECT_NEAR(frame.at(32, 32)[0], 188, 1);
  EXPECT_NEAR(frame.at(32, 32)[1], 188, 1);

  // what is added while they are off doesn't pile up
  scene->renderer_cvar.cvar_enable_debug_renderer.set(0);
  draw_line(-4.0f, OPAQUE_RED, false);
  EXPECT_EQ(draw_frame().at(32, 32), GREEN);
  scene->renderer_cvar.cvar_enable_debug_renderer.set(1);
  EXPECT_EQ(draw_frame().at(32, 32), GREEN);
}

TEST_F(SceneRenderGPU, DebugTrianglesShowTheirFront) {
  const auto draw_triangle = [this](f32 z, bool is_facing, bool depth_tested) -> void {
    const auto left = glm::vec3(z, z, z);
    const auto right = glm::vec3(-z, z, z);
    const auto top = glm::vec3(0.0f, -z, z);
    scene->debug_renderer
      .draw_triangle(is_facing ? left : right, is_facing ? right : left, top, OPAQUE_RED, depth_tested);
  };
  add_square("square", {0.0f, 0.0f, -5.0f}, 1.5f, {0.0f, 1.0f, 0.0f});

  draw_triangle(-4.0f, true, true);
  EXPECT_EQ(draw_frame().at(32, 32), RED);
  draw_triangle(-4.0f, false, true);
  EXPECT_EQ(draw_frame().at(32, 32), GREEN);

  draw_triangle(-8.0f, true, true);
  auto frame = draw_frame();
  EXPECT_EQ(frame.at(32, 32), GREEN);
  // darker where the view meets it at an angle
  EXPECT_GT(frame.at(32, 50)[0], 220);
  EXPECT_LT(frame.at(32, 50)[0], 255);
  draw_triangle(-8.0f, true, false);
  frame = draw_frame();
  EXPECT_EQ(frame.at(32, 32), (Pixel{170, 0, 0, 255}));

  // an outline shows on what it is around
  draw_triangle(-4.0f, true, false);
  scene->debug_renderer.draw_line({-3.0f, -0.0625f, -4.0f}, {3.0f, -0.0625f, -4.0f}, 1.0f, OPAQUE_BLUE, true);
  EXPECT_EQ(draw_frame().at(32, 32), BLUE);
}

// the buffer grows on the way and holds more than the frame draws after that
TEST_F(SceneRenderGPU, DrawsAsManyDebugShapesAsThereAre) {
  for (const auto lines_per_row : {1, 100, 1000, 3}) {
    SCOPED_TRACE(lines_per_row);
    for (auto row = 0; row < static_cast<i32>(SIZE); row++) {
      const auto y = 1.0f - (static_cast<f32>(row) + 0.5f) / 32.0f;
      for (auto i = 0; i < lines_per_row; i++) {
        scene->debug_renderer.draw_line({-2.0f, y, -1.0f}, {2.0f, y, -1.0f}, 1.0f, OPAQUE_RED);
      }
    }
    EXPECT_EQ(draw_frame().count(RED), SIZE * SIZE);
  }
}

TEST_F(SceneRenderGPU, DebugTextFacesTheCamera) {
  // to the left of where the camera looks at first
  camera.set<TransformComponent>({.rotation = glm::angleAxis(glm::half_pi<f32>(), glm::vec3(0.0f, 1.0f, 0.0f))});
  scene->debug_renderer.draw_text({-5.0f, 0.0f, 0.0f}, "-", 6.0f, OPAQUE_RED);
  EXPECT_GT(draw_frame().count(RED), 10);
}

TEST_F(SceneRenderGPU, MeshStructuresAreBuiltWithinABudget) {
  if (!App::get_rendercontext().use_ray_tracing()) {
    GTEST_SKIP() << "the device doesn't trace rays";
  }

  const auto count = [this](TriangleBudget budget) -> i64 {
    const auto structures = find_mesh_structures(*scene, budget);
    EXPECT_TRUE(structures);
    EXPECT_EQ(structures->size(), scene->gpu_meshes.size());

    return std::ranges::count_if(*structures, [](u64 address) -> bool { return address != 0; });
  };
  const auto add = [this](i32 index) -> flecs::entity {
    return add_square("square " + std::to_string(index), {0.0f, 0.0f, -5.0f - index}, 1.0f, {1.0f, 0.0f, 0.0f});
  };

  // two triangles each. The first one of a frame always gets built
  for (auto index = 0; index < 5; index++) {
    add(index);
  }
  draw_frame();
  EXPECT_EQ(count({.limit = 1}), 1);
  EXPECT_EQ(count({.limit = 1}), 2);
  EXPECT_EQ(count({.limit = 4}), 4);
  const auto built = find_mesh_structures(*scene, {});
  EXPECT_EQ(std::ranges::count(*built, 0_u64), 0);
  // and they stay for as long as their mesh does
  EXPECT_EQ(find_mesh_structures(*scene, {}), built);

  // they come and go while frames are on their way
  for (auto index = 5; index < 30; index++) {
    auto square = add(index);
    submit_frame(App::get_timestep(), false);
    EXPECT_EQ(count({}), 6);
    square.destruct();
  }
  draw_frame();
  EXPECT_EQ(count({}), 5);
}

TEST_F(SceneRenderGPU, DrawsInAnUploadModule) {
  add_square("square", {0.0f, 0.0f, -5.0f}, 2.5f, {1.0f, 0.0f, 0.0f});
  EXPECT_EQ(draw_upload().at(32, 32), RED);
  EXPECT_EQ(draw_frame().at(32, 32), RED);
}

// tonemapping dithers by one step, so lit colors are never compared exactly
static auto is_near(Pixel actual, Pixel expected, i32 tolerance = 3) -> testing::AssertionResult {
  for (auto i = 0_sz; i < actual.size(); i++) {
    if (std::abs(static_cast<i32>(actual[i]) - static_cast<i32>(expected[i])) > tolerance) {
      return testing::AssertionFailure() << testing::PrintToString(actual) << " is not near "
                                         << testing::PrintToString(expected);
    }
  }

  return testing::AssertionSuccess();
}

static auto to_linear(u8 value) -> f32 { return std::pow(static_cast<f32>(value) / 255.0f, 2.2f); }

// the scene as it is meant to look instead of a debug view, tonemapped by nothing so the numbers stay easy
class SceneLightingGPU : public SceneRenderGPU {
protected:
  void SetUp() override {
    SceneRenderGPU::SetUp();
    if (IsSkipped() || HasFatalFailure()) {
      return;
    }

    scene->renderer_cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::None));
    camera.set<TonemappingComponent>({.tonemap_type = GPU::TonemapType::None});
    scene->renderer_cvar.cvar_bloom_enable.set(0);
  }

  auto add_sprite(std::string_view name, glm::vec3 position, f32 size, const Material& surface) -> flecs::entity {
    auto entity = scene->create_entity(std::string(name));
    entity.set<TransformComponent>({.position = position, .scale = glm::vec3(size)});
    entity.set<SpriteComponent>({.material = create_material(surface)});

    return entity;
  }

  auto add_light(LightComponent light, glm::vec3 position, glm::vec3 direction = {0.0f, 0.0f, -1.0f}) -> flecs::entity {
    // by the same name it would be the same entity
    auto entity = scene->create_entity("light", true);
    entity.set<TransformComponent>({.position = position, .rotation = facing(direction)});
    entity.set<LightComponent>(light);

    return entity;
  }

  // `direction` points toward the sun
  auto add_sun(glm::vec3 direction, f32 intensity) -> flecs::entity {
    return add_light({.type = LightComponent::LightType::Directional, .intensity = intensity}, {}, direction);
  }

  auto add_sky(glm::vec3 color, glm::vec3 ambient) -> flecs::entity {
    auto sky = scene->create_entity("sky");
    sky.set<SkyComponent>({.solid_color = glm::vec4(color, 1.0f), .ambient_color = ambient});

    return sky;
  }

  auto add_fog(const HeightFogComponent& component, glm::vec3 position = {}) -> flecs::entity {
    auto fog = scene->create_entity("fog");
    fog.set<TransformComponent>({.position = position}).set<HeightFogComponent>(component);

    return fog;
  }

  static auto facing(glm::vec3 direction) -> glm::quat {
    return glm::rotation(glm::vec3(0.0f, 0.0f, -1.0f), glm::normalize(direction));
  }

  // `paint` gives the pixel at every x and y
  template <typename Fn>
  static auto create_texture(VkFormat format, u32 width, u32 height, Fn paint) -> AssetHandle<Texture> {
    auto mip = TextureMipData{.width = width, .height = height};
    for (auto y = 0_u32; y < height; y++) {
      for (auto x = 0_u32; x < width; x++) {
        const Pixel pixel = paint(x, y);
        mip.pixels.insert(mip.pixels.end(), pixel.begin(), pixel.end());
      }
    }

    auto& asset_man = App::mod<AssetManager>();
    const auto uuid = asset_man.create_asset(AssetType::Texture);
    auto data = TextureData{
      .name = "painted",
      .vk_format = static_cast<u32>(format),
      .width = mip.width,
      .height = mip.height,
    };
    data.mips.push_back(std::move(mip));
    EXPECT_TRUE(asset_man.load_asset(uuid, std::move(data)));

    auto handle = AssetHandle<Texture>();
    handle.take_over(uuid);

    return handle;
  }

  // a LUT strip as an artist would save it, 16 slices of 16x16 with what `grade` makes of every color
  template <typename Fn>
  static auto create_lut(VkFormat format, Fn grade) -> AssetHandle<Texture> {
    constexpr auto LUT_SIZE = 16_u32;
    return create_texture(format, LUT_SIZE * LUT_SIZE, LUT_SIZE, [&grade](u32 x, u32 y) -> Pixel {
      const auto to_color = [&grade](u32 value) -> u8 {
        return static_cast<u8>(grade(value * 255 / (LUT_SIZE - 1)));
      };
      return {to_color(x % LUT_SIZE), to_color(y), to_color(x / LUT_SIZE), 255};
    });
  }

  // the same color in any light
  static auto glowing(glm::vec3 color, f32 alpha) -> Material {
    return {
      .albedo_color = glm::vec4(0.0f, 0.0f, 0.0f, alpha),
      .emissive_color = color,
      .alpha_mode = alpha < 1.0f ? AlphaMode::Blend : AlphaMode::Opaque,
    };
  }

  // lets everything through but the 4% it reflects, tinted by `color`
  static auto clear_glass(glm::vec3 color) -> Material {
    return {.albedo_color = glm::vec4(color, 1.0f), .roughness_factor = 0.0f, .transmission_factor = 1.0f};
  }

  constexpr static auto ODD_SIZES = std::array{
    glm::ivec2(1, 1),
    glm::ivec2(3, 2),
    glm::ivec2(17, 15),
    glm::ivec2(333, 7),
  };

  // the pixel in the middle of a target of any size
  auto draw_middle(glm::ivec2 size, const Timestep& step = App::get_timestep()) -> Pixel {
    auto& context = App::get_rendercontext();
    App::mod<AssetManager>().commit();
    scene->runtime_update(step);
    scene->prepare_render();
    auto module = context.begin_upload();
    EXPECT_TRUE(module);
    const auto target = module->transient_image({
      .extent = {static_cast<u32>(size.x), static_cast<u32>(size.y), 1},
      .format = gir::Format::RGBA8Srgb,
      .usage = gir::ImageUsage::ColorAttachment | gir::ImageUsage::TransferSrc | gir::ImageUsage::TransferDst,
      .name = "scene target",
    });
    scene->get_renderer_instance()->render(*module, target, {}, size);
    const auto copy = module->import_buffer(readback, gir::Access::None);
    module->copy_image_to_buffer(target, copy).export_to(copy, gir::Access::HostRead);
    EXPECT_TRUE(context.end_upload(std::move(*module)));

    const auto middle = static_cast<usize>(size.y / 2 * size.x + size.x / 2);
    auto pixel = Pixel{};
    EXPECT_TRUE(readback.read(middle * sizeof(Pixel), pixel));

    return pixel;
  }

  // a wall 10 units across the screen, and a small square in front of it that is only lit from the right
  auto add_wall_and_caster(glm::vec3 caster_position, f32 caster_half_size) -> flecs::entity {
    add_sky({}, {});
    add_square("wall", {0.0f, 0.0f, -5.0f}, 5.0f, {0.5f, 0.5f, 0.5f});
    return add_square("caster", caster_position, caster_half_size, {0.5f, 0.5f, 0.5f});
  }
};

TEST_F(SceneLightingGPU, TheSunLightsWhatFacesIt) {
  add_sky({}, {});
  add_square("square", {0.0f, 0.0f, -5.0f}, 2.5f, {0.5f, 0.5f, 0.5f});
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), BLACK));

  // straight at it, where pi cancels the diffuse one and leaves about the albedo, 188 in sRGB
  auto sun = add_sun({0.0f, 0.0f, 1.0f}, glm::pi<f32>());
  auto frame = draw_frame();
  EXPECT_TRUE(is_near(frame.at(32, 32), {188, 188, 188, 255}, 6));
  EXPECT_TRUE(is_near(frame.at(2, 2), BLACK));

  // 60 degrees off lights it half as much, 137 in sRGB
  sun.set<TransformComponent>({.rotation = facing({std::sqrt(3.0f), 0.0f, 1.0f})});
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), {137, 137, 137, 255}, 8));

  sun.set<TransformComponent>({.rotation = facing({0.0f, 0.0f, -1.0f})});
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), BLACK));

  sun.set<TransformComponent>({.rotation = facing({0.0f, 0.0f, 1.0f})});
  sun.disable();
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), BLACK));
}

TEST_F(SceneLightingGPU, APointLightReachesAsFarAsItsRadius) {
  add_sky({}, {});
  add_square("wall", {0.0f, 0.0f, -5.0f}, 5.0f, {1.0f, 1.0f, 1.0f});
  auto light = add_light(
    {.type = LightComponent::LightType::Point, .color = {1.0f, 0.0f, 0.0f}, .intensity = 4.0f, .radius = 2.0f},
    {-2.5f, 0.0f, -4.0f}
  );

  // the wall is 10 units across the screen
  auto frame = draw_frame();
  EXPECT_GT(frame.at(16, 32)[0], 100);
  EXPECT_TRUE(is_near({0, frame.at(16, 32)[1], frame.at(16, 32)[2], 255}, BLACK));
  EXPECT_LT(frame.at(22, 32)[0], frame.at(16, 32)[0]);
  EXPECT_TRUE(is_near(frame.at(48, 32), BLACK));

  light.set<TransformComponent>({.position = {2.5f, 0.0f, -4.0f}});
  frame = draw_frame();
  EXPECT_TRUE(is_near(frame.at(16, 32), BLACK));
  EXPECT_GT(frame.at(48, 32)[0], 100);
}

TEST_F(SceneLightingGPU, ASpotLightStaysInItsCone) {
  add_sky({}, {});
  add_square("wall", {0.0f, 0.0f, -5.0f}, 5.0f, {1.0f, 1.0f, 1.0f});
  const auto spot = LightComponent{
    .type = LightComponent::LightType::Spot,
    .color = {1.0f, 1.0f, 1.0f},
    .intensity = 20.0f,
    .radius = 20.0f,
    .inner_cone_angle = glm::radians(10.0f),
    .outer_cone_angle = glm::radians(20.0f),
  };
  auto light = add_light(spot, {}, {0.0f, 0.0f, -1.0f});

  auto frame = draw_frame();
  EXPECT_GT(frame.at(32, 32)[0], 100);
  EXPECT_TRUE(is_near(frame.at(10, 32), BLACK));

  light.set<TransformComponent>({.rotation = facing({-0.7f, 0.0f, -1.0f})});
  frame = draw_frame();
  EXPECT_TRUE(is_near(frame.at(32, 32), BLACK));
  EXPECT_GT(frame.at(10, 32)[0], 60);
}

TEST_F(SceneLightingGPU, TheSkyIsTheBackgroundAndTheAmbientLight) {
  add_square("square", {0.0f, 0.0f, -5.0f}, 2.5f, {1.0f, 0.0f, 0.0f});

  // no sky still leaves a little light to see by
  auto frame = draw_frame();
  EXPECT_GT(frame.at(32, 32)[0], 10);
  EXPECT_LT(frame.at(32, 32)[0], 80);
  EXPECT_TRUE(is_near(frame.at(2, 2), BLACK));

  add_sky({0.0f, 0.0f, 1.0f}, {1.0f, 1.0f, 1.0f});
  frame = draw_frame();
  EXPECT_GT(frame.at(32, 32)[0], 230);
  EXPECT_LT(frame.at(32, 32)[2], 120);
  EXPECT_TRUE(is_near(frame.at(2, 2), {0, 0, 255, 255}));

  scene->renderer_cvar.cvar_transparent_background.set(1);
  frame = draw_frame();
  EXPECT_EQ(frame.at(32, 32)[3], 255);
  EXPECT_EQ(frame.at(2, 2)[3], 0);
}

TEST_F(SceneLightingGPU, AnAtmosphereIsDrawnWithNothingInFrontOfIt) {
  auto sun = add_sun({0.0f, 1.0f, 1.0f}, 10.0f);
  sun.add<AtmosphereComponent>();

  // blue above and brighter toward the horizon
  const auto first = draw_frame();
  EXPECT_GT(first.at(32, 2)[2], first.at(32, 2)[0] + 30);
  EXPECT_GT(first.at(32, 30)[0], first.at(32, 2)[0] + 30);

  // what doesn't depend on the camera is baked once and kept
  EXPECT_TRUE(is_near(draw_frame().at(32, 2), first.at(32, 2)));
  EXPECT_TRUE(is_near(draw_upload().at(32, 2), first.at(32, 2)));
  EXPECT_TRUE(is_near(draw_frame().at(32, 2), first.at(32, 2)));

  // and baked again once it changes
  sun.set<AtmosphereComponent>({.rayleigh_scattering = glm::vec3(0.0f)});
  EXPECT_LT(draw_frame().at(32, 2)[2], first.at(32, 2)[2] - 30);

  sun.set<AtmosphereComponent>({});
  EXPECT_TRUE(is_near(draw_frame().at(32, 2), first.at(32, 2)));

  // the sun below the horizon
  sun.set<TransformComponent>({.rotation = facing({0.0f, -1.0f, 1.0f})});
  EXPECT_TRUE(is_near(draw_frame().at(32, 2), BLACK, 20));
}

TEST_F(SceneLightingGPU, AnAtmosphereLightsTheScene) {
  add_square("square", {0.0f, 0.0f, -5.0f}, 2.5f, {0.5f, 0.5f, 0.5f});
  auto sun = add_sun({0.0f, 1.0f, 1.0f}, 2.0f);
  sun.add<AtmosphereComponent>();
  const auto facing_sun = draw_frame().at(32, 32);
  EXPECT_GT(facing_sun[0], 100);

  // still lit by the sky with its back to the sun
  sun.set<TransformComponent>({.rotation = facing({0.0f, 1.0f, -1.0f})});
  const auto facing_away = draw_frame().at(32, 32);
  EXPECT_GT(facing_away[2], 20);
  EXPECT_LT(facing_away[0], facing_sun[0] - 30);
}

// a unit of the wall is 6.4 pixels, and what is within about 0.7 units of each other occludes
TEST_F(SceneLightingGPU, WhatIsCloseTogetherGetsLessAmbientLight) {
  constexpr auto WHITE = Pixel{255, 255, 255, 255};

  auto& cvar = scene->renderer_cvar;
  add_sky({}, glm::vec3(1.0f));
  add_square("wall", {0.0f, 0.0f, -5.0f}, 5.0f, {0.5f, 0.5f, 0.5f});
  auto square = add_square("square", {0.0f, 0.0f, -4.8f}, 1.0f, {0.5f, 0.5f, 0.5f});

  // the square ends between 25 and 26
  cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::GTAO));
  auto frame = draw_frame();
  EXPECT_LT(frame.at(24, 32)[0], 245);
  EXPECT_LT(frame.at(24, 32)[0], frame.at(22, 32)[0]);
  EXPECT_EQ(frame.at(32, 32), WHITE);
  EXPECT_EQ(frame.at(12, 32), WHITE);

  cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::None));
  const auto occluded = draw_frame();
  EXPECT_LT(occluded.at(24, 32)[0], occluded.at(12, 32)[0] - 10);
  EXPECT_TRUE(is_near(occluded.at(32, 32), occluded.at(12, 32)));

  cvar.cvar_vbgtao_enable.set(0);
  const auto open = draw_frame();
  EXPECT_TRUE(is_near(open.at(24, 32), open.at(12, 32)));
  EXPECT_TRUE(is_near(open.at(12, 32), occluded.at(12, 32)));

  // as large on screen, but too far from the wall
  cvar.cvar_vbgtao_enable.set(1);
  square.set<TransformComponent>({.position = {0.0f, 0.0f, -2.4f}, .scale = glm::vec3(0.5f)});
  frame = draw_frame();
  EXPECT_TRUE(is_near(frame.at(24, 32), frame.at(12, 32)));
}

TEST_F(SceneLightingGPU, AmbientOcclusionLeavesDirectLightAlone) {
  add_wall_and_caster({0.0f, 0.0f, -4.8f}, 1.0f);
  auto sun = add_sun({0.0f, 0.0f, 1.0f}, glm::pi<f32>());
  sun.get_mut<LightComponent>().cast_shadows = false;
  sun.modified<LightComponent>();

  const auto frame = draw_frame();
  EXPECT_GT(frame.at(12, 32)[0], 100);
  EXPECT_TRUE(is_near(frame.at(24, 32), frame.at(12, 32)));
}

TEST_F(SceneLightingGPU, AnOrthographicCameraHasNoAmbientOcclusion) {
  auto& cvar = scene->renderer_cvar;
  camera.set<CameraComponent>({.projection = CameraComponent::Orthographic, .zoom = 5.0f});
  add_sky({}, glm::vec3(1.0f));
  add_square("wall", {0.0f, 0.0f, -5.0f}, 5.0f, {0.5f, 0.5f, 0.5f});
  add_square("square", {0.0f, 0.0f, -4.8f}, 1.0f, {0.5f, 0.5f, 0.5f});

  // its view shows the lit scene then
  for (const auto view : {GPU::DebugView::None, GPU::DebugView::GTAO}) {
    cvar.cvar_debug_view.set(std::to_underlying(view));
    const auto frame = draw_frame();
    EXPECT_GT(frame.at(12, 32)[0], 100);
    EXPECT_LT(frame.at(12, 32)[0], 230);
    EXPECT_TRUE(is_near(frame.at(24, 32), frame.at(12, 32)));
    EXPECT_TRUE(is_near(frame.at(32, 32), frame.at(12, 32)));
  }
}

// the lamp covers the pixels 29 to 34, in front of nothing
TEST_F(SceneLightingGPU, WhatIsBrightGlows) {
  auto& cvar = scene->renderer_cvar;
  auto sky = add_sky({}, {});
  auto lamp = add_square("lamp", {0.0f, 0.0f, -5.0f}, 0.5f, {1.0f, 1.0f, 1.0f});
  auto sun = add_sun({0.0f, 0.0f, 1.0f}, 4.0f * glm::pi<f32>());
  EXPECT_TRUE(is_near(draw_frame().at(38, 32), BLACK));

  cvar.cvar_bloom_enable.set(1);
  cvar.cvar_bloom_intensity.set(1.0f);
  const auto glowing = draw_frame();
  EXPECT_GT(glowing.at(38, 32)[0], 25);
  EXPECT_GT(glowing.at(38, 32)[0], glowing.at(44, 32)[0]);
  EXPECT_GT(glowing.at(44, 32)[0], glowing.at(60, 32)[0]);
  EXPECT_TRUE(is_near(glowing.at(38, 32), glowing.at(25, 32), 8));
  EXPECT_TRUE(is_near(glowing.at(32, 38), glowing.at(32, 25), 8));

  cvar.cvar_bloom_intensity.set(0.25f);
  EXPECT_LT(draw_frame().at(38, 32)[0], glowing.at(38, 32)[0] - 15);
  cvar.cvar_bloom_intensity.set(1.0f);

  cvar.cvar_bloom_threshold.set(100.0f);
  EXPECT_TRUE(is_near(draw_frame().at(38, 32), BLACK));
  cvar.cvar_bloom_threshold.set(1.0f);

  // bright is what looks bright, so the exposure counts
  cvar.cvar_exposure.set(0.1f);
  EXPECT_TRUE(is_near(draw_frame().at(38, 32), BLACK));
  cvar.cvar_exposure.set(8.0f);
  sun.get_mut<LightComponent>().intensity = 0.5f * glm::pi<f32>();
  sun.modified<LightComponent>();
  EXPECT_TRUE(is_near(draw_frame().at(38, 32), glowing.at(38, 32)));

  // exposed to 1 / 9.6 and not bright anymore, it looks the same as without any glow
  lamp.destruct();
  camera.set<AutoExposureComponent>({});
  sky.set<SkyComponent>({.solid_color = glm::vec4(4.0f)});
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), {91, 91, 91, 255}));
}

TEST_F(SceneLightingGPU, ColorGradingChangesWhatIsDrawn) {
  add_sky({0.5f, 0.25f, 0.1f}, {});
  const auto ungraded = draw_frame().at(32, 32);
  EXPECT_TRUE(is_near(ungraded, {188, 137, 89, 255}));

  auto grade = scene->create_entity("grade");
  grade.set<ColorGradingComponent>({});
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), ungraded));

  grade.set<ColorGradingComponent>({.saturation = 0.0f});
  const auto gray = draw_frame().at(32, 32);
  EXPECT_NEAR(gray[0], gray[1], 3);
  EXPECT_NEAR(gray[1], gray[2], 3);
  EXPECT_GT(gray[0], ungraded[2]);
  EXPECT_LT(gray[0], ungraded[0]);

  // half and twice as much, which an upload module bakes as well and leaves behind for the next frame
  grade.set<ColorGradingComponent>({.gain = {0.5f, 1.0f, 2.0f}});
  constexpr auto GAINED = Pixel{137, 137, 124, 255};
  EXPECT_TRUE(is_near(draw_upload().at(32, 32), GAINED));
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), GAINED));

  grade.set<ColorGradingComponent>({.temperature = 3000.0f});
  const auto balanced = draw_frame().at(32, 32);
  EXPECT_LT(balanced[0], ungraded[0] - 10);
  EXPECT_GT(balanced[2], ungraded[2] + 10);

  // the tonemap curve is part of what is baked, so it alone has to change the image too
  grade.set<ColorGradingComponent>({});
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), ungraded));
  camera.set<TonemappingComponent>({.tonemap_type = GPU::TonemapType::AgX});
  const auto graded_agx = draw_frame().at(32, 32);
  grade.disable();
  EXPECT_TRUE(is_near(graded_agx, draw_frame().at(32, 32)));
  EXPECT_FALSE(is_near(graded_agx, ungraded));
  camera.set<TonemappingComponent>({.tonemap_type = GPU::TonemapType::None});
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), ungraded));
}

// how the image is stored says nothing about the grade in it, the same file may load either way
TEST_F(SceneLightingGPU, ColorGradingTakesALutOfAnyFormat) {
  add_sky({0.5f, 0.25f, 0.1f}, {});
  const auto ungraded = draw_frame().at(32, 32);
  const auto same = [](u32 value) -> u32 {
    return value;
  };
  const auto inverted = [](u32 value) -> u32 {
    return 255 - value;
  };
  const auto negative = Pixel{
    static_cast<u8>(255 - ungraded[0]),
    static_cast<u8>(255 - ungraded[1]),
    static_cast<u8>(255 - ungraded[2]),
    255,
  };

  auto grade = scene->create_entity("grade");
  for (const auto format : {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB}) {
    SCOPED_TRACE(static_cast<i32>(format));
    grade.set<ColorGradingComponent>({.lut = create_lut(format, inverted)});
    EXPECT_TRUE(is_near(draw_frame().at(32, 32), negative, 5));

    grade.set<ColorGradingComponent>({.lut = create_lut(format, same)});
    EXPECT_TRUE(is_near(draw_frame().at(32, 32), ungraded, 5));
  }

  grade.set<ColorGradingComponent>({.lut = create_lut(VK_FORMAT_R8G8B8A8_UNORM, inverted), .lut_contribution = 0.0f});
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), ungraded));
}

// the lamp covers the pixels 16 to 47. At this amount red is spread to 1.4 times its size and green to 1.24 times
TEST_F(SceneLightingGPU, ChromaticAberrationSpreadsColorsApart) {
  add_sky({}, {});
  add_square("lamp", {0.0f, 0.0f, -5.0f}, 2.5f, {1.0f, 1.0f, 1.0f});
  add_sun({0.0f, 0.0f, 1.0f}, 4.0f * glm::pi<f32>());
  const auto plain = draw_frame();

  // all of it, as sampling between pixels would only show at the edges
  camera.set<ChromaticAberrationComponent>({.amount = 0.0f});
  const auto unchanged = draw_frame();
  for (auto i = 0_sz; i < plain.pixels.size(); i++) {
    ASSERT_TRUE(is_near(unchanged.pixels[i], plain.pixels[i])) << i % SIZE << ", " << i / SIZE;
  }

  constexpr auto WHITE = Pixel{255, 255, 255, 255};
  constexpr auto YELLOW = Pixel{255, 255, 0, 255};
  camera.set<ChromaticAberrationComponent>({.amount = 50.0f});
  const auto spread = draw_frame();
  EXPECT_TRUE(is_near(spread.at(32, 32), WHITE));
  EXPECT_TRUE(is_near(spread.at(45, 32), WHITE));
  for (const auto pixel : {glm::uvec2(50, 32), glm::uvec2(13, 32), glm::uvec2(32, 50), glm::uvec2(32, 13)}) {
    EXPECT_TRUE(is_near(spread.at(pixel.x, pixel.y), YELLOW)) << pixel.x << ", " << pixel.y;
  }
  EXPECT_TRUE(is_near(spread.at(53, 32), RED));
  EXPECT_TRUE(is_near(spread.at(60, 32), BLACK));
}

TEST_F(SceneLightingGPU, AVignetteDarkensTheCorners) {
  add_sky(glm::vec3(0.5f), {});
  const auto plain = draw_frame().at(32, 32);

  camera.set<VignetteComponent>({.amount = 1.0f});
  const auto frame = draw_frame();
  EXPECT_TRUE(is_near(frame.at(32, 32), plain));
  EXPECT_LT(frame.at(0, 32)[0], plain[0] - 50);
  EXPECT_LT(frame.at(0, 0)[0], frame.at(0, 32)[0] - 30);
  for (const auto pixel : {glm::uvec2(63, 0), glm::uvec2(0, 63), glm::uvec2(63, 63)}) {
    EXPECT_TRUE(is_near(frame.at(pixel.x, pixel.y), frame.at(0, 0))) << pixel.x << ", " << pixel.y;
  }

  // more of it never gets brighter again
  camera.set<VignetteComponent>({.amount = 4.0f});
  const auto strong = draw_frame();
  EXPECT_TRUE(is_near(strong.at(32, 32), plain));
  EXPECT_TRUE(is_near(strong.at(0, 0), BLACK));
  EXPECT_TRUE(is_near(strong.at(0, 32), BLACK));
}

TEST_F(SceneLightingGPU, FilmGrainIsDifferentEverywhereAndEveryFrame) {
  add_sky(glm::vec3(0.5f), {});
  const auto plain = draw_frame().at(32, 32);
  const auto count_changed = [](const Frame& frame, const Frame& other, u32 offset) -> u32 {
    auto changed = 0_u32;
    for (auto y = offset; y < SIZE; y++) {
      for (auto x = 0_u32; x < SIZE - offset; x++) {
        changed += is_near(frame.at(x, y), other.at(x + offset, y - offset), 5) ? 0 : 1;
      }
    }

    return changed;
  };

  camera.set<FilmGrainComponent>({.amount = 0.0f});
  const auto none = draw_frame();
  for (const auto& pixel : none.pixels) {
    ASSERT_TRUE(is_near(pixel, plain));
  }

  camera.set<FilmGrainComponent>({});
  const auto first = draw_frame();
  const auto second = draw_frame();
  EXPECT_GT(count_changed(first, none, 0), SIZE * SIZE / 2);
  EXPECT_GT(count_changed(first, second, 0), SIZE * SIZE / 2);
  // without noise of its own for every pixel, a scale of 0.7 repeats after 7 of them along this diagonal
  EXPECT_GT(count_changed(first, first, 7), (SIZE - 7) * (SIZE - 7) / 2);

  // nothing sensible, but nothing that breaks the frame either
  camera.set<FilmGrainComponent>({.scale = 0.0f});
  EXPECT_GT(draw_frame().at(32, 32)[0], 50);
}

TEST_F(SceneLightingGPU, ALetterboxCoversTheTopAndTheBottom) {
  add_sky(glm::vec3(0.5f), {});
  const auto plain = draw_frame().at(32, 32);
  const auto expect_bars = [this, plain](LetterboxComponent letterbox, u32 rows) -> void {
    SCOPED_TRACE(fmt::format("amount {}, aspect {}", letterbox.amount, letterbox.target_aspect));
    letterbox.color = {1.0f, 0.0f, 0.0f};
    camera.set<LetterboxComponent>(letterbox);
    const auto frame = draw_frame();
    for (auto y = 0_u32; y < SIZE; y++) {
      const auto is_covered = std::min(y, SIZE - 1 - y) < rows;
      EXPECT_TRUE(is_near(frame.at(20, y), is_covered ? RED : plain)) << "row " << y;
    }
  };

  // the target is as wide as it is high, so an aspect of 2 leaves half of it
  expect_bars({.amount = 1.0f, .target_aspect = 2.0f}, 16);
  expect_bars({.amount = 0.5f, .target_aspect = 2.0f}, 8);
  expect_bars({.amount = 0.0f, .target_aspect = 2.0f}, 0);
  expect_bars({.amount = 1.0f, .target_aspect = 0.5f}, 0);
  // both bars together cover the amount without an aspect
  expect_bars({.amount = 0.5f, .target_aspect = 0.0f}, 16);
  expect_bars({.amount = 1.0f, .target_aspect = 0.0f}, 32);

  // a bar that ends inside of a pixel covers that part of it
  camera.set<LetterboxComponent>({.amount = 8.5f / 16.0f, .target_aspect = 2.0f});
  const auto partly = draw_frame();
  EXPECT_TRUE(is_near(partly.at(20, 7), BLACK));
  EXPECT_TRUE(is_near(partly.at(20, 8), {137, 137, 137, 255}));
  EXPECT_TRUE(is_near(partly.at(20, 9), plain));
}

TEST_F(SceneLightingGPU, FXAASmoothsEdges) {
  // far brighter than the screen, which mustn't keep the edge from being smooth
  add_sky({}, {});
  auto square = add_square("square", {0.0f, 0.0f, -5.0f}, 2.5f, glowing(glm::vec3(20.0f), 1.0f));
  square.set<TransformComponent>({
    .position = {0.0f, 0.0f, -5.0f},
    .rotation = glm::angleAxis(glm::radians(10.0f), glm::vec3(0.0f, 0.0f, 1.0f)),
  });
  const auto count_between = [](const Frame& frame) -> i64 {
    return std::ranges::count_if(frame.pixels, [](const Pixel& pixel) -> bool {
      return pixel[0] > 40 && pixel[0] < 215;
    });
  };
  const auto jagged = draw_frame();
  EXPECT_EQ(count_between(jagged), 0);

  scene->renderer_cvar.cvar_fxaa_enable.set(1);
  const auto smooth = draw_frame();
  EXPECT_GT(count_between(smooth), 60);
  // nothing further from an edge than a pixel changes
  for (auto y = 1_u32; y < SIZE - 1; y++) {
    for (auto x = 1_u32; x < SIZE - 1; x++) {
      auto is_flat = true;
      for (auto i = 0_u32; i < 9; i++) {
        is_flat &= is_near(jagged.at(x + i % 3 - 1, y + i / 3 - 1), jagged.at(x, y)) == true;
      }
      if (is_flat) {
        ASSERT_TRUE(is_near(smooth.at(x, y), jagged.at(x, y))) << x << ", " << y;
      }
    }
  }
}

TEST_F(SceneLightingGPU, FXAALeavesWhatLiesOnTheScreenAlone) {
  add_sky(glm::vec3(0.5f), {});
  camera.set<FilmGrainComponent>({})
    .set<LetterboxComponent>({.amount = 8.5f / 16.0f, .target_aspect = 2.0f, .color = {1.0f, 0.0f, 0.0f}})
    .set<ScreenFadeComponent>({.color = {0.0f, 1.0f, 0.0f}, .amount = 0.25f});

  // grain repeats after 16 frames
  const auto without = draw_frame();
  scene->renderer_cvar.cvar_fxaa_enable.set(1);
  for (auto i = 0; i < 15; i++) {
    draw_frame();
  }
  const auto with = draw_frame();
  for (auto i = 0_sz; i < with.pixels.size(); i++) {
    ASSERT_TRUE(is_near(with.pixels[i], without.pixels[i], 1)) << "pixel " << i;
  }
}

// what debug shapes look like has nothing to do with the light around them
TEST_F(SceneLightingGPU, DebugShapesKeepTheirColor) {
  scene->renderer_cvar.cvar_exposure.set(0.1f);
  add_sky(glm::vec3(0.5f), {});
  scene->debug_renderer.draw_line({-2.0f, -0.015625f, -1.0f}, {2.0f, -0.015625f, -1.0f}, 1.0f, OPAQUE_RED, true);
  const auto frame = draw_frame();
  EXPECT_EQ(frame.at(32, 32), RED);
  EXPECT_TRUE(is_near(frame.at(32, 30), {63, 63, 63, 255}));
}

TEST_F(SceneLightingGPU, AScreenFadeCoversEverything) {
  add_sky(glm::vec3(0.5f), {});
  const auto plain = draw_frame().at(32, 32);
  camera.set<LetterboxComponent>({.amount = 1.0f, .target_aspect = 2.0f, .color = {1.0f, 0.0f, 0.0f}});

  camera.set<ScreenFadeComponent>({.color = {0.0f, 1.0f, 0.0f}, .amount = 0.0f});
  auto frame = draw_frame();
  EXPECT_TRUE(is_near(frame.at(32, 32), plain));
  EXPECT_TRUE(is_near(frame.at(32, 2), RED));

  // half of what is there and half of the color, 0.25 and 0.75
  camera.set<ScreenFadeComponent>({.color = {0.0f, 1.0f, 0.0f}, .amount = 0.5f});
  frame = draw_frame();
  EXPECT_TRUE(is_near(frame.at(32, 32), {137, 225, 137, 255}));
  EXPECT_TRUE(is_near(frame.at(32, 2), {188, 188, 0, 255}));

  camera.set<ScreenFadeComponent>({.color = {0.0f, 1.0f, 0.0f}, .amount = 2.0f});
  frame = draw_frame();
  EXPECT_TRUE(is_near(frame.at(32, 32), GREEN));
  EXPECT_TRUE(is_near(frame.at(32, 2), GREEN));
}

// smaller than what a group of any pass covers, and with fewer mips than some of them want
TEST_F(SceneLightingGPU, DrawsIntoTargetsOfAnySize) {
  scene->renderer_cvar.cvar_bloom_enable.set(1);
  scene->renderer_cvar.cvar_fxaa_enable.set(1);
  camera.set<ChromaticAberrationComponent>({}).set<VignetteComponent>({}).set<FilmGrainComponent>({.amount = 0.1f});
  add_sky({}, glm::vec3(1.0f));
  add_square("wall", {0.0f, 0.0f, -5.0f}, 5.0f, {0.5f, 0.5f, 0.5f});
  add_square("pane", {0.0f, 0.0f, -4.0f}, 4.0f, glowing({1.0f, 1.0f, 1.0f}, 0.5f));
  auto rough_glass = clear_glass({1.0f, 1.0f, 1.0f});
  rough_glass.roughness_factor = 1.0f;
  add_square("glass", {0.0f, 0.0f, -3.0f}, 3.0f, rough_glass);
  add_fog({.volumetric = true});
  // the wall in the middle, all of it open
  for (const auto size : ODD_SIZES) {
    SCOPED_TRACE(fmt::format("{}x{}", size.x, size.y));
    EXPECT_GT(draw_middle(size)[0], 100);
  }
}

TEST_F(SceneLightingGPU, WhatBlendsShowsWhatIsBehindIt) {
  constexpr auto BLUE = Pixel{0, 0, 255, 255};

  auto& cvar = scene->renderer_cvar;
  add_sky({}, {});
  auto wall = add_square("wall", {0.0f, 0.0f, -5.0f}, 5.0f, glowing({0.0f, 0.0f, 1.0f}, 1.0f));
  auto pane = add_square("pane", {0.0f, 0.0f, -4.0f}, 2.0f, glowing({1.0f, 0.0f, 0.0f}, 0.5f));

  // half of each, 188 in sRGB
  constexpr auto HALF = Pixel{188, 0, 188, 255};
  const auto frame = draw_frame();
  EXPECT_TRUE(is_near(frame.at(32, 32), HALF));
  EXPECT_TRUE(is_near(frame.at(8, 32), BLUE));
  EXPECT_TRUE(is_near(draw_upload().at(32, 32), HALF));

  // culled another way
  cvar.cvar_culling_occlusion.set(0);
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), HALF));
  cvar.cvar_culling_occlusion.set(1);

  pane.set<TransformComponent>({.position = {0.0f, 0.0f, -6.0f}});
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), BLUE));

  // nothing behind it but the background
  wall.destruct();
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), {188, 0, 0, 255}));
  cvar.cvar_transparent_background.set(1);
  EXPECT_NEAR(draw_frame().at(32, 32)[3], 128, 2);
}

TEST_F(SceneLightingGPU, BlendingNeedsNoOrder) {
  add_sky({}, {});
  add_square("wall", {0.0f, 0.0f, -5.0f}, 5.0f, glowing({0.0f, 0.0f, 1.0f}, 1.0f));

  auto frames = std::vector<Frame>();
  for (const auto is_near_first : {true, false}) {
    auto panes = std::vector<flecs::entity>();
    for (const auto is_red : {is_near_first, !is_near_first}) {
      const auto position = glm::vec3(0.0f, 0.0f, is_red ? -3.0f : -4.0f);
      const auto color = is_red ? glm::vec3(1.0f, 0.0f, 0.0f) : glm::vec3(0.0f, 1.0f, 0.0f);
      panes.push_back(add_square(is_red ? "red" : "green", position, 1.0f, glowing(color, 0.5f)));
    }

    frames.push_back(draw_frame());
    for (auto pane : panes) {
      pane.destruct();
    }
  }

  // a quarter of the wall is left, 137 in sRGB, and of the other two the closer one shows more
  const auto pixel = frames[0].at(32, 32);
  EXPECT_NEAR(pixel[2], 137, 3);
  EXPECT_GT(pixel[0], pixel[1] + 20);
  EXPECT_GT(pixel[1], 100);
  EXPECT_TRUE(is_near(frames[1].at(32, 32), pixel));
}

// what blends and what refracts each have a shader of their own. The shadow of the caster has its left edge on the wall
// at -1 or -2, and close up it is only as sharp as the pages that were drawn for whichever wall is there
TEST_F(SceneLightingGPU, WhatIsNotOpaqueIsLitLikeWhatIs) {
  scene->renderer_cvar.cvar_vbgtao_enable.set(0);
  add_square("caster", {2.0f, 0.0f, -3.0f}, 1.0f, {0.5f, 0.5f, 0.5f});

  const auto compare = [this](std::string_view light) -> void {
    SCOPED_TRACE(light);
    auto material = Material{.albedo_color = {0.8f, 0.4f, 0.2f, 1.0f}, .roughness_factor = 0.4f};
    auto wall = add_square("opaque wall", {0.0f, 0.0f, -5.0f}, 5.0f, material);
    const auto opaque = draw_frame();
    wall.destruct();

    EXPECT_GT(opaque.at(4, 32)[0], 40);

    for (const auto is_blending : {true, false}) {
      SCOPED_TRACE(is_blending ? "blends" : "refracts");
      // as little of the background as it takes not to be opaque
      material.alpha_mode = is_blending ? AlphaMode::Blend : AlphaMode::Opaque;
      material.transmission_factor = is_blending ? 0.0f : 1e-3f;
      wall = add_square("other wall", {0.0f, 0.0f, -5.0f}, 5.0f, material);
      const auto frame = draw_frame();
      wall.destruct();

      auto different = 0;
      for (auto y = 0_u32; y < SIZE; y++) {
        for (auto x = 0_u32; x < SIZE; x++) {
          different += is_near(frame.at(x, y), opaque.at(x, y), 6) ? 0 : 1;
        }
      }
      EXPECT_EQ(different, 0);
    }
  };

  auto sky = add_sky({}, glm::vec3(0.5f));
  compare("sky");
  sky.destruct();
  sky = add_sky({}, {});

  const auto look_closely_at = [this](f32 x) -> void {
    camera.set<TransformComponent>({.position = {x, 0.0f, 0.0f}}).set<CameraComponent>({.fov = 10.0f});
  };
  look_closely_at(-1.0f);
  auto sun = add_sun({1.0f, 0.0f, 1.0f}, glm::pi<f32>());
  compare("sun");
  sun.destruct();
  look_closely_at(-2.0f);
  auto spot = add_light(
    {.type = LightComponent::LightType::Spot,
     .color = glm::vec3(1.0f),
     .intensity = 300.0f,
     .radius = 30.0f,
     .outer_cone_angle = glm::radians(50.0f),
     .inner_cone_angle = glm::radians(45.0f)},
    {4.0f, 0.0f, -1.0f},
    {-1.0f, 0.0f, -1.0f}
  );
  compare("spot light");
  spot.destruct();
  sky.destruct();

  camera.set<TransformComponent>({}).set<CameraComponent>({.fov = 90.0f});
  sun = add_sun({0.0f, 1.0f, 1.0f}, 2.0f);
  sun.add<AtmosphereComponent>();
  compare("atmosphere");
}

TEST_F(SceneLightingGPU, ADoubleSidedPaneIsLitOnBothSides) {
  add_sky({}, {});
  add_sun({0.0f, 0.0f, 1.0f}, glm::pi<f32>());
  auto material = Material{.albedo_color = {0.5f, 0.5f, 0.5f, 0.9f}, .alpha_mode = AlphaMode::Blend};
  const auto turned = TransformComponent{
    .position = {0.0f, 0.0f, -5.0f},
    .rotation = glm::angleAxis(glm::pi<f32>(), glm::vec3(0.0f, 1.0f, 0.0f)),
  };

  auto pane = add_square("one sided", {0.0f, 0.0f, -5.0f}, 2.0f, material);
  const auto front = draw_frame().at(32, 32);
  EXPECT_GT(front[0], 150);
  pane.set<TransformComponent>(turned);
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), BLACK));
  pane.destruct();

  material.double_sided = true;
  pane = add_square("double sided", {0.0f, 0.0f, -5.0f}, 2.0f, material);
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), front));
  pane.set<TransformComponent>(turned);
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), front));
}

TEST_F(SceneLightingGPU, TheCoverageViewShowsWhatBlends) {
  add_sky({}, {});
  add_square("wall", {0.0f, 0.0f, -5.0f}, 5.0f, glowing({0.0f, 0.0f, 1.0f}, 1.0f));
  scene->renderer_cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::TransparencyCoverage));

  // nothing blends, so it stays the lit scene
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), {0, 0, 255, 255}));

  add_square("pane", {0.0f, 0.0f, -4.0f}, 2.0f, glowing({0.0f, 1.0f, 0.0f}, 0.5f));
  add_square("hidden", {0.0f, 0.0f, -6.0f}, 6.0f, glowing({0.0f, 1.0f, 0.0f}, 0.5f));
  const auto frame = draw_frame();
  EXPECT_TRUE(is_near(frame.at(32, 32), {188, 0, 0, 255}));
  EXPECT_EQ(frame.at(8, 32), BLACK);
}

TEST_F(SceneLightingGPU, GlassTintsWhatIsBehindIt) {
  auto& cvar = scene->renderer_cvar;
  add_sky({}, {});
  auto wall = add_square("wall", {0.0f, 0.0f, -5.0f}, 5.0f, glowing({1.0f, 1.0f, 1.0f}, 1.0f));
  auto glass = add_square("glass", {0.0f, 0.0f, -4.0f}, 2.0f, clear_glass({1.0f, 0.5f, 0.0f}));

  // 0.96 and half of that in sRGB
  constexpr auto TINTED = Pixel{250, 184, 0, 255};
  constexpr auto WHITE = Pixel{255, 255, 255, 255};
  const auto frame = draw_frame();
  EXPECT_TRUE(is_near(frame.at(32, 32), TINTED));
  EXPECT_TRUE(is_near(frame.at(8, 32), WHITE));
  EXPECT_TRUE(is_near(draw_upload().at(32, 32), TINTED));

  // culled another way
  cvar.cvar_culling_occlusion.set(0);
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), TINTED));
  cvar.cvar_culling_occlusion.set(1);

  glass.set<TransformComponent>({.position = {0.0f, 0.0f, -6.0f}});
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), WHITE));

  // over nothing there is only what it reflects
  wall.destruct();
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), BLACK));
  cvar.cvar_transparent_background.set(1);
  EXPECT_NEAR(draw_frame().at(32, 32)[3], 10, 2);
}

TEST_F(SceneLightingGPU, RoughGlassBlursWhatIsBehindIt) {
  add_sky({}, {});
  add_square("wall", {-5.0f, 0.0f, -5.0f}, 5.0f, glowing({1.0f, 1.0f, 1.0f}, 1.0f));

  // the wall ends in the middle, and both sides are a few pixels away from there
  auto material = clear_glass({1.0f, 1.0f, 1.0f});
  auto glass = add_square("clear glass", {0.0f, 0.0f, -2.0f}, 2.0f, material);
  auto frame = draw_frame();
  EXPECT_TRUE(is_near(frame.at(28, 32), {250, 250, 250, 255}));
  EXPECT_TRUE(is_near(frame.at(35, 32), BLACK));
  glass.destruct();

  material.roughness_factor = 1.0f;
  add_square("rough glass", {0.0f, 0.0f, -2.0f}, 2.0f, material);
  frame = draw_frame();
  EXPECT_LT(frame.at(28, 32)[0], 240);
  EXPECT_GT(frame.at(35, 32)[0], 60);
}

TEST_F(SceneLightingGPU, ThickGlassBendsAndAbsorbs) {
  add_sky({}, {});
  // ends 15 pixels to the right of the middle
  add_square("wall", {0.0f, 0.0f, -5.0f}, 2.34f, glowing({1.0f, 1.0f, 1.0f}, 1.0f));

  auto material = clear_glass({1.0f, 1.0f, 1.0f});
  auto glass = add_square("thin glass", {0.0f, 0.0f, -4.0f}, 4.0f, material);
  EXPECT_TRUE(is_near(draw_frame().at(48, 32), BLACK));
  glass.destruct();

  // light goes through it steeper, so it shows what is 3 pixels closer to the middle there, and half the red is left
  material.thickness_factor = 4.0f;
  material.attenuation_color = {0.5f, 1.0f, 1.0f};
  material.attenuation_distance = 4.0f;
  add_square("thick glass", {0.0f, 0.0f, -4.0f}, 4.0f, material);
  const auto frame = draw_frame();
  EXPECT_TRUE(is_near(frame.at(48, 32), {184, 250, 250, 255}, 6));
  EXPECT_TRUE(is_near(frame.at(54, 32), BLACK));
}

TEST_F(SceneLightingGPU, WaterAbsorbsMoreTheDeeperItIs) {
  auto sky = add_sky({}, {});
  auto floor = add_square("floor", {0.0f, 0.0f, -5.0f}, 10.0f, glowing({1.0f, 1.0f, 1.0f}, 1.0f));
  add_square(
    "water",
    {0.0f, 0.0f, -4.0f},
    4.0f,
    {
      .roughness_factor = 0.0f,
      .ior = 1.33f,
      .attenuation_color = {0.5f, 1.0f, 1.0f},
      .attenuation_distance = 1.0f,
      .shading_model = ShadingModel::Water,
      .water_scatter_color = {1.0f, 0.0f, 0.0f},
    }
  );

  // 2% is reflected, and half of the red is left after every unit
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), {186, 253, 253, 255}));
  floor.set<TransformComponent>({.position = {0.0f, 0.0f, -7.0f}});
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), {98, 253, 253, 255}));

  // over nothing it shows the light it scatters itself, next to a reflection without a color
  floor.destruct();
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), BLACK));
  sky.set<SkyComponent>({.solid_color = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f), .ambient_color = glm::vec3(0.5f)});
  const auto pixel = draw_frame().at(32, 32);
  EXPECT_GT(pixel[0], 150);
  EXPECT_LT(pixel[1], 60);
}

TEST_F(SceneLightingGPU, WaterMovesWithTheClockOfTheScene) {
  add_sky({}, {});
  add_square("floor", {-5.0f, 0.0f, -8.0f}, 5.0f, glowing({1.0f, 1.0f, 1.0f}, 1.0f));
  const auto waves = create_texture(VK_FORMAT_R8G8B8A8_UNORM, 16, 16, [](u32 x, u32) -> Pixel {
    return {static_cast<u8>(x < 8 ? 40 : 215), 128, 220, 255};
  });
  add_square(
    "water",
    {0.0f, 0.0f, -4.0f},
    4.0f,
    {
      .roughness_factor = 0.0f,
      .ior = 1.33f,
      .shading_model = ShadingModel::Water,
      .water_flow = {0.5f, 0.0f},
      .normal_texture = waves.uuid(),
    }
  );

  const auto first = draw_frame();
  EXPECT_EQ(draw_frame().pixels, first.pixels);

  // half a texture later
  const auto moved = draw_frame(Timestep(1000.0));
  EXPECT_NE(moved.pixels, first.pixels);
  EXPECT_EQ(draw_frame().pixels, moved.pixels);
}

TEST_F(SceneLightingGPU, WhatBlendsStaysOnItsSideOfTheGlass) {
  auto& cvar = scene->renderer_cvar;
  const auto draw_coverage = [this, &cvar]() -> Frame {
    cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::TransparencyCoverage));
    auto frame = draw_frame();
    cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::None));

    return frame;
  };

  add_sky({}, {});
  add_square("wall", {0.0f, 0.0f, -5.0f}, 5.0f, glowing({0.0f, 0.0f, 1.0f}, 1.0f));
  add_square("glass", {0.0f, 0.0f, -4.0f}, 2.0f, clear_glass({0.0f, 0.0f, 1.0f}));
  auto pane = add_square("pane", {0.0f, 0.0f, -4.5f}, 4.0f, glowing({1.0f, 0.0f, 0.0f}, 0.5f));

  // the glass takes the red of what is behind it, half of the blue is behind the pane
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), {0, 0, 184, 255}));
  EXPECT_TRUE(is_near(draw_frame().at(12, 32), {188, 0, 188, 255}));
  EXPECT_TRUE(is_near(draw_coverage().at(32, 32), {188, 0, 0, 255}));

  // but not of what is in front
  pane.set<TransformComponent>({.position = {0.0f, 0.0f, -3.5f}});
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), {188, 0, 184, 255}));
  EXPECT_TRUE(is_near(draw_coverage().at(32, 32), {0, 188, 0, 255}));
}

TEST_F(SceneLightingGPU, TheRefractorViewsShowWhatRefracts) {
  auto& cvar = scene->renderer_cvar;
  add_sky({}, {});
  add_square("wall", {0.0f, 0.0f, -9.0f}, 9.0f, glowing({0.0f, 0.0f, 1.0f}, 1.0f));

  // nothing refracts, so it stays the lit scene
  cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::RefractorDepth));
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), {0, 0, 255, 255}));

  auto glass = add_square("glass", {0.0f, 0.0f, -4.0f}, 2.0f, clear_glass({1.0f, 1.0f, 1.0f}));
  auto frame = draw_frame();
  EXPECT_TRUE(is_near(frame.at(32, 32), {238, 238, 238, 255}));
  EXPECT_EQ(frame.at(8, 32), BLACK);
  // darker the further away it is
  glass.set<TransformComponent>({.position = {0.0f, 0.0f, -8.0f}});
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), {221, 221, 221, 255}));

  cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::Refractors));
  frame = draw_frame();
  EXPECT_NE(frame.at(32, 32), BLACK);
  EXPECT_EQ(frame.at(8, 32), BLACK);
}

// a frame takes no time in a test, so the exposure only moves when the camera cuts
TEST_F(SceneLightingGPU, TheExposureAdaptsToWhatTheCameraSees) {
  auto sky = add_sky(glm::vec3(4.0f), {});
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), {255, 255, 255, 255}));

  // the average ends up at 1 / 9.6, which is 91 in sRGB
  constexpr auto ADAPTED = Pixel{91, 91, 91, 255};
  camera.set<AutoExposureComponent>({});
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), ADAPTED));

  // four times as bright, with the exposure of what was there before
  sky.set<SkyComponent>({.solid_color = glm::vec4(16.0f)});
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), {173, 173, 173, 255}));

  camera.set<TransformComponent>({.position = {100.0f, 0.0f, 0.0f}});
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), ADAPTED));
  EXPECT_TRUE(is_near(draw_upload().at(32, 32), ADAPTED));
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), ADAPTED));
}

// the caster stands 2 units in front of the wall and the sun 45 degrees to the right, so the shadow falls 2 units to
// the left of the caster. A unit of the wall is 6.4 pixels, and the edges of a shadow are soft over a few of those
// lets half of the light through every 5 units, and has the same density everywhere
constexpr static auto EVEN_FOG = HeightFogComponent{
  .density = 0.138629f,
  .height_falloff = 0.0f,
  .albedo = {0.0f, 0.0f, 1.0f},
  .sky_distance = 0.0f,
};

TEST_F(SceneLightingGPU, FogCoversWhatIsFarAway) {
  add_sky({}, {});
  add_square("wall", {0.0f, 0.0f, -5.0f}, 2.5f, glowing({1.0f, 0.0f, 0.0f}, 1.0f));
  auto near_wall = add_square("near wall", {0.0f, 0.0f, -2.5f}, 0.5f, glowing({1.0f, 0.0f, 0.0f}, 1.0f));
  auto fog = add_fog(EVEN_FOG);

  // 0.71 and 0.29, then 0.5 and 0.5 a little further out
  auto frame = draw_frame();
  EXPECT_TRUE(is_near(frame.at(32, 32), {218, 0, 147, 255}));
  EXPECT_NEAR(frame.at(20, 32)[0], 184, 4);
  EXPECT_NEAR(frame.at(20, 32)[2], 191, 4);
  EXPECT_TRUE(is_near(frame.at(2, 2), BLACK));
  near_wall.destruct();
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), {188, 0, 188, 255}));

  // the background is as foggy as if it were that far away
  auto changed = EVEN_FOG;
  changed.sky_distance = 5.0f;
  fog.set<HeightFogComponent>(changed);
  EXPECT_TRUE(is_near(draw_frame().at(2, 2), {0, 0, 188, 255}));
  scene->renderer_cvar.cvar_transparent_background.set(1);
  frame = draw_frame();
  EXPECT_TRUE(is_near(frame.at(32, 32), {188, 0, 188, 255}));
  EXPECT_TRUE(is_near(frame.at(2, 2), {0, 0, 0, 0}));
  scene->renderer_cvar.cvar_transparent_background.set(0);

  changed = EVEN_FOG;
  changed.max_opacity = 0.25f;
  fog.set<HeightFogComponent>(changed);
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), {225, 0, 137, 255}));

  changed = EVEN_FOG;
  changed.start_distance = 6.0f;
  fog.set<HeightFogComponent>(changed);
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), RED));

  fog.set<HeightFogComponent>(EVEN_FOG);
  camera.set<CameraComponent>({.projection = CameraComponent::Orthographic, .zoom = 5.0f});
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), RED));
  camera.set<CameraComponent>({.fov = 90.0f});
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), {188, 0, 188, 255}));
  fog.disable();
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), RED));
}

TEST_F(SceneLightingGPU, FogIsThickestAtItsBase) {
  add_sky({}, {});
  add_square("wall", {0.0f, 0.0f, -5.0f}, 5.0f, glowing({1.0f, 0.0f, 0.0f}, 1.0f));
  auto component = EVEN_FOG;
  component.height_falloff = 1.0f;
  auto fog = add_fog(component, {0.0f, -4.0f, 0.0f});

  auto frame = draw_frame();
  EXPECT_GT(frame.at(32, 60)[2], frame.at(32, 32)[2] + 40);
  EXPECT_GT(frame.at(32, 32)[2], frame.at(32, 4)[2] + 5);

  // level with the camera it is as dense as `EVEN_FOG` straight ahead
  fog.set<TransformComponent>({});
  EXPECT_NEAR(draw_frame().at(32, 32)[0], 188, 5);
}

TEST_F(SceneLightingGPU, FogGlowsAroundTheSun) {
  add_sky({}, {});
  auto component = EVEN_FOG;
  component.density = 10.0f;
  component.albedo = glm::vec3(1.0f);
  component.ambient_intensity = 0.0f;
  component.anisotropy = 0.0f;
  component.sky_distance = 100.0f;
  auto fog = add_fog(component);
  auto sun = add_sun({0.0f, 0.0f, -1.0f}, glm::two_pi<f32>());

  // without a direction it scatters 1 / 4pi of the light, half of 1 here
  auto frame = draw_frame();
  EXPECT_TRUE(is_near(frame.at(32, 32), {188, 188, 188, 255}));
  EXPECT_TRUE(is_near(frame.at(2, 2), {188, 188, 188, 255}));

  component.anisotropy = 0.3f;
  fog.set<HeightFogComponent>(component);
  frame = draw_frame();
  EXPECT_GT(frame.at(32, 32)[0], 220);
  EXPECT_LT(frame.at(2, 2)[0], frame.at(32, 32)[0] - 10);
  sun.set<TransformComponent>({.rotation = facing({0.0f, 0.0f, 1.0f})});
  EXPECT_LT(draw_frame().at(32, 32)[0], 160);
}

// the fog finds out on the CPU how much of the sun the atmosphere lets through, a surface looks it up on the GPU
TEST_F(SceneLightingGPU, FogAndSurfacesSeeTheSameSun) {
  add_square("wall", {0.0f, 0.0f, -5.0f}, 5.0f, {1.0f, 1.0f, 1.0f});
  auto blocker = add_square("blocker", {0.0f, 0.0f, 2.0f}, 2.0f, {1.0f, 1.0f, 1.0f});
  auto component = EVEN_FOG;
  component.density = 10.0f;
  component.albedo = glm::vec3(1.0f);
  component.ambient_intensity = 0.0f;
  component.anisotropy = 0.0f;
  for (const auto height : {0.08f, 0.6f}) {
    SCOPED_TRACE(height);
    const auto direction = glm::normalize(glm::vec3(0.0f, height, 1.0f));
    blocker.set<TransformComponent>({.position = {0.0f, 7.0f * height, 2.0f}});
    auto sun = add_sun(direction, 3.0f);
    sun.add<AtmosphereComponent>();

    // only the ambient light is left on the wall behind the blocker
    const auto shadowed = draw_frame().at(32, 32);
    blocker.get_mut<MeshComponent>().cast_shadows = false;
    blocker.modified<MeshComponent>();
    const auto lit = draw_frame().at(32, 32);
    blocker.get_mut<MeshComponent>().cast_shadows = true;
    blocker.modified<MeshComponent>();
    auto fog = add_fog(component);
    const auto fogged = draw_frame().at(32, 32);
    for (auto i = 0_sz; i < 3; i++) {
      const auto illuminance = (to_linear(lit[i]) - to_linear(shadowed[i])) / direction.z;
      EXPECT_NEAR(to_linear(fogged[i]) * 4.0f, illuminance, illuminance * 0.15f + 0.02f);
    }
    // it is redder closer to the horizon
    EXPECT_GT(fogged[0], fogged[2] + (height < 0.1f ? 20 : 0));

    fog.destruct();
    sun.destruct();
  }
}

TEST_F(SceneLightingGPU, WhatIsNotOpaqueIsFoggedToo) {
  constexpr auto BLUE = Pixel{0, 0, 255, 255};
  add_sky({}, glm::vec3(1.0f));
  add_square("wall", {0.0f, 0.0f, -9.0f}, 9.0f, glowing({1.0f, 1.0f, 1.0f}, 1.0f));
  add_square("pane", {-2.0f, 0.0f, -4.0f}, 1.5f, glowing({1.0f, 0.0f, 0.0f}, 0.5f));
  add_square("glass", {2.0f, 0.0f, -4.0f}, 1.5f, clear_glass({1.0f, 1.0f, 1.0f}));
  auto component = EVEN_FOG;
  component.density = 3.0f;
  auto fog = add_fog(component);
  for (const auto is_volumetric : {false, true}) {
    SCOPED_TRACE(is_volumetric);
    component.volumetric = is_volumetric;
    fog.set<HeightFogComponent>(component);
    const auto frame = draw_frame();
    EXPECT_TRUE(is_near(frame.at(32, 32), BLUE));
    EXPECT_TRUE(is_near(frame.at(16, 32), BLUE));
    EXPECT_TRUE(is_near(frame.at(48, 32), BLUE));
  }

  // half of the pane, of which half gets here
  add_square("near pane", {0.0f, 0.0f, -5.0f}, 0.5f, glowing({1.0f, 0.0f, 0.0f}, 0.5f));
  component = EVEN_FOG;
  for (const auto is_volumetric : {false, true}) {
    SCOPED_TRACE(is_volumetric);
    component.volumetric = is_volumetric;
    fog.set<HeightFogComponent>(component);
    const auto wall = 0.5f * std::exp2(-9.0f / 5.0f);
    EXPECT_NEAR(to_linear(draw_frame().at(32, 32)[0]), wall + 0.25f, 0.02f);
  }
}

// where nothing but the ambient light reaches it, volumetric fog has the same closed form
TEST_F(SceneLightingGPU, VolumetricFogContinuesTheOther) {
  add_sky({}, glm::vec3(1.0f));
  add_square("wall", {0.0f, 0.0f, -5.0f}, 2.5f, glowing({1.0f, 0.0f, 0.0f}, 1.0f));
  auto component = EVEN_FOG;
  component.density = 0.1f;
  component.sky_distance = 20.0f;
  auto fog = add_fog(component);
  const auto expected = draw_frame();

  // the froxels end behind the wall, and then in front of it
  component.volumetric = true;
  for (const auto distance : {15.0f, 3.0f}) {
    SCOPED_TRACE(distance);
    component.volumetric_distance = distance;
    fog.set<HeightFogComponent>(component);
    for (auto i = 0; i < 3; i++) {
      const auto frame = draw_frame();
      for (const auto x : {2_u32, 20_u32, 32_u32, 44_u32}) {
        EXPECT_TRUE(is_near(frame.at(x, 32), expected.at(x, 32), 5)) << x;
      }
    }
  }

  // the same without anything to mark tiles with, and next to a frame instead of in it
  EXPECT_TRUE(is_near(draw_upload().at(32, 32), expected.at(32, 32), 5));
}

// a wall to the right keeps the sun away from everything above the camera
TEST_F(SceneLightingGPU, ShadowsFallThroughVolumetricFog) {
  add_sky({}, {});
  auto blocker = add_square("blocker", {15.0f, 15.0f, -10.0f}, 15.0f, {0.5f, 0.5f, 0.5f});
  blocker.set<TransformComponent>({
    .position = {15.0f, 15.0f, -10.0f},
    .rotation = facing({-1.0f, 0.0f, 0.0f}),
  });
  auto sun = add_sun({1.0f, 0.0f, 0.0f}, 40.0f);
  auto component = EVEN_FOG;
  component.albedo = glm::vec3(1.0f);
  component.anisotropy = 0.0f;
  component.volumetric = true;
  component.volumetric_distance = 10.0f;
  add_fog(component);

  for (auto i = 0; i < 3; i++) {
    // past the last slice there is still a sliver of the other kind, which knows of no shadows
    const auto frame = draw_frame();
    EXPECT_LT(frame.at(20, 8)[0], 8);
    EXPECT_LT(frame.at(32, 24)[0], 8);
    EXPECT_GT(frame.at(32, 40)[0], 100);
    EXPECT_GT(frame.at(20, 56)[0], 100);
  }

  sun.get_mut<LightComponent>().cast_shadows = false;
  sun.modified<LightComponent>();
  camera.set<TransformComponent>({.position = {0.0f, 0.0f, 6.0f}});
  EXPECT_GT(draw_frame().at(20, 8)[0], 100);
}

TEST_F(SceneLightingGPU, PointLightsGlowInVolumetricFog) {
  add_sky({}, {});
  auto light = add_light(
    {.type = LightComponent::LightType::Point, .color = {1.0f, 0.0f, 0.0f}, .intensity = 20.0f, .radius = 2.0f},
    {0.0f, 0.0f, -5.0f}
  );
  auto component = EVEN_FOG;
  component.albedo = glm::vec3(1.0f);
  auto fog = add_fog(component);
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), BLACK));

  component.volumetric = true;
  component.volumetric_history_weight = 0.98f;
  fog.set<HeightFogComponent>(component);
  auto frame = draw_frame();
  EXPECT_GT(frame.at(32, 32)[0], 60);
  EXPECT_TRUE(is_near({0, frame.at(32, 32)[1], frame.at(32, 32)[2], 255}, BLACK));
  EXPECT_TRUE(is_near(frame.at(4, 32), BLACK));

  // it fades instead of going out, unless the camera jumps elsewhere
  light.destruct();
  EXPECT_GT(draw_frame().at(32, 32)[0], 60);
  camera.set<TransformComponent>({.position = {0.0f, 0.0f, 50.0f}});
  draw_frame();
  camera.set<TransformComponent>({});
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), BLACK));
}

TEST_F(SceneLightingGPU, FogVolumesFillTheirBox) {
  add_sky({}, glm::vec3(1.0f));
  const auto add_volume = [this](glm::vec3 position, glm::vec3 scale, const FogVolumeComponent& component) -> auto {
    auto volume = scene->create_entity("volume", true);
    volume.set<TransformComponent>({.position = position, .scale = scale}).set<FogVolumeComponent>(component);

    return volume;
  };
  const auto dense = FogVolumeComponent{.density = 5.0f, .noise_strength = 0.0f};
  auto volume = add_volume({-3.0f, 0.0f, -6.0f}, glm::vec3(3.0f), dense);
  EXPECT_TRUE(is_near(draw_frame().at(16, 32), BLACK));

  // there only to turn it on
  auto component = HeightFogComponent{.density = 0.0f, .sky_distance = 0.0f, .volumetric = true};
  auto fog = add_fog(component);
  auto frame = draw_frame();
  EXPECT_GT(frame.at(16, 32)[0], 200);
  EXPECT_TRUE(is_near(frame.at(16, 8), BLACK));
  EXPECT_TRUE(is_near(frame.at(48, 32), BLACK));

  // glows on its own, and there is nothing inside of a flat one
  component.ambient_intensity = 0.0f;
  component.volumetric_history_weight = 0.0f;
  fog.set<HeightFogComponent>(component);
  volume.set<FogVolumeComponent>({.density = 1.0f, .emissive = {0.0f, 1.0f, 0.0f}, .noise_strength = 0.0f});
  frame = draw_frame();
  EXPECT_GT(frame.at(16, 32)[1], 200);
  EXPECT_TRUE(is_near({frame.at(16, 32)[0], 0, frame.at(16, 32)[2], 255}, BLACK));
  volume.set<TransformComponent>({.position = {-3.0f, 0.0f, -6.0f}, .scale = {3.0f, 3.0f, 0.0f}});
  EXPECT_TRUE(is_near(draw_frame().at(16, 32), BLACK));

  // the nearest are kept when there are too many
  component.ambient_intensity = 1.0f;
  fog.set<HeightFogComponent>(component);
  for (auto i = 0_u32; i < GPU::MAX_FOG_VOLUMES + 6; i++) {
    add_volume({20.0f, 0.0f, -40.0f}, glm::vec3(1.0f), dense);
  }
  volume.set<TransformComponent>({.position = {-3.0f, 0.0f, -6.0f}, .scale = glm::vec3(3.0f)});
  volume.set<FogVolumeComponent>(dense);
  EXPECT_GT(draw_frame().at(16, 32)[0], 200);
}

TEST_F(SceneLightingGPU, TheWindMovesTheNoiseInFog) {
  add_sky({}, glm::vec3(1.0f));
  add_fog({.density = 0.0f, .sky_distance = 0.0f, .volumetric = true, .volumetric_history_weight = 0.0f});
  auto volume = scene->create_entity("volume");
  volume.set<TransformComponent>({.position = {0.0f, 0.0f, -8.0f}, .scale = glm::vec3(8.0f)});
  volume.set<FogVolumeComponent>({.density = 1.0f, .noise_scale = 2.0f, .noise_strength = 1.0f, .wind = {}});
  const auto difference = [](const Frame& a, const Frame& b) -> i32 {
    auto sum = 0;
    for (auto i = 0_sz; i < a.pixels.size(); i++) {
      sum += std::abs(a.pixels[i][0] - b.pixels[i][0]);
    }

    return sum / static_cast<i32>(a.pixels.size());
  };

  // every frame looks at another spot of the froxels, and 64 frames later at the same one again
  const auto draw_same_spot = [this](const Timestep& step = App::get_timestep()) -> Frame {
    App::get_rendercontext().num_frames += 63;
    return draw_frame(step);
  };
  const auto first = draw_frame();
  EXPECT_LE(difference(draw_same_spot(), first), 1);
  EXPECT_LE(difference(draw_same_spot(Timestep(1000.0)), first), 1);
  volume.get_mut<FogVolumeComponent>().wind = {2.0f, 0.0f, 0.0f};
  EXPECT_GT(difference(draw_same_spot(), first), 10);
}

TEST_F(SceneLightingGPU, TheSunCastsShadows) {
  auto caster = add_wall_and_caster({2.0f, 0.0f, -3.0f}, 1.0f);
  auto sun = add_sun({1.0f, 0.0f, 1.0f}, glm::pi<f32>());

  auto frame = draw_frame();
  EXPECT_TRUE(is_near(frame.at(32, 32), BLACK));
  EXPECT_GT(frame.at(32, 18)[0], 100);
  EXPECT_GT(frame.at(18, 32)[0], 100);
  // the caster itself
  EXPECT_GT(frame.at(53, 32)[0], 100);

  caster.set<TransformComponent>({.position = {2.0f, 2.0f, -3.0f}});
  frame = draw_frame();
  EXPECT_GT(frame.at(32, 32)[0], 100);
  EXPECT_TRUE(is_near(frame.at(32, 19), BLACK));

  caster.get_mut<MeshComponent>().cast_shadows = false;
  caster.modified<MeshComponent>();
  EXPECT_GT(draw_frame().at(32, 19)[0], 100);

  caster.get_mut<MeshComponent>().cast_shadows = true;
  caster.modified<MeshComponent>();
  EXPECT_TRUE(is_near(draw_frame().at(32, 19), BLACK));

  sun.get_mut<LightComponent>().cast_shadows = false;
  sun.modified<LightComponent>();
  EXPECT_GT(draw_frame().at(32, 19)[0], 100);

  sun.get_mut<LightComponent>().cast_shadows = true;
  sun.modified<LightComponent>();
  EXPECT_TRUE(is_near(draw_frame().at(32, 19), BLACK));

  // straight at the wall, right behind the caster
  sun.set<TransformComponent>({.rotation = facing({0.0f, 0.0f, 1.0f})});
  frame = draw_frame();
  EXPECT_GT(frame.at(32, 19)[0], 100);
  EXPECT_TRUE(is_near(frame.at(42, 19), BLACK));

  sun.set<TransformComponent>({.rotation = facing({1.0f, 0.0f, 1.0f})});
  EXPECT_TRUE(is_near(draw_frame().at(32, 19), BLACK));
  caster.destruct();
  EXPECT_GT(draw_frame().at(32, 19)[0], 100);

  // turning into a smaller one leaves nothing behind around it
  caster = add_square("caster", {2.0f, 2.0f, -3.0f}, 1.5f, {0.5f, 0.5f, 0.5f});
  EXPECT_TRUE(is_near(draw_frame().at(28, 19), BLACK));
  auto small = add_square("small", {100.0f, 0.0f, 0.0f}, 0.01f, {0.5f, 0.5f, 0.5f});
  caster.set<MeshComponent>(small.get<MeshComponent>());
  EXPECT_GT(draw_frame().at(28, 19)[0], 100);
}

// the pages of a clipmap are used again on its other side once the camera leaves, and this far away is the same page
TEST_F(SceneLightingGPU, ShadowsDontFollowTheCamera) {
  constexpr auto FAR_AWAY = glm::vec3(1280.0f, 0.0f, 0.0f);
  add_wall_and_caster({2.0f, 2.0f, -3.0f}, 1.0f);
  add_square("far wall", FAR_AWAY + glm::vec3(0.0f, 0.0f, -5.0f), 5.0f, {0.5f, 0.5f, 0.5f});
  add_sun({0.0f, 0.0f, 1.0f}, glm::pi<f32>());
  for (auto i = 0; i < 2; i++) {
    camera.set<TransformComponent>({});
    EXPECT_TRUE(is_near(draw_frame().at(42, 19), BLACK));
    camera.set<TransformComponent>({.position = FAR_AWAY});
    EXPECT_GT(draw_frame().at(42, 19)[0], 100);
  }
}

// the light is 3 units in front of the wall and the caster halfway between them
TEST_F(SceneLightingGPU, PointAndSpotLightsCastShadows) {
  auto caster = add_wall_and_caster({1.0f, 0.0f, -3.5f}, 0.4f);
  const auto point = LightComponent{
    .type = LightComponent::LightType::Point,
    .color = glm::vec3(1.0f),
    .intensity = 100.0f,
    .radius = 20.0f,
  };
  const auto spot = LightComponent{
    .type = LightComponent::LightType::Spot,
    .color = glm::vec3(1.0f),
    .intensity = 100.0f,
    .radius = 20.0f,
    .outer_cone_angle = glm::radians(50.0f),
    .inner_cone_angle = glm::radians(45.0f),
  };
  for (const auto& component : {point, spot}) {
    SCOPED_TRACE(std::to_underlying(component.type));
    caster.set<TransformComponent>({.position = {1.0f, 0.0f, -3.5f}});
    auto light = add_light(component, {2.0f, 0.0f, -2.0f}, {-2.0f, 0.0f, -3.0f});
    auto frame = draw_frame();
    EXPECT_TRUE(is_near(frame.at(32, 32), BLACK));
    EXPECT_GT(frame.at(32, 20)[0], 60);
    EXPECT_GT(frame.at(24, 32)[0], 60);

    caster.set<TransformComponent>({.position = {1.0f, 1.0f, -3.5f}});
    frame = draw_frame();
    EXPECT_GT(frame.at(32, 32)[0], 60);
    EXPECT_TRUE(is_near(frame.at(32, 19), BLACK));

    // up by one lowers the shadow by one
    light.set<TransformComponent>({.position = {2.0f, 1.0f, -2.0f}, .rotation = facing({-2.0f, 0.0f, -3.0f})});
    frame = draw_frame();
    EXPECT_GT(frame.at(32, 18)[0], 60);
    EXPECT_TRUE(is_near(frame.at(32, 26), BLACK));

    light.get_mut<LightComponent>().cast_shadows = false;
    light.modified<LightComponent>();
    EXPECT_GT(draw_frame().at(32, 26)[0], 60);

    light.get_mut<LightComponent>().cast_shadows = true;
    light.modified<LightComponent>();
    auto second_caster = add_square("second caster", {1.0f, -1.0f, -3.5f}, 0.8f, {0.5f, 0.5f, 0.5f});
    EXPECT_TRUE(is_near(draw_frame().at(32, 48), BLACK));
    second_caster.destruct();
    EXPECT_GT(draw_frame().at(32, 48)[0], 40);
    light.destruct();
  }
}

// the caster is left out of the shadow maps, so what is dark next to it was found in the depth. It ends between the
// pixels 25 and 26 and is 0.2 units in front of the wall
TEST_F(SceneLightingGPU, ContactShadowsFindWhatTheShadowMapsMiss) {
  constexpr auto SHADOWED = glm::uvec2(24, 32);
  constexpr auto OPEN = glm::uvec2(10, 32);

  auto& cvar = scene->renderer_cvar;
  cvar.cvar_contact_shadows_length.set(1.0f);
  cvar.cvar_contact_shadows_thickness.set(0.5f);
  auto caster = add_wall_and_caster({0.0f, 0.0f, -4.8f}, 1.0f);
  caster.get_mut<MeshComponent>().cast_shadows = false;
  caster.modified<MeshComponent>();

  const auto sun = LightComponent{.type = LightComponent::LightType::Directional, .intensity = glm::pi<f32>()};
  const auto point = LightComponent{
    .type = LightComponent::LightType::Point,
    .color = glm::vec3(1.0f),
    .intensity = 100.0f,
    .radius = 20.0f,
  };
  for (const auto& component : {sun, point}) {
    SCOPED_TRACE(std::to_underlying(component.type));
    // both light the wall from the right
    auto light = add_light(component, {3.0f, 0.0f, -4.0f}, {2.0f, 0.0f, 1.0f});
    const auto without = draw_frame();
    const auto lit = without.at(SHADOWED.x, SHADOWED.y);
    EXPECT_GT(lit[0], 60);

    light.set<ContactShadowsComponent>({});
    const auto full = draw_frame();
    EXPECT_TRUE(is_near(full.at(SHADOWED.x, SHADOWED.y), BLACK));
    EXPECT_TRUE(is_near(full.at(OPEN.x, OPEN.y), without.at(OPEN.x, OPEN.y)));
    EXPECT_TRUE(is_near(full.at(32, 32), without.at(32, 32)));

    light.set<ContactShadowsComponent>({.strength = 0.5f});
    const auto half = draw_frame().at(SHADOWED.x, SHADOWED.y);
    EXPECT_GT(half[0], 30);
    EXPECT_LT(half[0], lit[0] - 10);

    light.set<ContactShadowsComponent>({});
    cvar.cvar_contact_shadows_enabled.set(0);
    EXPECT_TRUE(is_near(draw_frame().at(SHADOWED.x, SHADOWED.y), lit));
    cvar.cvar_contact_shadows_enabled.set(1);

    // a light without shadows has none of these either
    light.get_mut<LightComponent>().cast_shadows = false;
    light.modified<LightComponent>();
    EXPECT_TRUE(is_near(draw_frame().at(SHADOWED.x, SHADOWED.y), lit));
    light.destruct();
  }
}

TEST_F(SceneLightingGPU, ContactShadowsWorkForAnOrthographicCamera) {
  auto& cvar = scene->renderer_cvar;
  cvar.cvar_contact_shadows_length.set(1.0f);
  cvar.cvar_contact_shadows_thickness.set(0.5f);
  camera.set<CameraComponent>({.projection = CameraComponent::Orthographic, .zoom = 5.0f});
  auto caster = add_wall_and_caster({0.0f, 0.0f, -4.8f}, 1.0f);
  caster.get_mut<MeshComponent>().cast_shadows = false;
  caster.modified<MeshComponent>();
  auto sun = add_sun({2.0f, 0.0f, 1.0f}, glm::pi<f32>());

  const auto without = draw_frame();
  EXPECT_GT(without.at(24, 32)[0], 60);
  sun.set<ContactShadowsComponent>({});
  const auto with = draw_frame();
  EXPECT_TRUE(is_near(with.at(24, 32), BLACK));
  EXPECT_TRUE(is_near(with.at(10, 32), without.at(10, 32)));
}

// pages stay for as long as nothing moves in them, which must never show
TEST_F(SceneLightingGPU, CachedShadowsLookLikeFreshOnes) {
  auto caster = add_wall_and_caster({2.0f, 0.0f, -3.0f}, 0.5f);
  auto sun = add_sun({1.0f, 0.0f, 1.0f}, glm::pi<f32>());
  auto light = add_light(
    {
      .type = LightComponent::LightType::Point,
      .color = {1.0f, 0.0f, 0.0f},
      .intensity = 100.0f,
      .radius = 20.0f,
    },
    {-3.0f, 0.0f, -2.0f}
  );

  auto& cvar = scene->renderer_cvar;
  const auto place = [](flecs::entity entity, glm::vec3 position) {
    entity.set<TransformComponent>({.position = position});
  };
  const auto run = [&](bool is_fresh) -> std::vector<Frame> {
    cvar.cvar_vsm_force_invalidate.set(is_fresh ? 1 : 0);
    place(camera, {0.0f, 0.0f, 0.0f});
    place(caster, {2.0f, 0.0f, -3.0f});
    place(light, {-3.0f, 0.0f, -2.0f});
    sun.set<TransformComponent>({.rotation = facing({1.0f, 0.0f, 1.0f})});

    auto frames = std::vector<Frame>();
    frames.push_back(draw_frame());
    // across the pages of every clipmap that is on screen, there and back
    for (const auto x : {0.1f, 0.4f, 1.5f, 3.0f, 2.0f, -1.0f, 0.0f}) {
      place(camera, {x, x * 0.5f, 0.0f});
      frames.push_back(draw_frame());
    }

    place(caster, {1.0f, 0.5f, -3.0f});
    frames.push_back(draw_frame());
    // moves where no shadow is drawn
    cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::Albedo));
    place(caster, {1.0f, -1.0f, -3.0f});
    draw_frame();
    cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::None));
    frames.push_back(draw_frame());

    place(caster, {2.0f, 1.0f, -3.0f});
    frames.push_back(draw_upload());
    frames.push_back(draw_frame());

    place(light, {-3.0f, 2.0f, -2.0f});
    frames.push_back(draw_frame());
    sun.set<TransformComponent>({.rotation = facing({1.0f, 1.0f, 1.0f})});
    frames.push_back(draw_frame());
    sun.disable();
    frames.push_back(draw_frame());
    place(caster, {2.0f, -1.0f, -3.0f});
    frames.push_back(draw_frame());
    sun.enable();
    frames.push_back(draw_frame());
    light.disable();
    frames.push_back(draw_frame());
    light.enable();
    frames.push_back(draw_frame());

    return frames;
  };

  const auto cached = run(false);
  const auto fresh = run(true);
  ASSERT_EQ(cached.size(), fresh.size());
  for (auto i = 0_sz; i < cached.size(); i++) {
    auto different = 0;
    for (auto pixel = 0_sz; pixel < cached[i].pixels.size(); pixel++) {
      different += is_near(cached[i].pixels[pixel], fresh[i].pixels[pixel]) ? 0 : 1;
    }
    EXPECT_EQ(different, 0) << "in frame " << i;
  }
}

// the page views show whether a page was drawn in the same frame in green, next to memory in red and visible in blue
TEST_F(SceneLightingGPU, OnlyShadowsThatChangedAreDrawnAgain) {
  constexpr auto DRAWN = Pixel{255, 255, 255, 255};
  constexpr auto KEPT = Pixel{255, 0, 255, 255};
  const auto count = [](const Frame& frame, Pixel color) -> i64 {
    return std::ranges::count(frame.pixels, color);
  };

  auto caster = add_wall_and_caster({2.0f, 0.0f, -3.0f}, 0.5f);
  add_sun({1.0f, 0.0f, 1.0f}, glm::pi<f32>());
  add_light(
    {.type = LightComponent::LightType::Point, .color = glm::vec3(1.0f), .intensity = 100.0f, .radius = 20.0f},
    {0.0f, 0.0f, -2.0f}
  );
  for (const auto view : {GPU::DebugView::RMVSM, GPU::DebugView::RMVSMPointSpot}) {
    SCOPED_TRACE(std::to_underlying(view));
    scene->renderer_cvar.cvar_debug_view.set(std::to_underlying(view));
    scene->renderer_cvar.cvar_vsm_force_invalidate.set(1);
    auto frame = draw_frame();
    EXPECT_GT(count(frame, DRAWN), 0);
    EXPECT_EQ(count(frame, KEPT), 0);

    scene->renderer_cvar.cvar_vsm_force_invalidate.set(0);
    frame = draw_frame();
    EXPECT_EQ(count(frame, DRAWN), 0);
    const auto kept_count = count(frame, KEPT);
    EXPECT_GT(kept_count, 0);

    caster.set<TransformComponent>({.position = {2.0f, 0.5f, -3.0f}});
    frame = draw_frame();
    EXPECT_LT(count(frame, KEPT), kept_count);
    // a page of the sun is about as large as the frame, so the caster is in all of them
    if (view == GPU::DebugView::RMVSMPointSpot) {
      EXPECT_GT(count(frame, KEPT), 0);
    }
    EXPECT_EQ(count(draw_frame(), DRAWN), 0);

    caster.set<TransformComponent>({.position = {2.0f, 0.0f, -3.0f}});
    draw_frame();
  }
}

TEST_F(SceneLightingGPU, TheShadowViewsShowThePagesOfWhatIsLit) {
  add_wall_and_caster({2.0f, 0.0f, -3.0f}, 0.5f);
  auto& debug_view = scene->renderer_cvar.cvar_debug_view;
  camera.set<TransformComponent>({.position = {0.0f, 0.0f, 3.0f}});

  // without a shadow there are no pages, and it stays the lit scene
  debug_view.set(std::to_underlying(GPU::DebugView::RMVSM));
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), BLACK));

  auto sun = add_sun({1.0f, 0.0f, 1.0f}, glm::pi<f32>());
  auto frame = draw_frame();
  EXPECT_FALSE(is_near(frame.at(20, 20), BLACK));
  EXPECT_EQ(frame.at(2, 2), BLACK);
  sun.destruct();

  add_light(
    {.type = LightComponent::LightType::Point, .color = glm::vec3(1.0f), .intensity = 100.0f, .radius = 20.0f},
    {0.0f, 0.0f, -2.0f}
  );
  debug_view.set(std::to_underlying(GPU::DebugView::RMVSMPointSpot));
  frame = draw_frame();
  EXPECT_FALSE(is_near(frame.at(20, 20), BLACK));
  EXPECT_EQ(frame.at(2, 2), BLACK);
}

// the cells of the light grid list lights that only reach a part of them, and nothing asks for pages outside of that
TEST_F(SceneLightingGPU, ThePointAndSpotViewIgnoresLightsThatDontReach) {
  add_sky({}, {});
  add_square("wall", {0.0f, 0.0f, -5.0f}, 5.0f, {0.5f, 0.5f, 0.5f});
  const auto draw_view = [this](GPU::DebugView view) -> Frame {
    scene->renderer_cvar.cvar_debug_view.set(std::to_underlying(view));
    return draw_frame();
  };

  auto light = LightComponent{.type = LightComponent::LightType::Point, .color = glm::vec3(1.0f), .intensity = 1000.0f};
  light.radius = 2.0f;
  auto spot = LightComponent{light};
  spot.type = LightComponent::LightType::Spot;
  spot.radius = 20.0f;
  spot.outer_cone_angle = glm::radians(30.0f);
  spot.inner_cone_angle = glm::radians(25.0f);
  // the last one lights the back of the wall
  for (const auto& [component, z] : {std::pair(light, -4.0f), std::pair(spot, -2.0f), std::pair(light, -5.5f)}) {
    SCOPED_TRACE(fmt::format("type {}, z {}", std::to_underlying(component.type), z));
    auto entity = add_light(component, {0.0f, 0.0f, z});
    const auto lit = draw_view(GPU::DebugView::None);
    const auto pages = draw_view(GPU::DebugView::RMVSMPointSpot);
    auto num_lit = 0;
    auto num_different = 0;
    for (auto i = 0_sz; i < pages.pixels.size(); i++) {
      const auto pixel = pages.pixels[i];
      // dark gray is where no light is
      const auto has_page = pixel[0] != pixel[1] || pixel[1] != pixel[2] || pixel[0] > 128;
      // dithering alone gets to 1
      const auto is_lit = lit.pixels[i][0] > 4;
      num_lit += is_lit;
      num_different += has_page != is_lit;
      EXPECT_FALSE(pixel[0] > 250 && pixel[2] < 5) << "a page is missing at " << i % SIZE << ", " << i / SIZE;
    }
    EXPECT_EQ(num_lit > 0, z > -5.0f);
    // the last bit of light at the edges is too dark to be seen
    EXPECT_LE(num_different, num_lit / 20);
    entity.destruct();
  }
}

// draws more pixels than the other tests, because those decide how detailed the shadow maps are
class SceneLargeFrameGPU : public SceneLightingGPU {
protected:
  constexpr static auto LARGE_SIZE = 1024_u32;
  // how much wider the edge of a shadow may be a few percent further away
  constexpr static auto MAX_EDGE_GROWTH = 1.15f;

  gir::Buffer large_readback = {};

  void SetUp() override {
    SceneLightingGPU::SetUp();
    if (IsSkipped() || HasFatalFailure()) {
      return;
    }

    const auto buffer = App::get_rendercontext().allocator().allocate_buffer({
      .size = LARGE_SIZE * LARGE_SIZE * sizeof(Pixel),
      .usage = gir::BufferUsage::TransferDst,
      .location = gir::MemoryLocation::GpuToCpu,
      .name = "large scene readback",
    });
    ASSERT_TRUE(buffer);
    large_readback = *buffer;
    add_sky({}, {});
  }

  void TearDown() override {
    if (!large_readback.is_null()) {
      App::get_rendercontext().free(large_readback);
    }
    SceneLightingGPU::TearDown();
  }

  auto draw_large(GPU::DebugView view) -> std::vector<Pixel> {
    auto& context = App::get_rendercontext();
    scene->renderer_cvar.cvar_debug_view.set(std::to_underlying(view));
    App::mod<AssetManager>().commit();
    scene->runtime_update(App::get_timestep());

    auto module = context.begin_frame();
    EXPECT_TRUE(module);
    const auto target = module->transient_image({
      .extent = {LARGE_SIZE, LARGE_SIZE, 1},
      .format = gir::Format::RGBA8Srgb,
      .usage = gir::ImageUsage::ColorAttachment | gir::ImageUsage::TransferSrc | gir::ImageUsage::TransferDst,
      .name = "large scene target",
    });
    const auto size = glm::ivec2(LARGE_SIZE);
    scene->render(*module, target, {}, size, size, true);
    const auto copy = module->import_buffer(large_readback, gir::Access::None);
    module->copy_image_to_buffer(target, copy);
    context.leave_at(copy, gir::Access::HostRead);
    const auto swapchain_image = context.acquire_next_image(*module);
    module->clear(swapchain_image, gir::ClearValue::color(0.0f, 0.0f, 0.0f, 1.0f));
    context.end_frame(std::move(*module), swapchain_image);
    context.wait_idle();

    auto pixels = std::vector<Pixel>(LARGE_SIZE * LARGE_SIZE);
    EXPECT_TRUE(large_readback.read(0, std::span(reinterpret_cast<u8*>(pixels.data()), pixels.size() * sizeof(Pixel))));

    return pixels;
  }

  // how many pixels a shadow takes to get from light to dark, across the middle column and over all of `rows`
  static auto measure_edge(std::span<const Pixel> pixels, u32 first_row, u32 num_rows, u32 reach) -> f32 {
    auto columns = std::vector<f32>(reach * 2);
    for (auto y = first_row; y < first_row + num_rows; y++) {
      for (auto x = 0_u32; x < columns.size(); x++) {
        columns[x] += static_cast<f32>(pixels[y * LARGE_SIZE + LARGE_SIZE / 2 - reach + x][0]);
      }
    }

    const auto [dark, light] = std::ranges::minmax(columns);
    auto width = 0.0f;
    for (const auto column : columns) {
      const auto lit = (column - dark) / std::max(light - dark, 1.0f);
      width += 4.0f * lit * (1.0f - lit);
    }

    return width;
  }
};

// the filter used to be as wide as a few texels of the clipmap or the mip, which are twice as large in the next one
TEST_F(SceneLargeFrameGPU, ShadowsDontShowWhereTheirResolutionChanges) {
  // out of view, and the light comes from the same side, so that the shadow begins in the middle of the wall
  add_square("wall", {}, 20.0f, {0.5f, 0.5f, 0.5f});
  add_square("caster", {27.0f, 0.0f, 12.0f}, 15.0f, {0.5f, 0.5f, 0.5f});

  for (const auto is_sun : {true, false}) {
    SCOPED_TRACE(is_sun ? "sun" : "spot light");
    const auto light = is_sun ? add_sun({1.0f, 0.0f, 1.0f}, 2.0f)
                              : add_light(
                                  {.type = LightComponent::LightType::Spot,
                                   .color = glm::vec3(1.0f),
                                   .intensity = 500.0f,
                                   .radius = 60.0f,
                                   .outer_cone_angle = glm::radians(10.0f),
                                   .inner_cone_angle = glm::radians(9.0f)},
                                  {16.0f, 0.0f, 16.0f},
                                  {-1.0f, 0.0f, -1.0f}
                                );
    auto previous = 0.0f;
    for (auto distance = 6.0f; distance < 45.0f; distance *= 1.02f) {
      camera.set<TransformComponent>({.position = {0.0f, 0.0f, distance}}).set<CameraComponent>({.fov = 20.0f});
      const auto width = measure_edge(draw_large(GPU::DebugView::None), LARGE_SIZE / 2 - 32, 64, 24);
      if (previous > 0.0f) {
        EXPECT_LT(width, previous * MAX_EDGE_GROWTH) << "at " << distance;
      }
      previous = width;
    }
    light.destruct();
  }
}

TEST_F(SceneLargeFrameGPU, ShadowsOnTheGroundStaySharp) {
  constexpr auto EYE_HEIGHT = 1.7f;
  constexpr auto FOV = 45.0f;

  auto ground = add_square("ground", {0.0f, 0.0f, 0.0f}, 100.0f, {0.5f, 0.5f, 0.5f});
  ground.set<TransformComponent>({.rotation = facing({0.0f, -1.0f, 0.0f})});
  // its upper edge casts the shadow, along the view and into the middle of it
  auto caster = add_square("caster", {12.0f, -88.0f, 0.0f}, 100.0f, {0.5f, 0.5f, 0.5f});
  caster.set<TransformComponent>({.position = {12.0f, -88.0f, 0.0f}, .rotation = facing({-1.0f, 0.0f, 0.0f})});
  add_sun({1.0f, 1.0f, 0.0f}, 2.0f);
  camera.set<TransformComponent>({.position = {0.0f, EYE_HEIGHT, 0.0f}}).set<CameraComponent>({.fov = FOV});

  draw_large(GPU::DebugView::None);
  const auto pixels = draw_large(GPU::DebugView::None);
  const auto to_row = [](f32 distance) -> u32 {
    const auto slope = EYE_HEIGHT / distance / std::tan(glm::radians(FOV) * 0.5f);
    return static_cast<u32>((slope + 1.0f) * 0.5f * static_cast<f32>(LARGE_SIZE));
  };
  auto previous = 0.0f;
  for (auto distance = 5.0f; distance < 40.0f; distance *= 1.04f) {
    const auto last = to_row(distance);
    const auto first = to_row(distance * 1.04f);
    const auto width = measure_edge(pixels, first, last - first + 1, 100);
    if (previous > 0.0f) {
      EXPECT_LT(width, previous * MAX_EDGE_GROWTH) << "at " << distance;
    }
    // the ground gets longer and longer behind a pixel, but not any wider
    EXPECT_LT(width, 25.0f) << "at " << distance;
    EXPECT_GT(width, 1.0f) << "at " << distance;
    previous = width;
  }
}

// a wall that no light should reach
class SceneManyLightsGPU : public SceneLargeFrameGPU {
protected:
  // what is too much for one frame is spread over the next ones
  constexpr static auto SETTLE_FRAMES = 12;
  // all of it is between the wall and the lights
  constexpr static auto BLOCKER_X = 6.0f;

  std::vector<flecs::entity> lights = {};

  void SetUp() override {
    SceneLargeFrameGPU::SetUp();
    if (IsSkipped() || HasFatalFailure()) {
      return;
    }

    add_square("wall", {0.0f, 0.0f, -5.0f}, 5.0f, {0.5f, 0.5f, 0.5f});
  }

  auto settle(GPU::DebugView view) -> void {
    for (auto i = 0; i < SETTLE_FRAMES; i++) {
      draw_large(view);
    }
  }

  auto add_lights(u32 count) -> void {
    while (lights.size() < count) {
      const auto index = static_cast<u32>(lights.size());
      const auto position = glm::vec3(
        8.0f,
        static_cast<f32>(index % 8) * 0.5f - 1.75f,
        static_cast<f32>(index / 8) * 0.25f - 3.0f
      );
      lights.push_back(add_light(
        {.type = LightComponent::LightType::Point, .color = glm::vec3(1.0f), .intensity = 100.0f, .radius = 30.0f},
        position
      ));
    }
  }

  // red or yellow in the view of the pages
  static auto count_missing_pages(std::span<const Pixel> pixels) -> i64 {
    return std::ranges::count_if(pixels, [](const Pixel& pixel) -> bool { return pixel[0] > 250 && pixel[2] < 5; });
  }

  static auto count_lit(std::span<const Pixel> pixels) -> i64 {
    // everything is gray. `is_near` takes seconds for this many pixels
    return std::ranges::count_if(pixels, [](const Pixel& pixel) -> bool { return pixel[0] > 4; });
  }
};

// a page that found no memory lets its light through the blocker
TEST_F(SceneManyLightsGPU, ShadowsGetCoarserInsteadOfLost) {
  auto blocker = add_square("blocker", {BLOCKER_X, 0.0f, -5.0f}, 15.0f, {0.5f, 0.5f, 0.5f});
  blocker.set<TransformComponent>({.position = {BLOCKER_X, 0.0f, -5.0f}, .rotation = facing({-1.0f, 0.0f, 0.0f})});

  // the view shows the borders of the pages of the first light
  add_lights(1);
  draw_large(GPU::DebugView::RMVSMPointSpot);
  const auto finest = draw_large(GPU::DebugView::RMVSMPointSpot);

  add_lights(GPU::MAX_SHADOW_POINT_LIGHTS);
  EXPECT_GT(count_missing_pages(draw_large(GPU::DebugView::RMVSMPointSpot)), 0)
    << "all of them fit, this tests nothing";
  settle(GPU::DebugView::None);
  // and they stay
  for (auto i = 0; i < 3; i++) {
    EXPECT_EQ(count_lit(draw_large(GPU::DebugView::None)), 0) << "in frame " << i;
    EXPECT_EQ(count_missing_pages(draw_large(GPU::DebugView::RMVSMPointSpot)), 0) << "in frame " << i;
  }
  EXPECT_FALSE(draw_large(GPU::DebugView::RMVSMPointSpot) == finest);

  while (lights.size() > 1) {
    lights.back().destruct();
    lights.pop_back();
  }
  settle(GPU::DebugView::RMVSMPointSpot);
  EXPECT_TRUE(draw_large(GPU::DebugView::RMVSMPointSpot) == finest);
}

// there are more tiles in the shadow maps of all lights together than a frame can draw. Every one that is missing
// leaves a hole, which would stay for as long as its page does
TEST_F(SceneManyLightsGPU, ShadowsOfManyCastersAreCompletedByLaterFrames) {
  constexpr auto TILE_SIZE = 0.07f;
  constexpr auto TILE_MIN = glm::vec2(-4.2f, -4.76f);
  constexpr auto TILE_COUNT = glm::ivec2(120, 52);

  // larger than its place, so that there are no gaps between them
  const auto material = create_material({.albedo_color = {0.5f, 0.5f, 0.5f, 1.0f}});
  const auto model = create_square_model(TILE_SIZE * 0.6f, material.uuid());
  const auto rotation = facing({-1.0f, 0.0f, 0.0f});
  for (auto y = 0; y < TILE_COUNT.y; y++) {
    for (auto x = 0; x < TILE_COUNT.x; x++) {
      const auto place = TILE_MIN + glm::vec2(x, y) * TILE_SIZE;
      scene->create_entity(fmt::format("tile {} {}", x, y))
        .set<TransformComponent>({.position = {BLOCKER_X, place.x, place.y}, .rotation = rotation})
        .set<MeshComponent>({.model_uuid = model, .mesh_index = 0, .material_uuid = material});
    }
  }

  add_lights(GPU::MAX_SHADOW_POINT_LIGHTS);
  EXPECT_GT(count_missing_pages(draw_large(GPU::DebugView::RMVSMPointSpot)), 0)
    << "all of them fit, this tests nothing";
  settle(GPU::DebugView::None);
  for (auto i = 0; i < 3; i++) {
    EXPECT_EQ(count_lit(draw_large(GPU::DebugView::None)), 0) << "in frame " << i;
    EXPECT_EQ(count_missing_pages(draw_large(GPU::DebugView::RMVSMPointSpot)), 0) << "in frame " << i;
  }
}

class SceneDecalsGPU : public SceneLightingGPU {
protected:
  void SetUp() override {
    SceneLightingGPU::SetUp();
    if (IsSkipped() || HasFatalFailure()) {
      return;
    }

    show(GPU::DebugView::Albedo);
  }

  auto show(GPU::DebugView view) -> void { scene->renderer_cvar.cvar_debug_view.set(std::to_underlying(view)); }

  // a box that projects its material along -z, away from the camera
  auto add_decal(
    std::string_view name, glm::vec3 position, glm::vec3 size, const Material& surface, DecalComponent decal = {}
  ) -> flecs::entity {
    // what the tests are about has no soft edges
    decal.depth_fade = 0.0f;
    decal.material = create_material(surface);
    auto entity = scene->create_entity(std::string(name));
    entity.set<TransformComponent>({.position = position, .scale = size});
    entity.set<DecalComponent>(decal);

    return entity;
  }
};

TEST_F(SceneDecalsGPU, ADecalCoversWhatIsInItsBox) {
  // 5 away the view is 10 across, so a unit is 6.4 pixels
  add_square("near", {-2.5f, 0.0f, -5.0f}, 2.5f, {0.0f, 1.0f, 0.0f});
  add_square("far", {5.0f, 0.0f, -10.0f}, 5.0f, {0.0f, 1.0f, 0.0f});
  EXPECT_EQ(draw_frame().count(RED), 0);

  auto decal = add_decal("decal", {-2.5f, 1.0f, -5.0f}, {2.0f, 2.0f, 1.0f}, {.albedo_color = OPAQUE_RED});
  auto frame = draw_frame();
  EXPECT_EQ(frame.at(16, 26), RED);
  EXPECT_EQ(frame.at(16, 38), GREEN);
  EXPECT_EQ(frame.at(6, 26), GREEN);
  EXPECT_EQ(frame.at(26, 26), GREEN);
  EXPECT_NEAR(static_cast<f32>(frame.count(RED)), 12.8f * 12.8f, 14.0f);

  // in front of the wall instead of in it
  decal.set<TransformComponent>({.position = {-2.5f, 1.0f, -4.0f}, .scale = {2.0f, 2.0f, 1.0f}});
  EXPECT_EQ(draw_frame().count(RED), 0);

  // deep enough for both, wide enough for all of the screen
  decal.set<TransformComponent>({.position = {0.0f, 0.0f, -8.0f}, .scale = {40.0f, 40.0f, 10.0f}});
  frame = draw_frame();
  EXPECT_EQ(frame.count(GREEN), 0);
  EXPECT_EQ(frame.at(16, 32), RED);
  EXPECT_EQ(frame.at(48, 32), RED);
  EXPECT_EQ(frame.at(48, 4), BLACK);

  decal.disable();
  EXPECT_EQ(draw_frame().count(RED), 0);
}

TEST_F(SceneDecalsGPU, DecalsDrawOverEachOtherInOrder) {
  add_square("wall", {0.0f, 0.0f, -5.0f}, 5.0f, {0.0f, 1.0f, 0.0f});
  constexpr auto BOX = glm::vec3(4.0f, 4.0f, 1.0f);
  auto red = add_decal("red", {-1.0f, 0.0f, -5.0f}, BOX, {.albedo_color = OPAQUE_RED}, {.sort_order = 1});
  add_decal("blue", {1.0f, 0.0f, -5.0f}, BOX, {.albedo_color = OPAQUE_BLUE});
  EXPECT_EQ(draw_frame().at(32, 32), RED);

  red.get_mut<DecalComponent>().sort_order = -1;
  EXPECT_EQ(draw_frame().at(32, 32), BLUE);

  // half of it shows what is under it
  red.get_mut<DecalComponent>().sort_order = 1;
  red.get_mut<DecalComponent>().opacity = 0.5f;
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), {188, 0, 188, 255}));
}

TEST_F(SceneDecalsGPU, OnlyWhatADecalIsMeantForGetsIt) {
  auto wall = add_square("wall", {0.0f, 0.0f, -5.0f}, 5.0f, {0.0f, 1.0f, 0.0f});
  auto decal = add_decal(
    "decal",
    {0.0f, 0.0f, -5.0f},
    {4.0f, 4.0f, 1.0f},
    {.albedo_color = OPAQUE_RED, .emissive_color = {0.0f, 0.0f, 1.0f}, .roughness_factor = 0.0f},
    {.layer_mask = 0b10}
  );
  EXPECT_EQ(draw_frame().at(32, 32), GREEN);
  wall.set<LayerComponent>({.layer = 0b110});
  EXPECT_EQ(draw_frame().at(32, 32), RED);

  // everything about a surface can be left alone
  show(GPU::DebugView::Emissive);
  EXPECT_EQ(draw_frame().at(32, 32), BLACK);
  decal.get_mut<DecalComponent>().affect_emissive = true;
  EXPECT_EQ(draw_frame().at(32, 32), BLUE);
  show(GPU::DebugView::Roughness);
  const auto covered = draw_frame().at(32, 32);
  decal.get_mut<DecalComponent>().affect_metallic_roughness = false;
  EXPECT_GT(draw_frame().at(32, 32)[0], covered[0] + 100);
  show(GPU::DebugView::Albedo);
  decal.get_mut<DecalComponent>().affect_albedo = false;
  EXPECT_EQ(draw_frame().at(32, 32), GREEN);
}

TEST_F(SceneDecalsGPU, ADecalFadesOnWhatFacesAway) {
  add_square("wall", {0.0f, 0.0f, -5.0f}, 5.0f, {0.0f, 1.0f, 0.0f});
  auto decal = add_decal("decal", {0.0f, 0.0f, -5.0f}, glm::vec3(3.0f), {.albedo_color = OPAQUE_RED});
  const auto turn = [&decal](f32 degrees) -> void {
    decal.set<TransformComponent>({
      .position = {0.0f, 0.0f, -5.0f},
      .rotation = glm::angleAxis(glm::radians(degrees), glm::vec3(1.0f, 0.0f, 0.0f)),
      .scale = glm::vec3(3.0f),
    });
  };
  // it fades from 60 to 80 degrees
  turn(50.0f);
  EXPECT_EQ(draw_frame().at(32, 32), RED);
  turn(85.0f);
  EXPECT_EQ(draw_frame().at(32, 32), GREEN);
  turn(180.0f);
  EXPECT_EQ(draw_frame().at(32, 32), GREEN);
  turn(70.0f);
  const auto half = draw_frame().at(32, 32);
  EXPECT_GT(half[0], 100);
  EXPECT_GT(half[1], 100);
}

// every decal has its own bit in every tile, so none may end up in another's
TEST_F(SceneDecalsGPU, DrawsAsManyDecalsAsThereAre) {
  constexpr auto CELLS = 17_u32;
  add_square("wall", {0.0f, 0.0f, -5.0f}, 6.0f, {0.0f, 1.0f, 0.0f});
  for (auto index = 0_u32; index < CELLS * CELLS; index++) {
    const auto cell = glm::vec2(index % CELLS, index / CELLS);
    const auto position = glm::vec3((cell + 0.5f) / static_cast<f32>(CELLS) * 10.0f - 5.0f, -5.0f);
    add_decal(
      fmt::format("decal {}", index),
      position,
      glm::vec3(10.0f / CELLS),
      {.albedo_color = OPAQUE_RED},
      {.sort_order = static_cast<i32>(index)}
    );
  }

  // the highest ones are left out, which are at the top of the view
  const auto frame = draw_frame();
  constexpr auto DRAWN = static_cast<f32>(GPU::MAX_DECALS) / (CELLS * CELLS);
  // the view has an outline around the screen
  constexpr auto PIXELS = static_cast<f32>((SIZE - 2) * (SIZE - 2));
  EXPECT_NEAR(static_cast<f32>(frame.count(RED)) / PIXELS, DRAWN, 0.02f);
  EXPECT_NEAR(static_cast<f32>(frame.count(GREEN)) / PIXELS, 1.0f - DRAWN, 0.02f);
  EXPECT_EQ(frame.at(32, 60), RED);
  EXPECT_EQ(frame.at(32, 1), GREEN);
}

TEST_F(SceneDecalsGPU, DecalsWorkForAnyCameraAndSize) {
  show(GPU::DebugView::Emissive);
  add_square("wall", {0.0f, 0.0f, -5.0f}, 5.0f, glowing({0.0f, 1.0f, 0.0f}, 1.0f));
  add_decal("decal", {0.0f, 0.0f, -5.0f}, glm::vec3(5.0f), glowing(OPAQUE_RED, 1.0f), {.affect_emissive = true});
  camera.set<CameraComponent>({.projection = CameraComponent::Orthographic, .zoom = 5.0f});
  const auto frame = draw_frame();
  EXPECT_EQ(frame.at(32, 32), RED);
  EXPECT_EQ(frame.at(32, 4), GREEN);

  // so close to the camera that one with a perspective would have it far outside of its view
  add_square("aside", {4.0f, 0.0f, -0.5f}, 1.0f, glowing({0.0f, 1.0f, 0.0f}, 1.0f));
  add_decal("red", {4.0f, 0.0f, -0.5f}, glm::vec3(1.0f), glowing(OPAQUE_RED, 1.0f), {.affect_emissive = true});
  EXPECT_EQ(draw_frame().at(57, 32), RED);

  show(GPU::DebugView::None);
  camera.set<CameraComponent>({.fov = 90.0f});
  for (const auto size : ODD_SIZES) {
    SCOPED_TRACE(fmt::format("{}x{}", size.x, size.y));
    // the camera has the shape of the frame before
    draw_middle(size);
    EXPECT_TRUE(is_near(draw_middle(size), RED));
  }
}

class SceneSpritesGPU : public SceneLightingGPU {
protected:
  void SetUp() override {
    SceneLightingGPU::SetUp();
    if (IsSkipped() || HasFatalFailure()) {
      return;
    }

    add_sky({}, {});
  }
};

TEST_F(SceneSpritesGPU, TheNearestSpriteIsInFront) {
  add_sprite("near", {0.0f, 0.0f, -4.0f}, 2.0f, {.albedo_color = {0.0f, 1.0f, 0.0f, 1.0f}});
  add_sprite("far", {0.0f, 0.0f, -8.0f}, 12.0f, {.albedo_color = OPAQUE_RED});
  auto frame = draw_frame();
  EXPECT_TRUE(is_near(frame.at(32, 32), GREEN));
  EXPECT_TRUE(is_near(frame.at(16, 32), RED));
  EXPECT_TRUE(is_near(frame.at(48, 32), RED));
  EXPECT_TRUE(is_near(frame.at(2, 2), BLACK));

  // it blends with both, and the mesh is between them
  add_sprite("pane", {0.0f, 0.0f, -2.0f}, 2.0f, {.albedo_color = {0.0f, 0.0f, 1.0f, 0.5f}});
  add_square("mesh", {-3.0f, 0.0f, -6.0f}, 3.0f, glowing({1.0f, 1.0f, 1.0f}, 1.0f));
  frame = draw_frame();
  EXPECT_NEAR(to_linear(frame.at(32, 32)[1]), 0.5f, 0.02f);
  EXPECT_NEAR(to_linear(frame.at(32, 32)[2]), 0.5f, 0.02f);
  EXPECT_TRUE(is_near(frame.at(12, 32), Pixel{255, 255, 255, 255}));
  EXPECT_NEAR(to_linear(frame.at(20, 32)[0]), 0.5f, 0.02f);
  EXPECT_NEAR(to_linear(frame.at(20, 32)[1]), 0.5f, 0.02f);
  EXPECT_NEAR(to_linear(frame.at(44, 32)[0]), 0.5f, 0.02f);
  EXPECT_NEAR(to_linear(frame.at(44, 32)[1]), 0.0f, 0.02f);
}

// what stands lower on the screen stands closer in a 2D game that is seen from above
TEST_F(SceneSpritesGPU, TheLowestSpriteIsInFrontAtTheSameDistance) {
  auto low = add_sprite("low", {0.0f, -0.25f, -4.0f}, 2.0f, {.albedo_color = {0.0f, 1.0f, 0.0f, 1.0f}});
  add_sprite("high", {0.0f, 0.25f, -4.0f}, 2.0f, {.albedo_color = OPAQUE_RED});
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), GREEN));

  // goes by where it is and not by where its parent has it
  auto parent = scene->create_entity("parent");
  parent.set<TransformComponent>({.position = {0.0f, -5.0f, 0.0f}});
  auto lowest = add_sprite("lowest", {0.0f, 4.5f, -4.0f}, 2.0f, {.albedo_color = OPAQUE_BLUE});
  lowest.child_of(parent);
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), BLUE));

  lowest.destruct();
  low.set<TransformComponent>({.position = {0.0f, 0.5f, -4.0f}, .scale = glm::vec3(2.0f)});
  EXPECT_TRUE(is_near(draw_frame().at(32, 32), RED));
}

TEST_F(SceneSpritesGPU, ASpriteShowsAPartOfItsTexture) {
  constexpr auto CLEAR = Pixel{255, 255, 255, 0};
  constexpr auto COLUMNS = std::array{RED, GREEN, BLUE, CLEAR};
  const auto texture = create_texture(VK_FORMAT_R8G8B8A8_SRGB, 4, 1, [&COLUMNS](u32 x, u32) -> Pixel {
    return COLUMNS[x];
  });
  const auto surface = Material{
    .sampling_mode = SamplingMode::NearestClamped,
    .albedo_texture = texture.uuid(),
  };
  // two units, which are 16 pixels, for every column
  auto sprite = add_sprite("sprite", {0.0f, 0.0f, -4.0f}, 8.0f, surface);
  const auto expect_columns = [this](std::array<Pixel, 4> columns) -> void {
    const auto frame = draw_frame();
    for (auto i = 0_u32; i < columns.size(); i++) {
      EXPECT_TRUE(is_near(frame.at(i * 16 + 8, 32), columns[i])) << "column " << i;
    }
  };
  expect_columns({RED, GREEN, BLUE, BLACK});

  auto component = SpriteComponent{.flip_x = true};
  component.material = sprite.get<SpriteComponent>().material;
  sprite.set<SpriteComponent>(component);
  expect_columns({BLACK, BLUE, GREEN, RED});

  // a frame a second
  sprite.set<SpriteAnimationComponent>({.num_frames = 4, .fps = 1, .columns = 4, .frame_size = {1.0f, 1.0f}});
  expect_columns({RED, RED, RED, RED});
  for (auto i = 0; i < 6; i++) {
    draw_frame(Timestep(250.0));
  }
  expect_columns({GREEN, GREEN, GREEN, GREEN});
}

class SceneParticlesGPU : public SceneSpritesGPU {
protected:
  // sets something of every particle to the same value
  static auto add_output(ParticleGraph& graph, ParticleNodeType type, glm::vec4 value) -> void {
    graph.add_node(type, {});
    graph.nodes.back().params.assign({value});
  }

  // one that only emits what it is told to, as particles that are 1 unit wide and stay where they are
  static auto create_system(glm::vec4 color, f32 lifetime = 1000.0f) -> ParticleSystem {
    auto system = ParticleSystem{};
    system.emitter.capacity = 16;
    system.emitter.spawn_rate = 0.0f;
    system.emitter.lifetime = glm::vec2(lifetime);
    system.emitter.shape = ParticleEmissionShape::Point;
    add_output(system.spawn_graph, ParticleNodeType::SetVelocity, {});
    add_output(system.spawn_graph, ParticleNodeType::SetColor, color);

    return system;
  }

  // adds a tenth of the light there is to every pixel, so that how bright one is tells how many there are
  static auto create_countable_system(f32 lifetime = 1000.0f) -> ParticleSystem {
    auto system = create_system({1.0f, 0.0f, 0.0f, 0.1f}, lifetime);
    system.render.blend = ParticleBlendMode::Additive;

    return system;
  }

  auto count_particles(const Frame& frame) -> f32 { return to_linear(frame.at(32, 32)[0]) * 10.0f; }

  static auto load_system(const ParticleSystem& system) -> AssetHandle<ParticleSystem> {
    const auto path = std::filesystem::temp_directory_path() /
                      fmt::format("{}.oxparticle", UUID::generate_random().str());
    EXPECT_TRUE(system.write(path));

    auto& asset_man = App::mod<AssetManager>();
    const auto uuid = asset_man.create_asset(AssetType::ParticleSystem, path);
    EXPECT_TRUE(asset_man.load_asset(uuid));
    std::filesystem::remove(path);

    auto handle = AssetHandle<ParticleSystem>();
    handle.take_over(uuid);

    return handle;
  }

  auto add_emitter(glm::vec3 position, const ParticleSystem& system) -> flecs::entity {
    auto entity = scene->create_entity("emitter", true);
    entity.set<TransformComponent>({.position = position});
    entity.set<ParticleSystemComponent>({.particle_system = load_system(system)});

    return entity;
  }
};

TEST_F(SceneParticlesGPU, ParticlesMoveUntilTheyDie) {
  auto system = create_system(OPAQUE_RED, 2.0f);
  add_output(system.spawn_graph, ParticleNodeType::SetVelocity, {2.0f, 0.0f, 0.0f, 0.0f});
  auto emitter = add_emitter({0.0f, 0.0f, -4.0f}, system);
  EXPECT_TRUE(is_near(draw_frame(Timestep(500.0)).at(32, 32), BLACK));

  // 8 pixels are a unit there
  scene->emit_particle_burst(emitter, 1);
  auto frame = draw_frame(Timestep(500.0));
  EXPECT_TRUE(is_near(frame.at(40, 32), RED));
  EXPECT_TRUE(is_near(frame.at(33, 32), BLACK));
  EXPECT_TRUE(is_near(frame.at(47, 32), BLACK));

  // they stand still with the clock, and a burst waits for it too
  scene->emit_particle_burst(emitter, 1);
  frame = draw_frame();
  EXPECT_TRUE(is_near(frame.at(33, 32), BLACK));
  EXPECT_TRUE(is_near(frame.at(40, 32), RED));
  EXPECT_TRUE(is_near(frame.at(47, 32), BLACK));

  frame = draw_frame(Timestep(500.0));
  EXPECT_TRUE(is_near(frame.at(48, 32), RED));
  EXPECT_TRUE(is_near(frame.at(40, 32), RED));
  EXPECT_TRUE(is_near(frame.at(33, 32), BLACK));

  // the first one is over and the second one is about to be
  frame = draw_frame(Timestep(1250.0));
  EXPECT_TRUE(is_near(frame.at(60, 32), RED));
  EXPECT_TRUE(is_near(frame.at(52, 32), BLACK));
  frame = draw_frame(Timestep(500.0));
  for (auto x = 0_u32; x < SIZE; x++) {
    EXPECT_TRUE(is_near(frame.at(x, 32), BLACK)) << "column " << x;
  }
}

TEST_F(SceneParticlesGPU, AnEmitterFillsUpAndStartsOver) {
  auto system = create_countable_system(1.0f);
  system.emitter.capacity = 4;
  auto emitter = add_emitter({0.0f, 0.0f, -4.0f}, system);
  for (auto i = 0; i < 10; i++) {
    SCOPED_TRACE(i);
    scene->emit_particle_burst(emitter, 3);
    EXPECT_NEAR(count_particles(draw_frame(Timestep(400.0))), 3.0f, 0.2f);
    scene->emit_particle_burst(emitter, 3);
    EXPECT_NEAR(count_particles(draw_frame(Timestep(400.0))), 4.0f, 0.2f);
    // the three of the first burst end, then the one there was still room for
    EXPECT_NEAR(count_particles(draw_frame(Timestep(400.0))), 1.0f, 0.2f);
    EXPECT_NEAR(count_particles(draw_frame(Timestep(400.0))), 0.0f, 0.2f);
  }
}

TEST_F(SceneParticlesGPU, AnEmitterSpawnsAtItsRate) {
  auto system = create_countable_system();
  system.emitter.spawn_rate = 10.0f;
  auto emitter = add_emitter({0.0f, 0.0f, -4.0f}, system);
  EXPECT_NEAR(count_particles(draw_frame(Timestep(250.0))), 2.0f, 0.2f);
  // the half ones of both frames are a whole one
  EXPECT_NEAR(count_particles(draw_frame(Timestep(250.0))), 5.0f, 0.2f);

  scene->stop_particles(emitter);
  EXPECT_NEAR(count_particles(draw_frame(Timestep(250.0))), 5.0f, 0.2f);
}

TEST_F(SceneParticlesGPU, ParticlesKeepToTheirEmitter) {
  auto system = create_system({1.0f, 1.0f, 1.0f, 1.0f});
  system.parameters.push_back({.name = "color", .default_value = OPAQUE_RED});
  auto& graph = system.spawn_graph;
  const auto parameter = graph.add_node(ParticleNodeType::ReadParameter, {});
  graph.add_link(parameter, graph.add_node(ParticleNodeType::SetColor, {}), 0);
  const auto handle = load_system(system);
  const auto add = [this, &handle](f32 x) -> flecs::entity {
    auto entity = scene->create_entity("emitter", true);
    entity.set<TransformComponent>({.position = {x, 0.0f, -4.0f}});
    auto component = ParticleSystemComponent{};
    component.particle_system = handle;
    entity.set<ParticleSystemComponent>(component);

    return entity;
  };

  auto left = add(-2.0f);
  auto right = add(2.0f);
  EXPECT_TRUE(scene->set_particle_parameter(right, "color", OPAQUE_BLUE));
  const auto expect_colors = [this](Pixel left_color, Pixel middle_color, Pixel right_color) -> void {
    const auto frame = draw_frame(Timestep(10.0));
    EXPECT_TRUE(is_near(frame.at(16, 32), left_color));
    EXPECT_TRUE(is_near(frame.at(32, 32), middle_color));
    EXPECT_TRUE(is_near(frame.at(48, 32), right_color));
  };
  scene->emit_particle_burst(left, 1);
  scene->emit_particle_burst(right, 1);
  expect_colors(RED, BLACK, BLUE);

  // the others start over when one comes or goes
  auto middle = add(0.0f);
  EXPECT_TRUE(scene->set_particle_parameter(middle, "color", glm::vec4(0.0f, 1.0f, 0.0f, 1.0f)));
  for (auto entity : {left, middle, right}) {
    scene->emit_particle_burst(entity, 1);
  }
  expect_colors(RED, GREEN, BLUE);
  left.destruct();
  scene->emit_particle_burst(right, 1);
  expect_colors(BLACK, BLACK, BLUE);
}

// more of them than a group of the sort has, all in one spot of the screen
TEST_F(SceneParticlesGPU, TheNearestParticleIsInFront) {
  auto system = create_system({1.0f, 1.0f, 1.0f, 1.0f});
  system.emitter.capacity = 1000;
  system.emitter.shape = ParticleEmissionShape::Box;
  system.emitter.shape_size = {0.0f, 0.0f, 2.0f};
  // bluer from 0 at -8 to 1 at -4
  auto& graph = system.spawn_graph;
  const auto position = graph.add_node(ParticleNodeType::ReadPosition, {});
  const auto color = graph.add_node(ParticleNodeType::MultiplyAdd, {});
  graph.nodes.back().params = {glm::vec4(), glm::vec4(0.0f, 0.0f, 0.25f, 0.0f), glm::vec4(0.0f, 0.0f, 2.0f, 1.0f)};
  graph.add_link(position, color, 0);
  graph.add_link(color, graph.add_node(ParticleNodeType::SetColor, {}), 0);
  auto emitter = add_emitter({0.0f, 0.0f, -6.0f}, system);

  scene->emit_particle_burst(emitter, 700);
  EXPECT_GT(to_linear(draw_frame(Timestep(1.0)).at(32, 32)[2]), 0.95f);
  scene->emit_particle_burst(emitter, 100);
  EXPECT_GT(to_linear(draw_frame(Timestep(1.0)).at(32, 32)[2]), 0.95f);

  // from the other side
  camera.set<TransformComponent>({
    .position = {0.0f, 0.0f, -12.0f},
    .rotation = glm::angleAxis(glm::pi<f32>(), glm::vec3(0.0f, 1.0f, 0.0f)),
  });
  EXPECT_LT(to_linear(draw_frame(Timestep(1.0)).at(32, 32)[2]), 0.05f);

  // all of them are drawn without the sort too
  scene->renderer_cvar.cvar_particle_sort.set(0);
  const auto unsorted = draw_frame(Timestep(1.0));
  EXPECT_FALSE(is_near(unsorted.at(32, 32), BLACK, 0));
}

TEST_F(SceneParticlesGPU, EveryParticleIsDrawn) {
  auto system = create_countable_system();
  system.emitter.capacity = 600;
  system.spawn_graph.nodes.back().params.assign({glm::vec4(1.0f / 255.0f, 0.0f, 0.0f, 1.0f)});
  for (const auto is_sorted : {false, true}) {
    SCOPED_TRACE(is_sorted);
    system.render.sort = is_sorted;
    auto emitter = add_emitter({0.0f, 0.0f, -4.0f}, system);
    // half floats round a little of every one away
    scene->emit_particle_burst(emitter, 90);
    EXPECT_NEAR(to_linear(draw_frame(Timestep(1.0)).at(32, 32)[0]), 90.0f / 255.0f, 0.01f);
    scene->emit_particle_burst(emitter, 90);
    EXPECT_NEAR(to_linear(draw_frame(Timestep(1.0)).at(32, 32)[0]), 180.0f / 255.0f, 0.02f);
    emitter.destruct();
  }
}

TEST_F(SceneParticlesGPU, ParticlesChangeAsTheyAge) {
  auto system = create_system(OPAQUE_RED, 1.0f);
  // not the first row, to see that it is told apart from the curves
  system.curves.push_back({});
  system.gradients.push_back({.keys = {{0.0f, OPAQUE_RED}, {1.0f, OPAQUE_BLUE}}});
  auto& graph = system.update_graph;
  const auto age = graph.add_node(ParticleNodeType::ReadAge, {});
  const auto color = graph.add_node(ParticleNodeType::Gradient, {});
  graph.add_link(age, color, 0);
  graph.add_link(color, graph.add_node(ParticleNodeType::SetColor, {}), 0);
  auto emitter = add_emitter({0.0f, 0.0f, -4.0f}, system);
  scene->emit_particle_burst(emitter, 1);
  for (const auto age_after : {0.25f, 0.5f, 0.75f}) {
    const auto pixel = draw_frame(Timestep(250.0)).at(32, 32);
    EXPECT_NEAR(to_linear(pixel[0]), 1.0f - age_after, 0.03f);
    EXPECT_NEAR(to_linear(pixel[2]), age_after, 0.03f);
  }
}

TEST_F(SceneParticlesGPU, UpdateGraphsStopWithTheClock) {
  auto system = create_system(OPAQUE_RED);
  add_output(system.update_graph, ParticleNodeType::AddPosition, {1.0f, 0.0f, 0.0f, 0.0f});
  auto emitter = add_emitter({0.0f, 0.0f, -4.0f}, system);
  scene->emit_particle_burst(emitter, 1);
  EXPECT_TRUE(is_near(draw_frame(Timestep(1.0)).at(40, 32), RED));
  for (auto i = 0; i < 3; i++) {
    EXPECT_TRUE(is_near(draw_frame().at(40, 32), RED));
  }

  // one more step moves it by 8 more pixels
  const auto frame = draw_frame(Timestep(1.0));
  EXPECT_TRUE(is_near(frame.at(48, 32), RED));
  EXPECT_TRUE(is_near(frame.at(40, 32), BLACK));
}

TEST_F(SceneParticlesGPU, WhatIsInFrontHidesParticles) {
  add_square("wall", {-2.0f, 0.0f, -5.0f}, 2.0f, glowing({0.0f, 1.0f, 0.0f}, 1.0f));
  auto system = create_system(OPAQUE_RED);
  add_output(system.spawn_graph, ParticleNodeType::SetSize, glm::vec4(3.0f));
  auto far = add_emitter({0.0f, 0.0f, -6.0f}, system);
  scene->emit_particle_burst(far, 1);
  auto frame = draw_frame(Timestep(1.0));
  EXPECT_TRUE(is_near(frame.at(28, 32), GREEN));
  EXPECT_TRUE(is_near(frame.at(36, 32), RED));

  // half of the distance from the wall to where it is all there
  system.render.soft_particle_distance = 1.0f;
  auto near = add_emitter({0.0f, 0.0f, -4.5f}, system);
  scene->emit_particle_burst(near, 1);
  frame = draw_frame(Timestep(1.0));
  EXPECT_NEAR(to_linear(frame.at(30, 32)[0]), 0.5f, 0.03f);
  EXPECT_NEAR(to_linear(frame.at(30, 32)[1]), 0.5f, 0.03f);
  EXPECT_TRUE(is_near(frame.at(36, 32), RED));
}

TEST_F(SceneParticlesGPU, ParticlesBounceOffWhatTheCameraSees) {
  add_square("wall", {0.0f, 0.0f, -5.0f}, 5.0f, glowing({0.0f, 1.0f, 0.0f}, 1.0f));
  auto system = create_system(OPAQUE_RED);
  add_output(system.spawn_graph, ParticleNodeType::SetVelocity, {0.0f, 0.0f, -1.0f, 0.0f});
  for (const auto has_collision : {false, true}) {
    SCOPED_TRACE(has_collision);
    system.render.depth_collision = has_collision;
    auto emitter = add_emitter({0.0f, 0.0f, -4.5f}, system);
    scene->emit_particle_burst(emitter, 1);
    EXPECT_TRUE(is_near(draw_frame(Timestep(100.0)).at(32, 32), RED));
    auto frame = Frame();
    for (auto i = 0; i < 9; i++) {
      frame = draw_frame(Timestep(100.0));
    }
    EXPECT_TRUE(is_near(frame.at(32, 32), has_collision ? RED : GREEN));
    emitter.destruct();
  }
}

TEST_F(SceneParticlesGPU, ParticlesAreFogged) {
  add_square("wall", {0.0f, 0.0f, -10.0f}, 10.0f, glowing({}, 1.0f));
  auto fog = add_fog(EVEN_FOG);
  add_sky({}, glm::vec3(1.0f));
  auto system = create_system(OPAQUE_RED);
  const auto blended = add_emitter({-1.0f, 0.0f, -5.0f}, system);
  system.render.blend = ParticleBlendMode::Additive;
  const auto additive = add_emitter({1.0f, 0.0f, -5.0f}, system);
  scene->emit_particle_burst(blended, 1);
  scene->emit_particle_burst(additive, 1);
  for (const auto is_volumetric : {false, true}) {
    SCOPED_TRACE(is_volumetric);
    auto component = EVEN_FOG;
    component.volumetric = is_volumetric;
    fog.set<HeightFogComponent>(component);
    const auto frame = draw_frame(Timestep(1.0));
    const auto left = frame.at(25, 32);
    EXPECT_NEAR(to_linear(left[0]), 0.5f, 0.03f);
    EXPECT_NEAR(to_linear(left[2]), 0.5f, 0.03f);
    // half of its light gets here, and all of the fog in front of the wall
    const auto right = frame.at(39, 32);
    EXPECT_NEAR(to_linear(right[0]), 0.5f, 0.03f);
    EXPECT_NEAR(to_linear(right[2]), 0.75f, 0.03f);
  }
}

TEST_F(SceneParticlesGPU, ParticlesCanBeMeshes) {
  const auto model = create_square_model(0.5f, create_material({}).uuid());
  const auto material = create_material({.albedo_color = {0.0f, 1.0f, 0.0f, 1.0f}});
  auto system = create_system({1.0f, 1.0f, 1.0f, 1.0f});
  system.render.render_mode = ParticleRenderMode::Mesh;
  system.render.mesh = model.uuid();
  system.render.material = material.uuid();
  add_output(system.spawn_graph, ParticleNodeType::SetSize, glm::vec4(2.0f));
  const auto left = add_emitter({-2.0f, 0.0f, -4.0f}, system);
  const auto right = add_emitter({2.0f, 0.0f, -4.0f}, system);
  const auto billboard = add_emitter({0.0f, 0.0f, -4.0f}, create_system(OPAQUE_RED));
  for (const auto entity : {left, right, billboard}) {
    scene->emit_particle_burst(entity, 1);
  }

  // what faces to the side is a little darker than what faces up
  const auto frame = draw_frame(Timestep(1.0));
  for (const auto x : {10_u32, 16_u32, 22_u32, 42_u32, 48_u32, 54_u32}) {
    EXPECT_NEAR(to_linear(frame.at(x, 32)[1]), 0.8f, 0.02f) << "column " << x;
    EXPECT_LE(frame.at(x, 32)[0], 3) << "column " << x;
  }
  EXPECT_TRUE(is_near(frame.at(32, 32), RED));
  EXPECT_TRUE(is_near(frame.at(26, 32), BLACK));
  EXPECT_TRUE(is_near(frame.at(38, 32), BLACK));
}

// a module of its own goes on from the frame before it, and the frame after goes on from that
TEST_F(SceneParticlesGPU, DrawsInUploadModulesOfAnySize) {
  add_sprite("sprite", {0.0f, 0.0f, -8.0f}, 40.0f, {.albedo_color = {0.0f, 0.5f, 0.0f, 1.0f}});
  auto system = create_countable_system();
  system.render.sort = true;
  system.render.depth_collision = true;
  system.render.soft_particle_distance = 0.1f;
  add_output(system.spawn_graph, ParticleNodeType::SetSize, glm::vec4(40.0f));
  auto emitter = add_emitter({0.0f, 0.0f, -4.0f}, system);
  auto count = 0.0f;
  for (const auto size : ODD_SIZES) {
    SCOPED_TRACE(fmt::format("{}x{}", size.x, size.y));
    scene->emit_particle_burst(emitter, 1);
    const auto pixel = draw_middle(size, Timestep(10.0));
    count += 1.0f;
    EXPECT_NEAR(to_linear(pixel[0]) * 10.0f, count, 0.3f);
    EXPECT_NEAR(to_linear(pixel[1]), 0.5f, 0.02f);

    scene->emit_particle_burst(emitter, 1);
    count += 1.0f;
    EXPECT_NEAR(count_particles(draw_frame(Timestep(10.0))), count, 0.3f);
  }
}

// every one of them goes on from what the one before it is still writing
TEST_F(SceneParticlesGPU, FramesGoOnWithoutWaitingForEachOther) {
  add_sprite("sprite", {0.0f, 0.0f, -8.0f}, 40.0f, {.albedo_color = {0.0f, 0.5f, 0.0f, 1.0f}});
  auto system = create_countable_system(0.35f);
  system.emitter.spawn_rate = 10.0f;
  add_emitter({0.0f, 0.0f, -4.0f}, system);
  for (auto i = 0; i < 20; i++) {
    submit_frame(Timestep(100.0), false);
  }

  // one is born every frame and lives for three of them
  EXPECT_NEAR(count_particles(draw_frame(Timestep(100.0))), 3.0f, 0.3f);
}

TEST_F(SceneParticlesGPU, ParticlesStandStillWhileTheyArentDrawn) {
  auto system = create_countable_system();
  system.emitter.spawn_rate = 10.0f;
  add_emitter({0.0f, 0.0f, -4.0f}, system);
  EXPECT_NEAR(count_particles(draw_frame(Timestep(100.0))), 1.0f, 0.2f);

  auto& cvar = scene->renderer_cvar;
  cvar.cvar_particles_enable.set(0);
  EXPECT_NEAR(count_particles(draw_frame(Timestep(100.0))), 0.0f, 0.2f);
  cvar.cvar_particles_enable.set(1);
  cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::Albedo));
  EXPECT_EQ(draw_frame(Timestep(100.0)).at(32, 32), BLACK);
  cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::None));
  EXPECT_NEAR(count_particles(draw_frame(Timestep(100.0))), 2.0f, 0.2f);
}

// draws a mesh of two squares, half a unit from their middle to an edge. The left one is held by the root of its
// skeleton, the right one by the only other bone
class SceneSkinningGPU : public SceneLightingGPU {
protected:
  constexpr static auto LEFT = glm::vec3(-2.0f, 0.0f, 0.0f);
  constexpr static auto RIGHT = glm::vec3(2.0f, 0.0f, 0.0f);

  AssetHandle<Skeleton> skeleton = {};

  void SetUp() override {
    SceneLightingGPU::SetUp();
    if (IsSkipped() || HasFatalFailure()) {
      return;
    }

    auto bones = Skeleton{};
    bones.bone_names = {"left", "right"};
    bones.parent_indices = {-1, 0};
    bones.parent_space_reference_pose = {at(LEFT), at(RIGHT - LEFT)};
    bones.inverse_bind_pose = {at(-LEFT), at(-RIGHT)};
    ASSERT_TRUE(bones.finalize());

    auto& asset_man = App::mod<AssetManager>();
    const auto uuid = asset_man.create_asset(AssetType::Skeleton);
    ASSERT_TRUE(asset_man.publish_skeleton(uuid, std::move(bones)));
    skeleton = AssetHandle<Skeleton>::from_loaded(uuid);
    ASSERT_TRUE(skeleton.is_loaded());
  }

  void TearDown() override {
    skeleton = {};
    SceneLightingGPU::TearDown();
  }

  static auto at(glm::vec3 position) -> BoneTransform {
    return BoneTransform::from_trs(position, glm::quat::wxyz(1.0f, 0.0f, 0.0f, 0.0f), 1.0f);
  }

  // takes the right square from `start` to `end` in a second, both as seen from the middle of the mesh
  auto create_clip(const BoneTransform& start, const BoneTransform& end) -> AssetHandle<AnimationClip> {
    const auto poses = std::array{at(LEFT), at(-LEFT) * start, at(LEFT), at(-LEFT) * end};
    auto clip = AnimationClip{.skeleton_uuid = skeleton.uuid(), .frame_count = 2, .duration = 1.0f};
    animation::compress_tracks(clip, poses, 2, clip.frame_count);

    auto& asset_man = App::mod<AssetManager>();
    const auto uuid = asset_man.create_asset(AssetType::Animation);
    EXPECT_TRUE(asset_man.publish_animation(uuid, std::move(clip)));

    return AssetHandle<AnimationClip>::from_loaded(uuid);
  }

  static auto create_skinned_model(const UUID& material) -> AssetHandle<Model> {
    auto positions = std::vector<glm::vec3>();
    auto normals = std::vector<glm::vec3>();
    auto texcoords = std::vector<glm::vec2>();
    auto joints = std::vector<glm::u16vec4>();
    auto weights = std::vector<glm::vec4>();
    auto indices = std::vector<u32>();
    for (const auto bone : {0_u32, 1_u32}) {
      for (const auto index : {0_u32, 1_u32, 2_u32, 0_u32, 2_u32, 3_u32}) {
        indices.push_back(static_cast<u32>(positions.size()) + index);
      }
      for (const auto corner : {glm::vec2(-1, -1), glm::vec2(1, -1), glm::vec2(1, 1), glm::vec2(-1, 1)}) {
        positions.push_back((bone == 0 ? LEFT : RIGHT) + glm::vec3(corner * 0.5f, 0.0f));
        normals.push_back({0.0f, 0.0f, 1.0f});
        texcoords.push_back(corner * 0.5f + 0.5f);
        joints.push_back({bone, 0, 0, 0});
        weights.push_back({1.0f, 0.0f, 0.0f, 0.0f});
      }
    }

    const auto joint_to_bone = std::array{0_u32, 1_u32};
    const auto inverse_bind_pose = std::array{at(-LEFT), at(-RIGHT)};
    auto mesh = build_mesh(
      {
        .positions = positions,
        .normals = normals,
        .texcoords = texcoords,
        .joints = joints,
        .weights = weights,
        .indices = indices,
      },
      {.joint_to_bone = joint_to_bone, .inverse_bind_pose = inverse_bind_pose},
      1
    );
    EXPECT_TRUE(mesh.has_value());

    auto data = ModelData{};
    data.name = "skinned";
    data.mesh_groups.push_back({.name = "Root", .mesh_indices = {0}});
    data.materials.push_back({.uuid = PackedUUID::pack(material)});
    data.skeleton.max_bone_influence_radius = mesh->max_bone_influence_radius;
    mesh->material_index = 0;
    data.meshes.push_back(std::move(*mesh));

    auto& asset_man = App::mod<AssetManager>();
    const auto model = asset_man.create_asset(AssetType::Model);
    EXPECT_TRUE(asset_man.load_asset(model, std::move(data)));

    auto handle = AssetHandle<Model>();
    handle.take_over(model);

    return handle;
  }

  // plays its clip once and then holds the last pose
  auto add_puppet(glm::vec3 position, const AssetHandle<AnimationClip>& clip, const Material& surface, f32 speed = 1.0f)
    -> flecs::entity {
    auto material = create_material(surface);
    auto model = create_skinned_model(material.uuid());

    auto puppet = scene->create_entity("puppet", true);
    puppet.set<TransformComponent>({.position = position});
    auto body = scene->create_entity("body", true).child_of(puppet);
    body.set<TransformComponent>({});
    body.set<SkinnedMeshComponent>({.skeleton_uuid = skeleton});
    body.set<MeshComponent>({
      .model_uuid = std::move(model),
      .mesh_index = 0,
      .material_uuid = std::move(material),
    });
    puppet.set<AnimatorComponent>({.clip_uuid = clip, .speed = speed, .loop = false});

    return puppet;
  }

  // in pixels, from where what is there was in the last frame. Undoes what the view does to it
  static auto motion_at(const Frame& frame, u32 x, u32 y) -> glm::vec2 {
    const auto to_pixels = [](u8 value) -> f32 {
      const auto encoded = static_cast<f32>(value) / 255.0f;
      const auto linear = encoded <= 0.04045f ? encoded / 12.92f : std::pow((encoded + 0.055f) / 1.055f, 2.4f);
      const auto squeezed = linear * 2.0f - 1.0f;
      return -squeezed / (1.0f - std::abs(squeezed));
    };
    const auto pixel = frame.at(x, y);

    return {to_pixels(pixel[0]), to_pixels(pixel[1])};
  }

  static auto expect_motion(const Frame& frame, u32 x, u32 y, glm::vec2 expected) -> void {
    // the view has 8 bits, and fewer of them the faster something is
    const auto motion = motion_at(frame, x, y);
    const auto tolerance = (glm::abs(expected) + 1.0f) * (glm::abs(expected) + 1.0f) * 0.01f;
    EXPECT_NEAR(motion.x, expected.x, tolerance.x) << "at " << x << " " << y;
    EXPECT_NEAR(motion.y, expected.y, tolerance.y) << "at " << x << " " << y;
  }

  static auto count_different(const Frame& left, const Frame& right) -> i64 {
    auto different = 0_i64;
    for (auto pixel = 0_sz; pixel < left.pixels.size(); pixel++) {
      different += is_near(left.pixels[pixel], right.pixels[pixel]) ? 0 : 1;
    }

    return different;
  }
};

TEST_F(SceneSkinningGPU, MeshesFollowTheirBones) {
  scene->renderer_cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::Albedo));
  const auto clip = create_clip(at(RIGHT), at({2.0f, 2.0f, 0.0f}));
  add_puppet({0.0f, 0.0f, -4.0f}, clip, {.albedo_color = OPAQUE_RED});

  // 8 pixels are a unit there
  auto frame = draw_frame();
  EXPECT_EQ(frame.at(16, 32), RED);
  EXPECT_EQ(frame.at(48, 32), RED);
  EXPECT_EQ(frame.at(32, 32), BLACK);
  for (const auto y : {24_u32, 16_u32, 16_u32}) {
    frame = draw_frame(Timestep(500.0));
    EXPECT_EQ(frame.at(16, 32), RED);
    EXPECT_EQ(frame.at(48, y), RED);
    EXPECT_EQ(frame.at(48, 32), BLACK);
  }
  EXPECT_EQ(draw_upload().at(48, 16), RED);
}

TEST_F(SceneSkinningGPU, APoseReachesIntoView) {
  scene->renderer_cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::Albedo));
  add_puppet({-10.0f, 0.0f, -4.0f}, create_clip(at(RIGHT), at({10.0f, 0.0f, 0.0f})), {.albedo_color = OPAQUE_RED});
  EXPECT_EQ(draw_frame().count(RED), 0);
  EXPECT_EQ(draw_frame(Timestep(1000.0)).at(32, 32), RED);
}

// the same as if every square was an entity where its bone is
TEST_F(SceneSkinningGPU, SkinnedMeshesAreDrawnLikeAnyOther) {
  const auto rotation = glm::angleAxis(0.6f, glm::normalize(glm::vec3(0.3f, 1.0f, 0.2f)));
  const auto surface = Material{.albedo_color = {0.5f, 0.5f, 0.5f, 1.0f}};
  const auto position = glm::vec3(0.0f, 0.0f, -4.0f);
  add_sky({}, {});
  add_square("wall", {0.0f, 0.0f, -6.0f}, 8.0f, {0.5f, 0.5f, 0.5f});
  add_sun({0.4f, 0.5f, 1.0f}, 2.0f);
  add_light(
    {.type = LightComponent::LightType::Point, .color = {1.0f, 0.0f, 0.0f}, .intensity = 100.0f, .radius = 20.0f},
    {-0.5f, 0.0f, -1.0f}
  );

  const auto end = BoneTransform::from_trs({1.5f, 0.5f, 0.5f}, rotation, 1.3f);
  auto puppet = add_puppet(position, create_clip(at(RIGHT), end), surface);
  draw_frame(Timestep(1000.0));
  auto& debug_view = scene->renderer_cvar.cvar_debug_view;
  const auto draw_views = [&]() -> std::vector<Frame> {
    auto frames = std::vector<Frame>();
    for (const auto view : {GPU::DebugView::None, GPU::DebugView::Normal, GPU::DebugView::GeometricNormal}) {
      debug_view.set(std::to_underlying(view));
      frames.push_back(draw_frame());
    }

    return frames;
  };
  const auto skinned = draw_views();

  puppet.destruct();
  add_square("left", position + LEFT, 0.5f, surface);
  add_square("right", position, 0.5f, surface)
    .set<TransformComponent>({
      .position = position + end.translation(),
      .rotation = rotation,
      .scale = glm::vec3(end.scale()),
    });
  const auto others = draw_views();
  for (auto view = 0_sz; view < skinned.size(); view++) {
    EXPECT_EQ(count_different(skinned[view], others[view]), 0) << "in view " << view;
    // the right one isn't just the wall behind it
    EXPECT_FALSE(is_near(skinned[view].at(46, 27), skinned[view].at(60, 60))) << "in view " << view;
  }
}

TEST_F(SceneSkinningGPU, EveryAnimatorHasItsOwnPose) {
  scene->renderer_cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::Albedo));
  const auto clip = create_clip(at(RIGHT), at({0.0f, 0.0f, 0.0f}));
  const auto red = Material{.albedo_color = OPAQUE_RED};
  auto slow = add_puppet({0.0f, 2.0f, -4.0f}, clip, red, 0.0f);
  auto medium = add_puppet({0.0f, 0.0f, -4.0f}, clip, red, 0.5f);
  add_puppet({0.0f, -2.0f, -4.0f}, clip, red);
  auto frame = draw_frame(Timestep(1000.0));
  EXPECT_EQ(frame.at(48, 16), RED);
  EXPECT_EQ(frame.at(40, 32), RED);
  EXPECT_EQ(frame.at(32, 48), RED);
  EXPECT_EQ(frame.at(48, 48), BLACK);

  // the ones that stay are moved to other places in every buffer, while they hold still
  medium.set<AnimatorComponent>({.clip_uuid = clip, .speed = 0.5f, .loop = false, .playing = false});
  slow.destruct();
  frame = draw_frame(Timestep(100.0));
  EXPECT_EQ(frame.at(48, 16), BLACK);
  EXPECT_EQ(frame.at(40, 32), RED);
  EXPECT_EQ(frame.at(32, 48), RED);

  for (auto i = 0; i < 20; i++) {
    add_puppet({0.0f, 2.0f, -4.0f}, clip, {.albedo_color = OPAQUE_BLUE}, 0.0f);
    add_square("square", {0.0f, 3.5f, -4.0f}, 0.25f, {0.0f, 1.0f, 0.0f});
    frame = draw_frame(Timestep(100.0));
    ASSERT_EQ(frame.at(48, 16), BLUE) << i;
    ASSERT_EQ(frame.at(40, 32), RED) << i;
    ASSERT_EQ(frame.at(32, 48), RED) << i;
    ASSERT_EQ(frame.at(32, 4), GREEN) << i;
  }
}

TEST_F(SceneSkinningGPU, WhatIsNotOpaqueFollowsItsBonesToo) {
  add_sky({}, {});
  add_square("wall", {0.0f, 0.0f, -5.0f}, 6.0f, glowing({0.0f, 0.0f, 1.0f}, 1.0f));
  const auto clip = create_clip(at(RIGHT), at({2.0f, 2.0f, 0.0f}));
  for (const auto& surface : {glowing({1.0f, 0.0f, 0.0f}, 0.5f), clear_glass({0.0f, 0.0f, 0.0f})}) {
    auto puppet = add_puppet({0.0f, 0.0f, -4.0f}, clip, surface);
    auto frame = draw_frame();
    EXPECT_FALSE(is_near(frame.at(48, 32), BLUE));
    EXPECT_TRUE(is_near(frame.at(48, 16), BLUE));

    frame = draw_frame(Timestep(1000.0));
    EXPECT_TRUE(is_near(frame.at(48, 32), BLUE));
    EXPECT_FALSE(is_near(frame.at(48, 16), BLUE));
    EXPECT_FALSE(is_near(frame.at(16, 32), BLUE));
    puppet.destruct();
  }
}

// a pose may leave the box of the one before it, and so may the shadow
TEST_F(SceneSkinningGPU, ShadowsFollowThePose) {
  add_sky({}, {});
  add_square("wall", {0.0f, 0.0f, -6.0f}, 8.0f, {0.5f, 0.5f, 0.5f});
  add_sun({1.0f, 0.0f, 1.0f}, glm::pi<f32>());
  add_light(
    {.type = LightComponent::LightType::Point, .color = {1.0f, 0.0f, 0.0f}, .intensity = 100.0f, .radius = 20.0f},
    {0.0f, 0.0f, -1.0f}
  );

  // neither end is where the square was made, and only the box around the first one reaches there
  const auto clip = create_clip(at({4.0f, 4.0f, 0.0f}), at({-1.0f, 0.0f, 0.0f}));
  const auto reversed_clip = create_clip(at({-1.0f, 0.0f, 0.0f}), at({4.0f, 4.0f, 0.0f}));
  const auto surface = Material{.albedo_color = {0.5f, 0.5f, 0.5f, 1.0f}};
  const auto run = [&](bool is_fresh) -> std::vector<Frame> {
    scene->renderer_cvar.cvar_vsm_force_invalidate.set(is_fresh ? 1 : 0);
    auto puppet = add_puppet({0.0f, 0.0f, -4.0f}, clip, surface);
    auto frames = std::vector<Frame>();
    frames.push_back(draw_frame());
    for (const auto step : {250.0, 250.0, 0.0, 500.0}) {
      frames.push_back(draw_frame(Timestep(step)));
    }

    // everything is rebuilt in the frame it moves in
    puppet.set<AnimatorComponent>({.clip_uuid = clip, .speed = -1.0f, .loop = false});
    add_square("square", {0.0f, 0.0f, 5.0f}, 0.25f, {0.0f, 1.0f, 0.0f});
    auto other = add_puppet({0.0f, 0.0f, 5.0f}, clip, surface);
    frames.push_back(draw_frame(Timestep(1000.0)));
    puppet.set<AnimatorComponent>({.clip_uuid = clip, .loop = false});
    other.destruct();
    frames.push_back(draw_frame(Timestep(1000.0)));

    // back to how it was made, and into a pose again
    puppet.remove<AnimatorComponent>();
    frames.push_back(draw_frame());
    puppet.set<AnimatorComponent>({.clip_uuid = reversed_clip, .loop = false});
    frames.push_back(draw_frame());
    frames.push_back(draw_frame(Timestep(1000.0)));

    // no shadow stays behind without it
    puppet.destruct();
    frames.push_back(draw_frame());

    return frames;
  };

  const auto cached = run(false);
  const auto fresh = run(true);
  for (auto i = 0_sz; i < cached.size(); i++) {
    EXPECT_EQ(count_different(cached[i], fresh[i]), 0) << "in frame " << i;
  }
}

TEST_F(SceneSkinningGPU, APoseWaitsUntilItIsDrawn) {
  scene->renderer_cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::Albedo));
  add_puppet({0.0f, 0.0f, -4.0f}, create_clip(at(RIGHT), at({2.0f, 2.0f, 0.0f})), {.albedo_color = OPAQUE_RED});
  EXPECT_EQ(draw_frame().at(48, 32), RED);

  // prepared without being drawn, and it doesn't move again
  scene->runtime_update(Timestep(1000.0));
  scene->prepare_render();
  EXPECT_EQ(draw_frame().at(48, 16), RED);

  // drawn without a camera to see it
  auto lens = camera.get<CameraComponent>();
  camera.remove<CameraComponent>();
  auto puppet = scene->world.lookup("puppet");
  const auto back = create_clip(at(RIGHT), at({0.0f, -2.0f, 0.0f}));
  puppet.set<AnimatorComponent>({.clip_uuid = back, .blend_time = 0.0f, .loop = false});
  draw_frame(Timestep(1000.0));
  camera.set<CameraComponent>(lens);
  EXPECT_EQ(draw_frame().at(32, 48), RED);
}

// 8 pixels are a unit there, and y points down on the screen
TEST_F(SceneSkinningGPU, MotionFollowsTheBones) {
  scene->renderer_cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::Motion));
  constexpr static auto STILL = glm::vec2(0.0f);
  const auto step = Timestep(125.0);
  auto puppet = add_puppet(
    {0.0f, 0.0f, -4.0f},
    create_clip(at(RIGHT), at({2.0f, 2.0f, 0.0f})),
    {.albedo_color = OPAQUE_RED}
  );
  // there is nothing it could have moved from at first
  for (auto i = 0; i < 2; i++) {
    const auto frame = draw_frame();
    expect_motion(frame, 16, 32, STILL);
    expect_motion(frame, 48, 32, STILL);
  }
  for (const auto y : {30_u32, 28_u32}) {
    const auto frame = draw_frame(step);
    expect_motion(frame, 16, 32, STILL);
    expect_motion(frame, 48, y, {0.0f, -2.0f});
  }

  // twice as far, and then no more
  expect_motion(draw_frame(Timestep(250.0)), 48, 24, {0.0f, -4.0f});
  for (auto i = 0; i < 3; i++) {
    expect_motion(draw_frame(), 48, 24, STILL);
  }
  EXPECT_FALSE(scene->skinned_mesh_instances.front().needs_skinning);

  // on top of what moves everything
  puppet.set<TransformComponent>({.position = {-0.25f, 0.0f, -4.0f}});
  auto frame = draw_frame(step);
  expect_motion(frame, 16, 32, {-2.0f, 0.0f});
  expect_motion(frame, 46, 22, {-2.0f, -2.0f});
  camera.set<TransformComponent>({.position = {-0.25f, 0.0f, 0.0f}});
  frame = draw_frame();
  expect_motion(frame, 16, 32, {2.0f, 0.0f});
  expect_motion(frame, 48, 22, {2.0f, 0.0f});
  frame = draw_frame();
  expect_motion(frame, 16, 32, STILL);
  expect_motion(frame, 48, 22, STILL);
}

// the same as if every square was an entity where its bone is
TEST_F(SceneSkinningGPU, SkinnedMeshesMoveLikeAnyOther) {
  scene->renderer_cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::Motion));
  const auto surface = Material{.albedo_color = OPAQUE_RED};
  const auto position = glm::vec3(0.0f, 0.0f, -4.0f);
  const auto axis = glm::normalize(glm::vec3(0.3f, 1.0f, 0.2f));
  const auto start = BoneTransform::from_trs({1.5f, 0.5f, 0.5f}, glm::angleAxis(0.3f, axis), 1.3f);
  const auto end = BoneTransform::from_trs({1.4f, 0.7f, 0.6f}, glm::angleAxis(0.4f, axis), 1.4f);
  const auto draw_frames = [&](const auto& move) -> std::vector<Frame> {
    auto frames = std::vector<Frame>();
    camera.set<TransformComponent>({});
    draw_frame();
    move();
    camera.set<TransformComponent>({.position = {0.1f, 0.05f, 0.1f}});
    frames.push_back(draw_frame(Timestep(1000.0)));
    frames.push_back(draw_frame());

    return frames;
  };

  auto puppet = add_puppet(position, create_clip(start, end), surface);
  const auto skinned = draw_frames([] {});
  puppet.destruct();
  add_square("left", position + LEFT, 0.5f, surface);
  auto right = add_square("right", position, 0.5f, surface);
  const auto place = [&right, &position](const BoneTransform& bone) -> void {
    right.set<TransformComponent>({
      .position = position + bone.translation(),
      .rotation = bone.rotation,
      .scale = glm::vec3(bone.scale()),
    });
  };
  place(start);
  const auto others = draw_frames([&place, &end] { place(end); });

  for (auto i = 0_sz; i < skinned.size(); i++) {
    EXPECT_EQ(count_different(skinned[i], others[i]), 0) << "in frame " << i;
  }
  EXPECT_GT(glm::length(motion_at(skinned[0], 44, 26)), 1.0f);
  expect_motion(skinned[1], 44, 26, {0.0f, 0.0f});
}

// it can only keep the picture of the last frames where it knows how something moved
TEST_F(SceneSkinningGPU, TheUpscalerFollowsTheBones) {
  auto& cvar = scene->renderer_cvar;
  cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::None));
  add_sky({}, {1.0f, 1.0f, 1.0f});
  const auto pattern = create_texture(VK_FORMAT_R8G8B8A8_UNORM, 8, 8, [](u32 x, u32 y) -> Pixel {
    // the same upside down, which one of the two models has it
    return (x + std::min(y, 7 - y)) % 2 == 0 ? Pixel{255, 255, 255, 255} : Pixel{0, 0, 0, 255};
  });
  const auto surface = Material{.albedo_color = {1.0f, 1.0f, 1.0f, 1.0f}, .albedo_texture = pattern.uuid()};
  const auto position = glm::vec3(0.0f, 0.0f, -4.0f);
  constexpr static auto END = glm::vec3(0.0f, 0.5f, 0.0f);
  const auto draw_moving = [&](const auto& move) -> Frame {
    // starts over, so both runs see the same jitter
    cvar.cvar_upscaler_backend.set(0);
    draw_frame();
    cvar.cvar_upscaler_backend.set(1);
    auto frame = Frame{};
    for (auto i = 1; i <= 12; i++) {
      move(static_cast<f32>(i) / 16.0f);
      frame = draw_frame(Timestep(1000.0 / 16.0));
    }

    return frame;
  };

  auto puppet = add_puppet(position, create_clip(at(RIGHT), at(END)), surface);
  const auto skinned = draw_moving([](f32) {});
  puppet.destruct();
  add_square("left", position + LEFT, 0.5f, surface);
  auto right = add_square("right", position + RIGHT, 0.5f, surface);
  const auto other = draw_moving([&right, &position](f32 time) {
    right.set<TransformComponent>({.position = position + glm::mix(RIGHT, END, time)});
  });
  EXPECT_LE(count_different(skinned, other), 2);
  EXPECT_GT(other.count(BLACK), 0);
}

// neither the bones nor the vertices have to be where they were in the last frame
TEST_F(SceneSkinningGPU, MotionOutlivesWhatComesAndGoes) {
  scene->renderer_cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::Motion));
  // sees the middle of the world, where something without a last frame would seem to come from
  camera.set<TransformComponent>({.position = {0.0f, 0.0f, 4.0f}});
  const auto step = Timestep(125.0);
  const auto up = create_clip(at(RIGHT), at({2.0f, 2.0f, 0.0f}));
  const auto down = create_clip(at(RIGHT), at({2.0f, -2.0f, 0.0f}));
  const auto surface = Material{.albedo_color = OPAQUE_RED};
  auto first = add_puppet({0.0f, 2.0f, 0.0f}, down, surface);
  add_puppet({0.0f, 0.0f, 0.0f}, up, surface);
  draw_frame();
  auto frame = draw_frame(step);
  expect_motion(frame, 48, 18, {0.0f, 2.0f});
  expect_motion(frame, 48, 30, {0.0f, -2.0f});

  first.destruct();
  expect_motion(draw_frame(step), 48, 28, {0.0f, -2.0f});

  // as many bones as before, in another order
  first = add_puppet({0.0f, -2.0f, 0.0f}, down, surface);
  frame = draw_frame(step);
  expect_motion(frame, 48, 26, {0.0f, -2.0f});
  expect_motion(frame, 48, 50, {0.0f, 0.0f});
  first.destruct();
  first = add_puppet({0.0f, -2.0f, 0.0f}, down, surface);
  frame = draw_frame(step);
  expect_motion(frame, 48, 24, {0.0f, -2.0f});
  expect_motion(frame, 48, 50, {0.0f, 0.0f});

  for (auto i = 0_u32; i < 3; i++) {
    add_puppet({0.0f, 20.0f, 0.0f}, down, surface);
    add_square(fmt::format("square {}", i), {-3.0f, 3.0f - static_cast<f32>(i), 0.0f}, 0.25f, {0.0f, 1.0f, 0.0f});
    frame = draw_frame(step);
    expect_motion(frame, 8, 8 + i * 8, {0.0f, 0.0f});
    expect_motion(frame, 48, 22 - i * 2, {0.0f, -2.0f});
    expect_motion(frame, 48, 52 + i * 2, {0.0f, 2.0f});
  }
}

// like anything that moves by its transform, what isn't drawn is left out
TEST_F(SceneSkinningGPU, MotionStopsWhenAPoseIsNotDrawn) {
  scene->renderer_cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::Motion));
  const auto step = Timestep(125.0);
  const auto clip = create_clip(at(RIGHT), at({2.0f, 2.0f, 0.0f}));
  auto puppet = add_puppet({0.0f, 0.0f, -4.0f}, clip, {.albedo_color = OPAQUE_RED});
  draw_frame();
  expect_motion(draw_frame(step), 48, 30, {0.0f, -2.0f});

  // prepared twice for one frame
  scene->runtime_update(step);
  scene->prepare_render();
  for (auto i = 0; i < 2; i++) {
    expect_motion(draw_frame(), 48, 28, {0.0f, 0.0f});
  }

  // drawn without a camera to see it
  auto lens = camera.get<CameraComponent>();
  camera.remove<CameraComponent>();
  draw_frame(step);
  camera.set<CameraComponent>(lens);
  draw_frame();
  for (auto i = 0; i < 2; i++) {
    expect_motion(draw_frame(), 48, 26, {0.0f, 0.0f});
  }
  expect_motion(draw_frame(step), 48, 24, {0.0f, -2.0f});

  // back to how it was made, and into the pose again
  puppet.remove<AnimatorComponent>();
  draw_frame();
  expect_motion(draw_frame(), 48, 32, {0.0f, 0.0f});
  puppet.set<AnimatorComponent>({.clip_uuid = clip, .loop = false});
  draw_frame();
  expect_motion(draw_frame(), 48, 32, {0.0f, 0.0f});
  expect_motion(draw_frame(step), 48, 30, {0.0f, -2.0f});
}

// every one of them moves the vertices the one before it may still be drawing
TEST_F(SceneSkinningGPU, FramesGoOnWithoutWaitingForEachOther) {
  add_sky({}, {0.2f, 0.2f, 0.2f});
  add_square("wall", {0.0f, 0.0f, -6.0f}, 8.0f, {0.5f, 0.5f, 0.5f});
  add_sun({0.4f, 0.5f, 1.0f}, 2.0f);
  const auto clip = create_clip(at(RIGHT), at({0.0f, 2.0f, 0.0f}));
  add_puppet({0.0f, 0.0f, -4.0f}, clip, glowing({1.0f, 0.0f, 0.0f}, 1.0f));
  add_puppet({0.0f, -2.0f, -4.0f}, clip, glowing({1.0f, 0.0f, 0.0f}, 0.5f));
  for (auto i = 0; i < 20; i++) {
    submit_frame(Timestep(50.0), false);
  }

  const auto frame = draw_frame();
  EXPECT_GT(frame.at(32, 16)[0], 250);
  EXPECT_GT(frame.at(32, 32)[0], 180);
}

// reads back what the editor's picking and its outline go by, next to the picture it belongs to
class SceneEntityIdsGPU : public SceneSkinningGPU {
protected:
  struct EntityFrame {
    Frame picture = {};
    // nobody where there is nothing
    std::vector<flecs::entity> entities = std::vector<flecs::entity>(SIZE * SIZE);

    auto at(this const EntityFrame& self, u32 x, u32 y) -> flecs::entity { return self.entities[y * SIZE + x]; }
  };

  gir::Buffer ids_readback = {};

  void SetUp() override {
    SceneSkinningGPU::SetUp();
    if (IsSkipped() || HasFatalFailure()) {
      return;
    }

    const auto buffer = App::get_rendercontext().allocator().allocate_buffer({
      .size = SIZE * SIZE * sizeof(u32),
      .usage = gir::BufferUsage::TransferDst,
      .location = gir::MemoryLocation::GpuToCpu,
      .name = "ids readback",
    });
    ASSERT_TRUE(buffer);
    ids_readback = *buffer;
    add_sky({}, {});
  }

  void TearDown() override {
    if (scene) {
      App::get_rendercontext().free(ids_readback);
    }
    SceneSkinningGPU::TearDown();
  }

  auto draw_entities(const Timestep& step = App::get_timestep()) -> EntityFrame {
    auto& context = App::get_rendercontext();
    App::mod<AssetManager>().commit();
    scene->runtime_update(step);

    auto module = context.begin_frame();
    EXPECT_TRUE(module);
    const auto target = create_target(*module);
    const auto size = glm::ivec2(SIZE);
    const auto view = scene->render(*module, target, {}, size, size, true);
    EXPECT_TRUE(view);
    const auto ids = scene->get_renderer_instance()->draw_entity_ids(*module, *view);

    const auto copy = module->import_buffer(readback, gir::Access::None);
    const auto ids_copy = module->import_buffer(ids_readback, gir::Access::None);
    module->copy_image_to_buffer(target, copy).copy_image_to_buffer(ids, ids_copy);
    context.leave_at(copy, gir::Access::HostRead);
    context.leave_at(ids_copy, gir::Access::HostRead);
    const auto swapchain_image = context.acquire_next_image(*module);
    module->clear(swapchain_image, gir::ClearValue::color(0.0f, 0.0f, 0.0f, 1.0f));
    context.end_frame(std::move(*module), swapchain_image);
    context.wait_idle();

    auto transform_indices = std::vector<u32>(SIZE * SIZE);
    EXPECT_TRUE(ids_readback.read(0, std::span(reinterpret_cast<u8*>(transform_indices.data()), ids_readback.size)));
    auto frame = EntityFrame{.picture = read_frame()};
    for (auto pixel = 0_sz; pixel < transform_indices.size(); pixel++) {
      const auto found = scene->transform_index_entities_map.find(transform_indices[pixel]);
      if (found != scene->transform_index_entities_map.end()) {
        frame.entities[pixel] = found->second;
      } else {
        EXPECT_EQ(transform_indices[pixel], ~0_u32);
      }
    }

    return frame;
  }
};

// everything has a color of its own here, so the picture tells which entity it should be
TEST_F(SceneEntityIdsGPU, EveryPixelIsOfTheEntityItShows) {
  // a sprite with holes in it
  const auto texture = create_texture(VK_FORMAT_R8G8B8A8_SRGB, 4, 4, [](u32 x, u32 y) -> Pixel {
    return (x + y) % 2 == 0 ? Pixel{0, 255, 0, 255} : Pixel{0, 255, 0, 0};
  });
  const auto holes = Material{.sampling_mode = SamplingMode::NearestClamped, .albedo_texture = texture.uuid()};
  const auto yellow = glowing({1.0f, 1.0f, 0.0f}, 1.0f);

  auto entities = std::vector<std::pair<Pixel, flecs::entity>>();
  entities.push_back({BLACK, {}});
  entities.push_back({RED, add_square("left", {-2.0f, 0.0f, -5.0f}, 1.5f, glowing({1.0f, 0.0f, 0.0f}, 1.0f))});
  entities.push_back({BLUE, add_square("right", {1.0f, 1.0f, -4.0f}, 1.5f, glowing({0.0f, 0.0f, 1.0f}, 1.0f))});
  entities.push_back({GREEN, add_sprite("holes", {0.0f, 0.0f, -4.5f}, 5.0f, holes)});
  entities.push_back(
    {{0, 255, 255, 255}, add_sprite("sprite", {-1.0f, -1.5f, -3.0f}, 2.0f, {.albedo_color = {0.0f, 1.0f, 1.0f, 1.0f}})}
  );
  entities.push_back({{255, 255, 0, 255}, add_puppet({0.0f, -2.0f, -4.0f}, create_clip(at(RIGHT), at({})), yellow)});
  // turned out of the plane of the screen, and through the one behind it
  auto tilted = add_sprite("tilted", {1.5f, -0.5f, -4.0f}, 3.0f, {.albedo_color = {1.0f, 0.0f, 1.0f, 1.0f}});
  tilted.set<TransformComponent>({
    .position = {1.5f, -0.5f, -4.0f},
    .rotation = glm::angleAxis(1.0f, glm::normalize(glm::vec3(0.4f, 1.0f, 0.1f))),
    .scale = glm::vec3(3.0f),
  });
  entities.push_back({{255, 0, 255, 255}, tilted});

  for (const auto is_culling : {true, false}) {
    scene->renderer_cvar.cvar_culling_occlusion.set(is_culling ? 1 : 0);
    for (const auto x : {0.0f, 0.37f, -0.81f}) {
      camera.set<TransformComponent>({.position = {x, x * 0.3f, x}});
      const auto frame = draw_entities(Timestep(300.0));
      for (const auto& [color, entity] : entities) {
        EXPECT_GT(frame.picture.count(color), 5) << "of " << (entity ? entity.name().c_str() : "nothing");
        auto wrong = 0;
        for (auto pixel = 0_sz; pixel < frame.entities.size(); pixel++) {
          wrong += frame.picture.pixels[pixel] == color && frame.entities[pixel] != entity ? 1 : 0;
        }
        EXPECT_EQ(wrong, 0) << "pixels of " << (entity ? entity.name().c_str() : "nothing");
      }
    }
  }
}

// with shadows what blends already has a visbuffer, without them it gets one
TEST_F(SceneEntityIdsGPU, WhatIsNotOpaqueCountsToo) {
  auto wall = add_square("wall", {0.0f, 0.0f, -6.0f}, 8.0f, {0.5f, 0.5f, 0.5f});
  // 64 pixels are 8 units there, and each of them covers a third of the next
  auto glass = add_square("glass", {-1.0f, 0.0f, -4.0f}, 1.5f, clear_glass({1.0f, 0.5f, 0.0f}));
  auto pane = add_square("pane", {1.0f, 0.0f, -4.5f}, 1.7f, glowing({1.0f, 0.0f, 0.0f}, 0.5f));
  auto lone_pane = add_square("lone pane", {0.0f, 3.0f, -4.0f}, 0.5f, glowing({1.0f, 0.0f, 0.0f}, 0.5f));
  auto hidden = add_square("hidden", {0.0f, -3.0f, -7.0f}, 0.5f, glowing({1.0f, 0.0f, 0.0f}, 0.5f));
  auto sprite = add_sprite("sprite", {-2.0f, 0.0f, -3.9f}, 0.5f, {.albedo_color = OPAQUE_RED});

  auto sun = add_sun({0.3f, 0.3f, 1.0f}, 1.0f);
  for (const auto has_shadows : {true, false}) {
    SCOPED_TRACE(has_shadows);
    auto light = sun.get<LightComponent>();
    light.cast_shadows = has_shadows;
    sun.set<LightComponent>(light);

    glass.set<TransformComponent>({.position = {-1.0f, 0.0f, -4.0f}});
    auto frame = draw_entities();
    EXPECT_EQ(frame.at(2, 60), wall);
    EXPECT_EQ(frame.at(24, 40), glass);
    EXPECT_EQ(frame.at(34, 32), glass);
    EXPECT_EQ(frame.at(46, 32), pane);
    EXPECT_EQ(frame.at(32, 8), lone_pane);
    EXPECT_EQ(frame.at(32, 46), wall);
    EXPECT_EQ(frame.at(15, 32), sprite);
    EXPECT_EQ(std::ranges::count(frame.entities, hidden), 0);

    // the pane is the nearer one now
    glass.set<TransformComponent>({.position = {-1.0f, 0.0f, -5.0f}});
    frame = draw_entities();
    EXPECT_EQ(frame.at(34, 32), pane);
    EXPECT_EQ(frame.at(24, 40), glass);
  }
}

TEST_F(SceneEntityIdsGPU, ADebugViewHasWhatItShows) {
  auto square = add_square("square", {-2.0f, 0.0f, -4.0f}, 1.0f, {1.0f, 0.0f, 0.0f});
  auto sprite = add_sprite("sprite", {2.0f, 0.0f, -4.0f}, 2.0f, {.albedo_color = OPAQUE_RED});
  auto glass = add_square("glass", {-2.0f, 0.0f, -3.0f}, 0.3f, clear_glass({1.0f, 1.0f, 1.0f}));
  add_square("pane", {0.0f, 2.0f, -4.0f}, 0.5f, glowing({1.0f, 0.0f, 0.0f}, 0.5f));
  add_sun({0.3f, 0.3f, 1.0f}, 1.0f);
  for (auto view = 0; view < std::to_underlying(GPU::DebugView::Count); view++) {
    SCOPED_TRACE(view);
    scene->renderer_cvar.cvar_debug_view.set(view);
    const auto frame = draw_entities();
    const auto left = frame.at(12, 32);
    EXPECT_TRUE(left == square || left == glass);
    // only the lit scene has sprites, and the mask of what blends in it, which is 0.9 at most and 243 in sRGB
    const auto shown = view == std::to_underlying(GPU::DebugView::ReactiveMask) ? Pixel{243, 243, 243, 255} : RED;
    EXPECT_EQ(frame.at(48, 32), is_near(frame.picture.at(48, 32), shown) ? sprite : flecs::entity());
  }

  scene->renderer_cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::Refractors));
  EXPECT_EQ(draw_entities().at(12, 32), glass);
  scene->renderer_cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::Albedo));
  EXPECT_EQ(draw_entities().at(12, 32), square);
}

TEST_F(SceneEntityIdsGPU, WorksWithNextToNothing) {
  EXPECT_EQ(std::ranges::count(draw_entities().entities, flecs::entity()), SIZE * SIZE);

  // no geometry, and then nothing but what isn't opaque
  auto sprite = add_sprite("sprite", {0.0f, 0.0f, -4.0f}, 1.0f, {.albedo_color = OPAQUE_RED});
  EXPECT_EQ(draw_entities().at(32, 32), sprite);
  sprite.destruct();
  auto pane = add_square("pane", {0.0f, 0.0f, -4.0f}, 1.0f, glowing({1.0f, 0.0f, 0.0f}, 0.5f));
  EXPECT_EQ(draw_entities().at(32, 32), pane);
  pane.destruct();
  auto glass = add_square("glass", {0.0f, 0.0f, -4.0f}, 1.0f, clear_glass({1.0f, 1.0f, 1.0f}));
  EXPECT_EQ(draw_entities().at(32, 32), glass);

  // there is nothing to ask without a camera
  camera.remove<CameraComponent>();
  auto& context = App::get_rendercontext();
  scene->runtime_update(App::get_timestep());
  auto module = context.begin_upload();
  ASSERT_TRUE(module);
  EXPECT_FALSE(scene->render(*module, create_target(*module), {}, glm::ivec2(SIZE), glm::ivec2(SIZE), true));
  EXPECT_TRUE(context.end_upload(std::move(*module)));
}

class SceneTerrainGPU : public SceneEntityIdsGPU {
protected:
  // the ground is as high as the middle of the range, and green
  static auto flat_ground() -> TerrainComponent {
    return {
      .world_size = {64.0f, 64.0f},
      .height_range = {-8.0f, 8.0f},
      .resolution = 128,
      .patch_count = 8,
      .height_amplitude = 1e-5f,
      .erosion_strength = 0.0f,
      .altitude_snow_begin = 2.0f,
      .altitude_snow_end = 3.0f,
      .layer_grass = create_material({.albedo_color = {0.0f, 1.0f, 0.0f, 1.0f}}),
      .layer_rock = create_material({.albedo_color = OPAQUE_RED}),
      .layer_drainage = create_material({.albedo_color = {0.0f, 1.0f, 0.0f, 1.0f}}),
      .layer_snow = create_material({.albedo_color = OPAQUE_BLUE}),
      .collision_enabled = false,
    };
  }

  static auto hills() -> TerrainComponent {
    auto ground = flat_ground();
    ground.height_amplitude = 0.6f;
    ground.height_frequency = 4.0f;
    ground.slope_rock_begin = 0.0f;
    ground.slope_rock_end = 0.5f;
    ground.altitude_snow_begin = 0.6f;
    ground.altitude_snow_end = 0.7f;

    return ground;
  }

  auto add_terrain(const TerrainComponent& component, glm::vec3 position = {}) -> flecs::entity {
    auto terrain = scene->create_entity("terrain");
    terrain.set<TransformComponent>({.position = position}).set<TerrainComponent>(component);

    return terrain;
  }

  // 64 pixels are twice as many units as it is high
  auto look_down_from(glm::vec3 position) -> void {
    camera.set<TransformComponent>({.position = position, .rotation = facing({0.0f, -1.0f, 0.0f})});
  }

  // holds the brush down for a tenth of a second
  auto paint(TerrainBrush brush, glm::vec2 position) -> void {
    brush.active = true;
    brush.painting = true;
    brush.ray_origin = {position.x, 20.0f, position.y};
    brush.ray_direction = {0.0f, -1.0f, 0.0f};
    for (auto frame = 0; frame < 4; frame++) {
      scene->terrain->brush = brush;
      submit_frame(Timestep(25.0), false);
    }
    App::get_rendercontext().wait_idle();
  }

  // the outline of a debug view darkens what is seen at a low angle
  static auto is_grass(Pixel pixel) -> bool { return pixel[0] == 0 && pixel[1] > 200 && pixel[2] == 0; }

  auto show(GPU::DebugView view) -> void { scene->renderer_cvar.cvar_debug_view.set(std::to_underlying(view)); }
};

TEST_F(SceneTerrainGPU, TheGroundIsBelowTheHorizon) {
  auto terrain = add_terrain(flat_ground());
  show(GPU::DebugView::Albedo);
  camera.set<TransformComponent>({.position = {0.0f, 4.0f, 0.0f}});
  auto frame = draw_entities();
  EXPECT_EQ(frame.picture.at(32, 10), BLACK);
  EXPECT_EQ(frame.at(32, 10), flecs::entity());
  // the edge of it is 32 away, which is 4 pixels below the horizon
  EXPECT_EQ(frame.picture.at(32, 34), BLACK);
  for (const auto y : {38_u32, 48_u32, 60_u32}) {
    EXPECT_TRUE(is_grass(frame.picture.at(32, y)));
    EXPECT_EQ(frame.at(32, y), terrain);
  }

  // from below there is nothing to see
  camera.set<TransformComponent>({.position = {0.0f, -4.0f, 0.0f}});
  EXPECT_EQ(draw_entities().picture.count(GREEN), 0);

  // it goes where its entity goes
  camera.set<TransformComponent>({.position = {0.0f, 4.0f, 0.0f}});
  terrain.set<TransformComponent>({.position = {0.0f, 3.0f, 0.0f}});
  scene->terrain_dirty = true;
  frame = draw_entities();
  EXPECT_TRUE(is_grass(frame.picture.at(32, 34)));

  terrain.destruct();
  frame = draw_entities();
  EXPECT_EQ(frame.picture.count(BLACK), SIZE * SIZE);
}

TEST_F(SceneTerrainGPU, TheGroundAndMeshesHideEachOther) {
  auto terrain = add_terrain(flat_ground());
  // half in the ground
  auto square = add_square("square", {0.0f, 0.0f, -8.0f}, 2.0f, {1.0f, 0.0f, 0.0f});
  show(GPU::DebugView::Albedo);
  camera.set<TransformComponent>({.position = {0.0f, 1.0f, 0.0f}});
  for (const auto is_culling : {1, 0}) {
    SCOPED_TRACE(is_culling);
    scene->renderer_cvar.cvar_culling_occlusion.set(is_culling);
    for (auto repeat = 0; repeat < 3; repeat++) {
      const auto frame = draw_entities();
      // 4 pixels are a unit there, the ground is a unit below the camera and the top a unit above it
      EXPECT_EQ(frame.at(32, 30), square);
      EXPECT_EQ(frame.at(32, 34), square);
      EXPECT_EQ(frame.at(32, 38), terrain);
      EXPECT_EQ(frame.at(32, 26), flecs::entity());
      EXPECT_EQ(frame.picture.at(32, 34), RED);
      EXPECT_TRUE(is_grass(frame.picture.at(32, 40)));
    }
  }
}

// a frame draws what the one before it saw, then what that got wrong
TEST_F(SceneTerrainGPU, NothingIsMissingWhileTheCameraMoves) {
  auto component = hills();
  component.patch_count = 32;
  add_terrain(component);
  add_square("wall", {4.0f, 0.0f, -6.0f}, 4.0f, {0.0f, 0.0f, 1.0f});
  show(GPU::DebugView::Albedo);
  for (auto step = 0; step < 12; step++) {
    SCOPED_TRACE(step);
    const auto angle = static_cast<f32>(step) * 0.55f;
    camera.set<TransformComponent>({
      .position = {std::sin(angle) * 6.0f, 6.0f, std::cos(angle) * 9.0f},
      .rotation = facing({std::sin(angle * 1.7f), -0.3f, -std::cos(angle * 1.7f)}),
    });
    scene->renderer_cvar.cvar_culling_occlusion.set(1);
    const auto culled = draw_frame();
    scene->renderer_cvar.cvar_culling_occlusion.set(0);
    const auto whole = draw_frame();
    EXPECT_EQ(culled.pixels, whole.pixels);
    EXPECT_GT(SIZE * SIZE - whole.count(BLACK), 500);
    // so the next one starts from what this one saw
    scene->renderer_cvar.cvar_culling_occlusion.set(1);
    draw_frame();
  }
}

TEST_F(SceneTerrainGPU, SlopesAreLitByWhereTheyFace) {
  add_terrain(flat_ground());
  auto sun = add_sun({0.0f, 1.0f, 0.0f}, 2.0f);
  scene->renderer_cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::None));
  look_down_from({0.0f, 10.0f, 0.0f});
  draw_frame();
  paint({.radius_world = 6.0f, .height_rate = 30.0f}, {0.0f, 0.0f});

  // the sun is on the right, so the right side of the hill is the brighter one
  sun.set<TransformComponent>({.rotation = facing({1.0f, 1.0f, 0.0f})});
  const auto frame = draw_frame();
  EXPECT_GT(frame.at(42, 32)[1], frame.at(4, 32)[1] + 10);
  EXPECT_LT(frame.at(22, 32)[1], frame.at(4, 32)[1] - 10);
}

TEST_F(SceneTerrainGPU, ABrushShapesTheGround) {
  add_terrain(flat_ground());
  show(GPU::DebugView::Albedo);
  camera.set<TransformComponent>({.position = {0.0f, 2.0f, 0.0f}});
  // there is no terrain before the first frame
  EXPECT_EQ(draw_frame().at(32, 29), BLACK);
  EXPECT_FALSE(scene->terrain->edits_dirty);

  const auto raise = TerrainBrush{.radius_world = 6.0f, .height_rate = 40.0f};
  paint(raise, {0.0f, -10.0f});
  EXPECT_TRUE(scene->terrain->edits_dirty);
  EXPECT_FALSE(scene->terrain->brush.active);
  auto frame = draw_frame();
  // the tip of it gets lost where the ground is drawn coarsely
  EXPECT_TRUE(is_grass(frame.at(32, 29)));
  EXPECT_EQ(frame.at(4, 29), BLACK);
  EXPECT_EQ(frame.at(60, 29), BLACK);

  // only what a bake makes out of the edits is there afterwards, and it's the same
  scene->terrain->bake(App::get_rendercontext());
  EXPECT_EQ(draw_frame().pixels, frame.pixels);

  auto lower = raise;
  lower.invert = true;
  paint(lower, {0.0f, -10.0f});
  EXPECT_EQ(draw_frame().at(32, 29), BLACK);

  // beside the terrain
  paint(raise, {0.0f, -10.0f});
  frame = draw_frame();
  paint(raise, {100.0f, -10.0f});
  EXPECT_EQ(draw_frame().pixels, frame.pixels);
}

TEST_F(SceneTerrainGPU, ABrushPaintsLayers) {
  add_terrain(flat_ground());
  show(GPU::DebugView::Albedo);
  look_down_from({0.0f, 8.0f, 0.0f});
  EXPECT_EQ(draw_frame().at(32, 32), GREEN);

  const auto rock = TerrainBrush{
    .mode = GPU::TerrainBrushMode::PaintLayer,
    .radius_world = 4.0f,
    .blend_rate = 100.0f,
    .layer = 1
  };
  paint(rock, {3.0f, 0.0f});
  auto frame = draw_frame();
  EXPECT_EQ(frame.at(44, 32), RED);
  EXPECT_EQ(frame.at(20, 32), GREEN);
  EXPECT_EQ(frame.at(32, 10), GREEN);

  // a brush that is only there shows its reach
  scene->terrain->brush = {
    .active = true,
    .ray_origin = {0.0f, 20.0f, 0.0f},
    .ray_direction = {0.0f, -1.0f, 0.0f},
    .radius_world = 5.0f,
  };
  const auto ring = draw_frame();
  EXPECT_NE(ring.pixels, frame.pixels);
  EXPECT_EQ(ring.at(32, 32), frame.at(32, 32));
  EXPECT_EQ(draw_frame().pixels, frame.pixels);
}

TEST_F(SceneTerrainGPU, DecalsCoverTheGround) {
  auto terrain = add_terrain(flat_ground());
  terrain.set<LayerComponent>({.layer = 2});
  auto decal = scene->create_entity("decal");
  decal.set<TransformComponent>({.rotation = facing({0.0f, -1.0f, 0.0f}), .scale = {4.0f, 4.0f, 2.0f}});
  decal.set<DecalComponent>(
    {.material = create_material({.albedo_color = OPAQUE_RED}), .depth_fade = 0.0f, .layer_mask = 2}
  );
  show(GPU::DebugView::Albedo);
  look_down_from({0.0f, 8.0f, 0.0f});
  // 4 pixels are a unit
  auto frame = draw_frame();
  EXPECT_EQ(frame.at(32, 32), RED);
  EXPECT_EQ(frame.at(26, 38), RED);
  EXPECT_EQ(frame.at(20, 32), GREEN);

  decal.get_mut<DecalComponent>().layer_mask = 1;
  EXPECT_EQ(draw_frame().at(32, 32), GREEN);
}

TEST_F(SceneTerrainGPU, EveryViewAndEffectTakesTerrain) {
  auto terrain = add_terrain(hills());
  add_sun({0.3f, 1.0f, 0.3f}, 2.0f);
  add_light({.type = LightComponent::LightType::Point, .intensity = 50.0f, .radius = 20.0f}, {0.0f, 8.0f, -8.0f});
  add_fog({});
  camera.set<TransformComponent>({.position = {0.0f, 8.0f, 8.0f}, .rotation = facing({0.0f, -0.4f, -1.0f})});
  for (const auto has_mesh : {false, true}) {
    SCOPED_TRACE(has_mesh);
    if (has_mesh) {
      add_square("glass", {0.0f, 7.0f, 4.0f}, 0.5f, clear_glass({1.0f, 1.0f, 1.0f}));
    }
    for (auto view = 0; view < std::to_underlying(GPU::DebugView::Count); view++) {
      SCOPED_TRACE(view);
      scene->renderer_cvar.cvar_debug_view.set(view);
      EXPECT_EQ(draw_entities(Timestep(16.0)).at(32, 60), terrain);
    }
  }
}

// where a device has mesh shaders they draw what vertex shaders draw elsewhere, and both show the same. The other tests
// use the ones they get
class SceneMeshShadersGPU : public SceneTerrainGPU {
protected:
  AssetHandle<Texture> holes = {};

  void SetUp() override {
    SceneTerrainGPU::SetUp();
    if (IsSkipped() || HasFatalFailure()) {
      return;
    }
    if (!(App::get_rendercontext().features & RenderContext::Feature::MeshShaders)) {
      GTEST_SKIP() << "the device has no mesh shaders";
    }

    holes = create_texture(VK_FORMAT_R8G8B8A8_UNORM, 8, 8, [](u32 x, u32 y) -> Pixel {
      return {255, 255, 255, static_cast<u8>((x / 2 + y / 2) % 2 == 0 ? 255 : 0)};
    });
  }

  void TearDown() override {
    holes = {};
    SceneTerrainGPU::TearDown();
  }

  static auto use_mesh_shaders(bool is_used) -> void {
    App::get_rendercontext().context_cvar.cvar_mesh_shaders.set(is_used ? 1 : 0);
  }

  // what both show once the frames before stop to matter
  auto draw_both() -> std::array<Frame, 2> {
    auto frames = std::array<Frame, 2>{};
    for (const auto is_mesh : {false, true}) {
      use_mesh_shaders(is_mesh);
      for (auto i = 0; i < 4; i++) {
        frames[is_mesh] = draw_frame();
      }
    }

    return frames;
  }

  // hundreds of meshlets, so that a mesh takes more than one task
  auto add_ball(std::string_view name, glm::vec3 position, glm::vec3 scale, const Material& surface) -> flecs::entity {
    constexpr auto RINGS = 96_u32;
    auto positions = std::vector<glm::vec3>();
    auto texcoords = std::vector<glm::vec2>();
    auto indices = std::vector<u32>();
    for (auto y = 0_u32; y <= RINGS; y++) {
      for (auto x = 0_u32; x <= RINGS; x++) {
        const auto uv = glm::vec2(x, y) / static_cast<f32>(RINGS);
        const auto around = uv.x * glm::two_pi<f32>();
        const auto down = uv.y * glm::pi<f32>();
        positions.push_back({std::sin(down) * std::cos(around), std::cos(down), -std::sin(down) * std::sin(around)});
        texcoords.push_back(uv * 8.0f);
        if (x < RINGS && y < RINGS) {
          const auto corner = y * (RINGS + 1) + x;
          const auto below = corner + RINGS + 1;
          for (const auto index : {corner, below, corner + 1, corner + 1, below, below + 1}) {
            indices.push_back(index);
          }
        }
      }
    }

    auto material = create_material(surface);
    auto data = build_runtime_model(
      std::array{RuntimeMeshSource{
        .positions = positions,
        .normals = positions,
        .texcoords = texcoords,
        .indices = indices,
        .material = material.uuid(),
      }}
    );
    EXPECT_TRUE(data.has_value());
    auto& asset_man = App::mod<AssetManager>();
    const auto uuid = asset_man.create_asset(AssetType::Model);
    EXPECT_TRUE(asset_man.load_asset(uuid, std::move(*data)));
    auto model = AssetHandle<Model>();
    model.take_over(uuid);

    auto ball = scene->create_entity(std::string(name));
    ball.set<TransformComponent>({.position = position, .scale = scale});
    ball.set<MeshComponent>({.model_uuid = std::move(model), .mesh_index = 0, .material_uuid = std::move(material)});

    return ball;
  }

  // one of every kind of mesh in front of a wall, some of it hidden
  auto add_meshes() -> void {
    const auto gray = Material{.albedo_color = {0.5f, 0.5f, 0.5f, 1.0f}};
    const auto lattice = Material{
      .albedo_color = {0.2f, 0.8f, 0.2f, 1.0f},
      .alpha_mode = AlphaMode::Mask,
      .alpha_cutoff = 0.5f,
      .double_sided = true,
      .albedo_texture = holes.uuid(),
    };
    add_square("wall", {0.0f, 0.0f, -8.0f}, 12.0f, gray);
    add_ball("ball", {-1.5f, 1.0f, -4.0f}, glm::vec3(1.0f), {.albedo_color = {0.9f, 0.3f, 0.1f, 1.0f}});
    add_ball("mirrored ball", {1.5f, 1.0f, -5.0f}, {-1.2f, 0.7f, 1.0f}, {.albedo_color = {0.1f, 0.3f, 0.9f, 1.0f}});
    add_ball("hidden ball", {-2.0f, 1.3f, -6.0f}, glm::vec3(0.5f), gray);
    add_ball("lattice ball", {0.0f, -1.2f, -4.0f}, glm::vec3(1.1f), lattice);
    add_square("lattice", {-2.0f, -1.5f, -3.5f}, 0.7f, lattice);
    // more meshes than a task takes
    for (auto i = 0; i < 100; i++) {
      const auto place = glm::vec3(static_cast<f32>(i % 10) * 0.3f + 1.0f, static_cast<f32>(i / 10) * -0.3f, -5.5f);
      add_square(fmt::format("square {}", i), place, 0.1f, {.albedo_color = {0.9f, 0.9f, 0.1f, 1.0f}});
    }
    const auto clip = create_clip(at(RIGHT), at({2.0f, 2.0f, 0.0f}));
    add_puppet({0.0f, 2.5f, -5.0f}, clip, {.albedo_color = {0.7f, 0.2f, 0.7f, 1.0f}});
  }

  auto add_lights() -> void {
    add_sky({0.1f, 0.2f, 0.3f}, {0.05f, 0.05f, 0.05f});
    add_sun({0.4f, 0.6f, 1.0f}, 2.0f);
    const auto light = LightComponent{
      .type = LightComponent::LightType::Point,
      .color = {1.0f, 0.6f, 0.3f},
      .intensity = 60.0f,
      .radius = 20.0f,
    };
    add_light(light, {2.5f, 2.0f, -2.0f});
    auto spot = light;
    spot.type = LightComponent::LightType::Spot;
    spot.outer_cone_angle = glm::radians(50.0f);
    spot.inner_cone_angle = glm::radians(40.0f);
    add_light(spot, {-3.0f, -2.0f, -1.0f}, {3.0f, 1.0f, -4.0f});
  }

  auto add_blending(bool has_glass) -> void {
    add_ball(
      "mist",
      {-0.8f, 0.4f, -2.8f},
      glm::vec3(0.6f),
      {
        .albedo_color = {0.2f, 0.9f, 0.9f, 0.4f},
        .alpha_mode = AlphaMode::Blend,
      }
    );
    add_square(
      "pane",
      {0.5f, -0.5f, -3.0f},
      0.8f,
      {
        .albedo_color = {0.9f, 0.2f, 0.2f, 0.5f},
        .alpha_mode = AlphaMode::Blend,
        .double_sided = true,
      }
    );
    if (has_glass) {
      add_ball("glass", {0.9f, 0.8f, -2.5f}, glm::vec3(0.5f), clear_glass({0.8f, 1.0f, 0.8f}));
    }
  }
};

TEST_F(SceneMeshShadersGPU, EveryViewLooksTheSame) {
  add_meshes();
  add_lights();
  add_blending(true);
  for (const auto is_culling : {0, 1}) {
    scene->renderer_cvar.cvar_culling_occlusion.set(is_culling);
    for (auto view = 0; view < std::to_underlying(GPU::DebugView::Count); view++) {
      // colored by where they end up in the list of what is visible, which is different every time
      if (view == std::to_underlying(GPU::DebugView::Meshlets)) {
        continue;
      }
      SCOPED_TRACE(fmt::format("view {}, occlusion culling {}", view, is_culling));
      show(static_cast<GPU::DebugView>(view));
      const auto [vertex, mesh] = draw_both();
      EXPECT_EQ(count_different(vertex, mesh), 0);
    }
  }
}

TEST_F(SceneMeshShadersGPU, BlendingLooksTheSame) {
  add_meshes();
  add_lights();
  show(GPU::DebugView::None);
  const auto opaque = draw_frame();
  for (const auto has_glass : {false, true}) {
    SCOPED_TRACE(has_glass);
    add_blending(has_glass);
    const auto [vertex, mesh] = draw_both();
    EXPECT_EQ(count_different(vertex, mesh), 0);
    EXPECT_GT(count_different(vertex, opaque), 200);
  }
}

// what is new in a frame shows up in that frame, whichever way the one before it was drawn
TEST_F(SceneMeshShadersGPU, NothingIsMissingWhileTheCameraMoves) {
  add_meshes();
  auto ball = scene->world.lookup("ball");
  auto& cvar = scene->renderer_cvar;
  show(GPU::DebugView::MeshInstances);
  const auto run = [&](bool is_culling, auto is_mesh) -> std::vector<Frame> {
    cvar.cvar_culling_occlusion.set(is_culling ? 1 : 0);
    auto frames = std::vector<Frame>();
    for (auto i = 0; i < 24; i++) {
      const auto time = static_cast<f32>(i);
      const auto shift = i % 8 == 7 ? 4.0f : std::sin(time * 0.5f);
      camera.set<TransformComponent>({
        .position = {shift, 0.3f * std::cos(time * 0.7f), 0.0f},
        .rotation = glm::angleAxis(0.4f * std::sin(time * 0.4f), glm::vec3(0.0f, 1.0f, 0.0f)),
      });
      ball.set<TransformComponent>({.position = {std::cos(time * 0.3f) * 2.0f, 1.0f, -4.0f}});
      use_mesh_shaders(is_mesh(i));
      frames.push_back(draw_frame());
    }

    return frames;
  };

  const auto all = run(false, [](i32) -> bool { return false; });
  const auto culled = run(true, [](i32) -> bool { return true; });
  const auto mixed = run(true, [](i32 frame) -> bool { return frame / 2 % 2 == 0; });
  for (auto i = 0_sz; i < all.size(); i++) {
    EXPECT_EQ(count_different(all[i], culled[i]), 0) << "in frame " << i;
    EXPECT_EQ(count_different(all[i], mixed[i]), 0) << "in frame " << i;
  }
}

TEST_F(SceneMeshShadersGPU, ShadowsLookTheSame) {
  add_meshes();
  add_lights();
  show(GPU::DebugView::None);
  auto ball = scene->world.lookup("ball");
  auto puppet = scene->world.lookup("puppet");
  const auto clip = puppet.get<AnimatorComponent>().clip_uuid;
  const auto run = [&](auto is_mesh) -> std::vector<Frame> {
    // or it would blend with the pose of the run before
    puppet.remove<AnimatorComponent>();
    draw_frame();
    puppet.set<AnimatorComponent>({.clip_uuid = clip, .loop = false});
    auto frames = std::vector<Frame>();
    for (auto i = 0; i < 12; i++) {
      // only what moves is drawn into the pages again
      ball.set<TransformComponent>({.position = {static_cast<f32>(i / 3) * 0.8f - 1.5f, 1.0f, -4.0f}});
      use_mesh_shaders(is_mesh(i));
      frames.push_back(draw_frame(Timestep(i % 4 == 0 ? 200.0 : 0.0)));
    }

    return frames;
  };

  run([](i32) -> bool { return false; });
  const auto vertex = run([](i32) -> bool { return false; });
  const auto mesh = run([](i32) -> bool { return true; });
  const auto mixed = run([](i32 frame) -> bool { return frame % 2 == 0; });
  for (auto i = 0_sz; i < vertex.size(); i++) {
    EXPECT_EQ(count_different(vertex[i], mesh[i]), 0) << "in frame " << i;
    EXPECT_EQ(count_different(vertex[i], mixed[i]), 0) << "in frame " << i;
  }
}

TEST_F(SceneMeshShadersGPU, EveryPixelIsOfTheSameEntity) {
  add_meshes();
  add_blending(true);
  show(GPU::DebugView::None);
  use_mesh_shaders(false);
  const auto vertex = draw_entities();
  use_mesh_shaders(true);
  const auto mesh = draw_entities();
  EXPECT_EQ(vertex.entities, mesh.entities);
  EXPECT_NE(std::ranges::find(mesh.entities, scene->world.lookup("glass")), mesh.entities.end());
  EXPECT_NE(std::ranges::find(mesh.entities, scene->world.lookup("pane")), mesh.entities.end());
}

// they cut the ground into triangles differently, which only shows where those are large
TEST_F(SceneMeshShadersGPU, TheGroundLooksTheSame) {
  auto component = hills();
  component.patch_count = 16;
  component.target_edge_pixels = 0.5f;
  add_terrain(component);
  add_ball("ball", {0.0f, 6.0f, -2.0f}, glm::vec3(2.0f), {.albedo_color = OPAQUE_BLUE});
  add_sun({0.3f, 1.0f, 0.3f}, 2.0f);
  for (const auto view : {GPU::DebugView::GeometricNormal, GPU::DebugView::Albedo, GPU::DebugView::None}) {
    show(view);
    for (const auto angle : {0.0f, 1.3f, 3.0f}) {
      SCOPED_TRACE(fmt::format("view {}, angle {}", std::to_underlying(view), angle));
      camera.set<TransformComponent>({
        .position = {std::sin(angle) * 8.0f, 9.0f, std::cos(angle) * 8.0f},
        .rotation = facing({-std::sin(angle), -0.5f, -std::cos(angle)}),
      });
      const auto [vertex, mesh] = draw_both();
      EXPECT_LT(count_different(vertex, mesh), SIZE * SIZE / 50);
    }
  }
}

TEST_F(SceneMeshShadersGPU, UploadModulesLookTheSame) {
  add_meshes();
  add_lights();
  add_blending(true);
  add_terrain(flat_ground(), {0.0f, -4.0f, 0.0f});
  show(GPU::DebugView::None);
  draw_frame();
  use_mesh_shaders(false);
  const auto vertex = draw_upload();
  use_mesh_shaders(true);
  const auto mesh = draw_upload();
  // they round depth differently, which can put a sample on the other side of the edge of a shadow
  EXPECT_LE(count_different(vertex, mesh), 1);
}

// a floor under the camera in front of a glowing wall, red below and blue above
class SceneReflectionsGPU : public SceneLightingGPU {
protected:
  // where the floor mirrors the lower and the upper half of the wall
  constexpr static auto RED_ROW = 43_u32;
  constexpr static auto BLUE_ROW = 56_u32;

  void SetUp() override {
    SceneLightingGPU::SetUp();
    if (IsSkipped() || HasFatalFailure()) {
      return;
    }

    scene->renderer_cvar.cvar_sssr_enable.set(1);
  }

  static auto polished(f32 roughness) -> Material {
    return {.albedo_color = {1.0f, 1.0f, 1.0f, 1.0f}, .roughness_factor = roughness, .metallic_factor = 1.0f};
  }

  auto add_floor(const Material& surface) -> flecs::entity {
    auto floor = add_square("floor", {0.0f, -1.0f, 0.0f}, 20.0f, surface);
    floor.set<TransformComponent>({
      .position = {0.0f, -1.0f, 0.0f},
      .rotation = glm::angleAxis(glm::radians(-90.0f), glm::vec3(1.0f, 0.0f, 0.0f)),
    });

    return floor;
  }

  auto add_wall() -> std::array<flecs::entity, 2> {
    return {
      add_square("red", {0.0f, -9.0f, -6.0f}, 10.0f, glowing({1.0f, 0.0f, 0.0f}, 1.0f)),
      add_square("blue", {0.0f, 11.0f, -6.0f}, 10.0f, glowing({0.0f, 0.0f, 1.0f}, 1.0f)),
    };
  }

  auto draw_frames(i32 count) -> Frame {
    for (auto i = 1; i < count; i++) {
      submit_frame(App::get_timestep(), false);
    }

    return draw_frame();
  }
};

TEST_F(SceneReflectionsGPU, AMirrorShowsWhatIsOnScreen) {
  add_sky({}, {});
  auto [red, blue] = add_wall();
  add_floor(polished(0.0f));

  auto& cvar = scene->renderer_cvar;
  const auto is_red = [](Pixel pixel) -> bool {
    return pixel[0] > 235 && pixel[1] < 5 && pixel[2] < 60;
  };
  const auto is_blue = [](Pixel pixel) -> bool {
    return pixel[0] < 20 && pixel[1] < 5 && pixel[2] > 245;
  };
  // the first frame has no others to go on from, and the ones after it have to agree
  for (auto i = 0; i < 3; i++) {
    SCOPED_TRACE(i);
    const auto frame = draw_frame();
    EXPECT_TRUE(is_red(frame.at(32, RED_ROW)));
    EXPECT_TRUE(is_blue(frame.at(32, BLUE_ROW)));
    // the wall itself is what it was
    EXPECT_TRUE(is_near(frame.at(32, 32), RED));
  }

  // what is gone is gone from the mirror too
  blue.destruct();
  draw_frame();
  auto frame = draw_frame();
  EXPECT_TRUE(is_red(frame.at(32, RED_ROW)));
  EXPECT_LT(frame.at(32, BLUE_ROW)[2], 60);

  // the sky is black, and nothing else is left without rays
  cvar.cvar_sssr_enable.set(0);
  frame = draw_frame();
  EXPECT_TRUE(is_near(frame.at(32, RED_ROW), BLACK));
  EXPECT_TRUE(is_near(frame.at(32, BLUE_ROW), BLACK));
  cvar.cvar_sssr_enable.set(1);
  EXPECT_TRUE(is_red(draw_frame().at(32, RED_ROW)));
}

// so turning rays on only changes what they hit
TEST_F(SceneReflectionsGPU, WithoutAHitSurfacesMirrorTheSky) {
  auto& cvar = scene->renderer_cvar;
  auto sky = add_sky({0.1f, 0.2f, 0.3f}, {0.2f, 0.4f, 0.6f});
  for (const auto has_atmosphere : {false, true}) {
    SCOPED_TRACE(has_atmosphere);
    if (has_atmosphere) {
      sky.destruct();
      add_sun({0.0f, 1.0f, 1.0f}, 2.0f);
      scene->create_entity("atmosphere").set<AtmosphereComponent>({});
    }
    // a smooth surface shows the sky itself, which the cubemap that stands in for it otherwise only has blurred
    for (const auto roughness : {0.0f, 0.3f, 0.9f}) {
      SCOPED_TRACE(roughness);
      if (has_atmosphere && roughness < 0.5f) {
        continue;
      }

      auto floor = add_floor(polished(roughness));
      cvar.cvar_sssr_enable.set(0);
      const auto plain = draw_frames(40);
      cvar.cvar_sssr_enable.set(1);
      const auto traced = draw_frames(3);
      EXPECT_GT(plain.at(32, 50)[2], 20);
      for (const auto y : {40_u32, 50_u32, 60_u32}) {
        EXPECT_TRUE(is_near(traced.at(32, y), plain.at(32, y), 6));
      }
      floor.destruct();
    }
  }
}

TEST_F(SceneReflectionsGPU, GlossyReflectionsSettle) {
  constexpr auto FIRST_ROW = 42_u32;
  constexpr auto LAST_ROW = 60_u32;

  auto& cvar = scene->renderer_cvar;
  add_sky({}, {});
  add_wall();
  add_floor(polished(0.3f));
  cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::SSSRSampleCount));
  EXPECT_LT(draw_frame().at(32, 50)[0], 60);
  EXPECT_GT(draw_frames(40).at(32, 50)[0], 250);

  cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::None));
  const auto frame = draw_frame();
  const auto next = draw_frame();
  auto deviation = 0.0f;
  auto change = 0.0f;
  for (auto y = FIRST_ROW; y < LAST_ROW; y++) {
    // everything in a row mirrors the same, away from the border where hits fade out
    auto sum = 0.0f;
    auto square = 0.0f;
    for (auto x = 12_u32; x < 52; x++) {
      const auto value = to_linear(frame.at(x, y)[0]);
      sum += value / 40.0f;
      square += value * value / 40.0f;
      change += std::abs(value - to_linear(next.at(x, y)[0])) / 40.0f;
    }
    deviation += std::sqrt(std::max(square - sum * sum, 0.0f));
  }
  EXPECT_LT(deviation / (LAST_ROW - FIRST_ROW), 0.02f);
  EXPECT_LT(change / (LAST_ROW - FIRST_ROW), 0.01f);

  // still the same colors in the same places, only blurred
  EXPECT_GT(frame.at(32, RED_ROW)[0], 200);
  EXPECT_GT(frame.at(32, BLUE_ROW)[2], 220);
  EXPECT_LT(frame.at(32, BLUE_ROW)[0], 60);
}

TEST_F(SceneReflectionsGPU, OnlySmoothSurfacesGetRays) {
  scene->renderer_cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::SSSRConfidence));
  add_sky({}, {});
  add_wall();
  auto floor = add_floor(polished(0.0f));
  auto frame = draw_frame();
  EXPECT_GT(frame.at(32, RED_ROW)[0], 250);
  // the wall is as rough as it gets
  EXPECT_TRUE(is_near(frame.at(32, 20), BLACK));

  // an alpha of 0.25, right above what still gets one
  floor.destruct();
  add_floor(polished(0.5f));
  EXPECT_TRUE(is_near(draw_frame().at(32, RED_ROW), BLACK));
}

TEST_F(SceneReflectionsGPU, MirrorsKeepUpWithTheCamera) {
  scene->renderer_cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::None));
  add_sky({}, {});
  add_square("left", {-10.0f, 0.0f, -6.0f}, 10.0f, glowing({1.0f, 0.0f, 0.0f}, 1.0f));
  add_square("right", {10.0f, 0.0f, -6.0f}, 10.0f, glowing({0.0f, 0.0f, 1.0f}, 1.0f));
  add_floor(polished(0.0f));

  // the edge in the mirror is right below the real one
  const auto edge_of = [](const Frame& frame, u32 y) -> i32 {
    auto x = 0_u32;
    while (x < SIZE && frame.at(x, y)[0] > frame.at(x, y)[2]) {
      x++;
    }

    return static_cast<i32>(x);
  };
  for (auto step = 0; step < 24; step++) {
    SCOPED_TRACE(step);
    camera.set<TransformComponent>({.position = {-1.2f + 0.1f * static_cast<f32>(step), 0.0f, 0.0f}});
    const auto frame = draw_frame();
    EXPECT_NEAR(edge_of(frame, 45), edge_of(frame, 30), 1);
    EXPECT_NEAR(edge_of(frame, 58), edge_of(frame, 30), 1);
  }
}

TEST_F(SceneReflectionsGPU, GlassMirrorsWhatIsOnScreen) {
  constexpr auto GRAZING_ROW = 41_u32;

  auto& cvar = scene->renderer_cvar;
  add_sky({}, {});
  add_wall();
  add_floor(clear_glass({1.0f, 1.0f, 1.0f}));
  // rough and black below, so all of it is on the glass
  auto ground = add_square("ground", {}, 20.0f, {0.0f, 0.0f, 0.0f});
  ground.set<TransformComponent>({
    .position = {0.0f, -1.01f, 0.0f},
    .rotation = glm::angleAxis(glm::radians(-90.0f), glm::vec3(1.0f, 0.0f, 0.0f)),
  });

  const auto traced = draw_frames(2).at(32, GRAZING_ROW);
  cvar.cvar_sssr_enable.set(0);
  const auto plain = draw_frame().at(32, GRAZING_ROW);
  EXPECT_GT(traced[0], plain[0] + 40);
  EXPECT_LT(traced[1], 10);
}

TEST_F(SceneReflectionsGPU, MirrorsWorkAtAnySize) {
  auto& cvar = scene->renderer_cvar;
  add_sky({}, {});
  add_square("wall", {0.0f, 0.0f, -6.0f}, 30.0f, glowing({1.0f, 0.0f, 0.0f}, 1.0f));
  add_floor(polished(0.2f));
  camera.set<TransformComponent>({.rotation = facing({0.0f, -0.4f, -1.0f})});
  for (const auto size : ODD_SIZES) {
    SCOPED_TRACE(fmt::format("{}x{}", size.x, size.y));
    const auto pixel = draw_middle(size);
    // a single pixel can't tell a hit from the surface its ray starts at
    EXPECT_TRUE(std::min(size.x, size.y) < 16 || pixel[0] > 150);
    EXPECT_LT(pixel[1], 5);
  }

  // smaller than the target, and with a camera that moves a little every frame
  camera.set<TransformComponent>({});
  cvar.cvar_upscaler_backend.set(1);
  for (const auto quality : {0, 1, 4}) {
    SCOPED_TRACE(quality);
    cvar.cvar_upscaler_quality.set(quality);
    EXPECT_GT(draw_frames(8).at(32, BLUE_ROW)[0], 200);
  }
}

TEST_F(SceneReflectionsGPU, ReflectionsWorkWithEverythingElse) {
  auto& cvar = scene->renderer_cvar;
  // no pixel is checked here, a frame that is dropped or logs an error fails on its own
  add_sun({0.3f, 1.0f, 0.5f}, 2.0f);
  scene->create_entity("atmosphere").set<AtmosphereComponent>({});
  add_fog({.volumetric = true});
  add_wall();
  add_floor(polished(0.2f));
  add_square("glass", {1.0f, 0.0f, -3.0f}, 0.5f, clear_glass({1.0f, 1.0f, 1.0f}));
  add_square("pane", {-1.0f, 0.0f, -3.0f}, 0.5f, glowing({0.0f, 1.0f, 0.0f}, 0.5f));
  camera.set<AutoExposureComponent>({});
  draw_frames(3);

  for (const auto samples : {1, 2, 4}) {
    cvar.cvar_sssr_samples_per_quad.set(samples);
    draw_frames(2);
  }
  for (auto view = 0; view < std::to_underlying(GPU::DebugView::Count); view++) {
    cvar.cvar_debug_view.set(view);
    draw_frame();
  }
  cvar.cvar_debug_view.set(std::to_underlying(GPU::DebugView::None));
  draw_upload();
  draw_frames(4);

  // it needs the perspective, and a surface
  camera.set<CameraComponent>({.projection = CameraComponent::Orthographic, .zoom = 5.0f});
  draw_frames(2);
  camera.set<CameraComponent>({.fov = 90.0f});
  for (const auto* name : {"red", "blue", "floor", "glass", "pane"}) {
    scene->world.lookup(name).destruct();
  }
  draw_frames(2);
}
} // namespace ox
