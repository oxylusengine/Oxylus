#include <gtest/gtest.h>
#include <tuple>

#include "../GPUTest.hpp"
#include "Asset/AssetManager.hpp"
#include "Audio/AudioEngine.hpp"
#include "Core/Input.hpp"
#include "Core/VFS.hpp"
#include "Physics/Physics.hpp"
#include "Render/Renderer.hpp"
#include "Scene/Components.hpp"
#include "Scene/Scene.hpp"
#include "UI/RmlUI.hpp"

namespace ox {
class GameFrameGPU : public GPUTest {};

// a shipped game's frame, the scene drawn to the window without the editor
TEST_F(GameFrameGPU, DrawsASceneToTheWindow) {
  auto error = std::error_code{};
  App::get_vfs().mount_dir(VFS::APP_DIR, std::filesystem::canonical("/proc/self/exe", error).parent_path() / "Assets");
  app->with<AudioEngine>().with<AssetManager>().with<Physics>().with<Input>().with<Renderer>();
  ASSERT_TRUE(App::mod<AssetManager>().init().has_value());
  ASSERT_TRUE(App::mod<Physics>().init().has_value());
  ASSERT_TRUE(App::mod<Renderer>().init().has_value());

  auto& context = App::get_rendercontext();
  {
    auto scene = Scene("game");
    scene.create_entity("camera").set<TransformComponent>({}).set<CameraComponent>({});
    scene.create_entity("terrain").set<TransformComponent>({}).set<TerrainComponent>({});
    scene.runtime_start();
    for (auto frame = 0_u32; frame < context.num_inflight_frames * 2; frame++) {
      scene.runtime_update(App::get_timestep());
      app->render_scene(scene);
    }

    EXPECT_EQ(context.num_frames, context.num_inflight_frames * 2);
    EXPECT_EQ(context.last_dropped_frame, 0u);
    EXPECT_EQ(context.frame_context->stats().record_errors, 0u);
    context.wait_idle();
    scene.runtime_stop();
  }

  std::ignore = App::mod<Renderer>().deinit();
  std::ignore = App::mod<Physics>().deinit();
  std::ignore = App::mod<AssetManager>().deinit();
}
} // namespace ox
