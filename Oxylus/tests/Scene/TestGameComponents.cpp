#include <gtest/gtest.h>

#include "Asset/AssetManager.hpp"
#include "Audio/AudioEngine.hpp"
#include "Core/App.hpp"
#include "Physics/Physics.hpp"
#include "Scene/ComponentRegistry.hpp"
#include "Scene/Scene.hpp"

namespace game {
struct HealthComponent {
  enum State : u32 { Alive, Dead };

  State state = Alive;
  f32 amount = 100.0f;
  f32 last_hit_time = 0.0f;
};
} // namespace game

namespace ox {
// what ecsgen writes for a game's header, with `last_hit_time` transient
static auto bind_game_components(ComponentRegistry& registry) -> void {
  using C = game::HealthComponent;
  registry.bind<&C::state, &C::amount>();
}

TEST(GameComponents, EverySceneHasThem) {
  char arg0[] = "TestGameComponents";
  char* argv[] = {arg0, nullptr};
  auto app = std::make_unique<App>(1, argv);
  app->with<AudioEngine>().with<AssetManager>().with<Physics>();
  loguru::g_stderr_verbosity = loguru::Verbosity_WARNING;
  ASSERT_TRUE(App::mod<AssetManager>().init().has_value());
  ASSERT_TRUE(App::mod<Physics>().init().has_value());

  Scene::add_component_module("Game", bind_game_components);

  {
    auto scene = std::make_shared<Scene>("source");
    const auto component = scene->world.component<game::HealthComponent>();
    EXPECT_STREQ(component.path(".", "").c_str(), "Game.HealthComponent");
    EXPECT_TRUE(scene->component_db.is_component_known(component));

    scene->create_entity("player").set<game::HealthComponent>(
      {.state = game::HealthComponent::Dead, .amount = 5.0f, .last_hit_time = 3.0f}
    );
    const auto json = scene->to_json().stream.str();
    EXPECT_NE(json.find("::Game::HealthComponent"), std::string::npos);
    EXPECT_EQ(json.find("last_hit_time"), std::string::npos);

    // `copy` creates its scene itself, like the asset manager does
    const auto copy = Scene::copy(scene);
    const auto player = copy->world.lookup("player");
    ASSERT_TRUE(player);
    ASSERT_TRUE(player.has<game::HealthComponent>());
    const auto& health = player.get<game::HealthComponent>();
    EXPECT_EQ(health.state, game::HealthComponent::Dead);
    EXPECT_FLOAT_EQ(health.amount, 5.0f);
    EXPECT_FLOAT_EQ(health.last_hit_time, 0.0f);
  }

  EXPECT_TRUE(App::mod<Physics>().deinit().has_value());
  EXPECT_TRUE(App::mod<AssetManager>().deinit().has_value());
}
} // namespace ox
