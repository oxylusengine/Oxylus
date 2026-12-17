#include <gtest/gtest.h>
#include <string>

#include "Asset/AssetHandle.hpp"
#include "Asset/AssetManager.hpp"
#include "Audio/AudioEngine.hpp"
#include "Core/App.hpp"
#include "Physics/Physics.hpp"
#include "Scene/Components.hpp"
#include "Scene/Scene.hpp"
#include "Utils/Log.hpp"

using namespace ox;

// scenes saved before models shared one mesh among their nodes name meshes by the old per-node numbering
class LegacyMeshNumberingTest : public ::testing::Test {
protected:
  void SetUp() override {
    static char arg0[] = "TestLegacyMeshNumbering";
    static char* argv[] = {arg0, nullptr};
    app = std::make_unique<App>(1, argv);
    app->with<AudioEngine>().with<AssetManager>().with<Physics>();
    loguru::g_stderr_verbosity = loguru::Verbosity_WARNING;

    ASSERT_TRUE(App::mod<AssetManager>().init().has_value());
    ASSERT_TRUE(App::mod<Physics>().init().has_value());

    // three nodes used to mean three meshes, the first two nodes share one mesh now, so old 0, 1, 2 are new 0, 0, 1
    auto& asset_man = App::mod<AssetManager>();
    model_uuid = asset_man.create_asset(AssetType::Model);
    auto model = Model{};
    model.legacy_mesh_indices = {0, 0, 1};
    ASSERT_TRUE(asset_man.publish_model(model_uuid, std::move(model)));
    model_handle = AssetHandle<Model>::acquire(model_uuid);
  }

  void TearDown() override {
    model_handle = {};
    EXPECT_TRUE(App::mod<Physics>().deinit().has_value());
    EXPECT_TRUE(App::mod<AssetManager>().deinit().has_value());
    app.reset();
  }

  auto saved_scene_json() const -> std::string {
    auto scene = Scene("source");
    for (auto i = 0_u32; i < 3; i++) {
      auto entity = scene.create_entity(fmt::format("node{}", i));
      entity.set<TransformComponent>({});
      entity.set<MeshComponent>({.model_uuid = model_handle, .mesh_index = i});
    }

    return scene.to_json().stream.str();
  }

  static auto mesh_index_of(Scene& scene, const char* name) -> u32 {
    auto entity = scene.world.lookup(name);
    if (!entity || !entity.has<MeshComponent>()) {
      return ~0_u32;
    }

    return entity.get<MeshComponent>().mesh_index;
  }

  std::unique_ptr<App> app = nullptr;
  UUID model_uuid = UUID(nullptr);
  AssetHandle<Model> model_handle = {};
};

TEST_F(LegacyMeshNumberingTest, ASceneWithoutTheFieldIsRemapped) {
  auto json = saved_scene_json();
  const auto key = json.find("\"mesh_numbering\"");
  ASSERT_NE(key, std::string::npos);
  // drops `"mesh_numbering": 2,` whatever the writer's spacing
  json.erase(key, json.find(',', key) + 1 - key);
  ASSERT_EQ(json.find("mesh_numbering"), std::string::npos);

  auto scene = Scene("legacy");
  ASSERT_TRUE(scene.from_json(json));
  EXPECT_EQ(mesh_index_of(scene, "node0"), 0u);
  EXPECT_EQ(mesh_index_of(scene, "node1"), 0u);
  EXPECT_EQ(mesh_index_of(scene, "node2"), 1u);
}

TEST_F(LegacyMeshNumberingTest, ACurrentSceneKeepsItsIndices) {
  const auto json = saved_scene_json();
  ASSERT_NE(json.find("\"mesh_numbering\""), std::string::npos);

  auto scene = Scene("current");
  ASSERT_TRUE(scene.from_json(json));
  EXPECT_EQ(mesh_index_of(scene, "node0"), 0u);
  EXPECT_EQ(mesh_index_of(scene, "node1"), 1u);
  EXPECT_EQ(mesh_index_of(scene, "node2"), 2u);
}
