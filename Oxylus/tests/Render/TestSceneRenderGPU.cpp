#include <array>
#include <filesystem>
#include <gir/gir.hpp>
#include <glm/gtc/quaternion.hpp>
#include <gtest/gtest.h>
#include <memory>
#include <tuple>
#include <vector>

#include "../GPUTest.hpp"
#include "Asset/AssetManager.hpp"
#include "Asset/Material.hpp"
#include "Asset/MeshBuilder.hpp"
#include "Audio/AudioEngine.hpp"
#include "Core/Input.hpp"
#include "Core/VFS.hpp"
#include "Physics/Physics.hpp"
#include "Render/Renderer.hpp"
#include "Render/RendererInstance.hpp"
#include "Scene/Components.hpp"
#include "Scene/Scene.hpp"

namespace ox {
using Pixel = std::array<u8, 4>;

constexpr static auto SIZE = 64_u32;
constexpr static auto BLACK = Pixel{0, 0, 0, 255};
constexpr static auto RED = Pixel{255, 0, 0, 255};
constexpr static auto GREEN = Pixel{0, 255, 0, 255};

struct Frame {
  std::vector<Pixel> pixels = std::vector<Pixel>(SIZE * SIZE);

  auto at(this const Frame& self, u32 x, u32 y) -> Pixel { return self.pixels[y * SIZE + x]; }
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

  // a square that faces the camera, `half_size` from its middle to an edge
  auto add_square(std::string_view name, glm::vec3 position, f32 half_size, glm::vec3 color) -> flecs::entity {
    auto& asset_man = App::mod<AssetManager>();
    const auto material = asset_man.create_asset(AssetType::Material);
    EXPECT_TRUE(asset_man.load_asset(material, Material{.albedo_color = glm::vec4(color, 1.0f)}));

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
    const auto indices = std::array{0_u32, 1_u32, 2_u32, 0_u32, 2_u32, 3_u32};
    auto data = build_runtime_model(
      std::array{RuntimeMeshSource{
        .positions = positions,
        .normals = normals,
        .indices = indices,
        .material = material,
      }}
    );
    EXPECT_TRUE(data.has_value());

    // `create_model` needs a window of the app's own
    const auto model = asset_man.create_asset(AssetType::Model);
    EXPECT_TRUE(asset_man.load_asset(model, std::move(*data)));

    // both take over the reference their load took
    auto model_handle = AssetHandle<Model>();
    model_handle.take_over(model);
    auto material_handle = AssetHandle<Material>();
    material_handle.take_over(material);

    auto entity = scene->create_entity(std::string(name));
    entity.set<TransformComponent>({.position = position});
    entity.set<MeshComponent>({
      .model_uuid = std::move(model_handle),
      .mesh_index = 0,
      .material_uuid = std::move(material_handle),
    });

    return entity;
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

  auto draw_frame() -> Frame {
    auto& context = App::get_rendercontext();
    App::mod<AssetManager>().commit();
    App::mod<Renderer>().sync_materials();
    scene->runtime_update(App::get_timestep());

    auto module = context.begin_frame();
    EXPECT_TRUE(module);
    const auto target = create_target(*module);
    const auto size = glm::ivec2(SIZE);
    scene->render(*module, target, {}, size, size, true);

    const auto copy = module->import_buffer(readback, gir::Access::None);
    module->copy_image_to_buffer(target, copy);
    context.leave_at(copy, gir::Access::HostRead);
    const auto swapchain_image = context.acquire_next_image(*module);
    module->clear(swapchain_image, gir::ClearValue::color(0.0f, 0.0f, 0.0f, 1.0f));
    context.end_frame(std::move(*module), swapchain_image);
    context.wait_idle();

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

TEST_F(SceneRenderGPU, NothingIsDrawnWithoutACamera) {
  add_square("square", {0.0f, 0.0f, -5.0f}, 1.5f, {1.0f, 0.0f, 0.0f});
  EXPECT_EQ(draw_frame().at(32, 32), RED);

  camera.remove<CameraComponent>();
  EXPECT_EQ(draw_frame().at(32, 32), BLACK);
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
      case GPU::DebugView::None     :
      case GPU::DebugView::Albedo   : EXPECT_EQ(frame.at(32, 32), RED); break;
      default                       : break;
    }
  }
}

// how thumbnails are made, next to the frame instead of in it
TEST_F(SceneRenderGPU, DrawsInAnUploadModule) {
  add_square("square", {0.0f, 0.0f, -5.0f}, 2.5f, {1.0f, 0.0f, 0.0f});
  auto& context = App::get_rendercontext();
  App::mod<Renderer>().sync_materials();
  scene->runtime_update(App::get_timestep());
  scene->prepare_render();

  auto module = context.begin_upload();
  ASSERT_TRUE(module);
  const auto target = create_target(*module);
  scene->get_renderer_instance()->render(*module, target, {}, glm::ivec2(SIZE));
  const auto copy = module->import_buffer(readback, gir::Access::None);
  module->copy_image_to_buffer(target, copy).export_to(copy, gir::Access::HostRead);
  ASSERT_TRUE(context.end_upload(std::move(*module)));
  EXPECT_EQ(read_frame().at(32, 32), RED);

  EXPECT_EQ(draw_frame().at(32, 32), RED);
}
} // namespace ox
