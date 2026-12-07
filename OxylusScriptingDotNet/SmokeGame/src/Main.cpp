#include <SDL3/SDL_filesystem.h>
#include <filesystem>
#include <flecs.h>
#include <utility>

#include "Asset/AssetManager.hpp"
#include "Core/App.hpp"
#include "Core/DefaultModules.hpp"
#include "Core/ProjectSettings.hpp"
#include "Core/VFS.hpp"
#include "Scene/Scene.hpp"
#include "Scripting/DotNetScripting.hpp"
#include "Utils/Log.hpp"

namespace ox {
// `--ui-showcase` starts here instead, a page for trying everything the engine's RmlUi does
constexpr auto UI_SHOWCASE_SCENE = "Scenes/UiShowcase.oxscene";
constexpr auto SMOKE_TEST_FRAMES = 120;

// the whole game: open the cooked start scene, then run and draw it every frame
struct SmokeGame {
  constexpr static auto MODULE_NAME = "SmokeGame";
  // DotNetScripting loads the scripts in its own init, so they are in before the scene names any
  using module_dependencies = std::tuple<AssetManager, Renderer, DotNetScripting>;

  // `--smoke-test` stops after a fixed number of frames and fails unless the C# scripts ran each one
  bool is_smoke_test = false;
  bool is_ui_showcase = false;
  i32 frame = 0;
  std::unique_ptr<Scene> scene = nullptr;
  // what a script asked to load with Scene.Load, swapped in before the next frame runs
  option<UUID> requested_scene = nullopt;
  HandlerId scene_load_handler = {};

  // stays a failure when init doesn't get far enough for deinit to run
  static inline auto exit_code = 1;

  SmokeGame(bool is_smoke_test_, bool is_ui_showcase_)
      : is_smoke_test(is_smoke_test_),
        is_ui_showcase(is_ui_showcase_) {}

  auto init(this SmokeGame& self) -> std::expected<void, std::string> {
    ZoneScoped;

    if (!App::mod<DotNetScripting>().is_loaded()) {
      return std::unexpected(std::string("The game's C# scripts didn't load"));
    }

    const auto start_scene = self.is_ui_showcase ? std::string(UI_SHOWCASE_SCENE)
                                                 : App::get_project_settings().start_scene;
    if (start_scene.empty()) {
      return std::unexpected(std::string("ProjectSettings.toml doesn't name a start scene"));
    }

    const auto scene_path = App::get_vfs().resolve_physical_dir(VFS::ASSETS_DIR, start_scene);
    const auto scene_uuid = App::mod<AssetManager>().find_asset(scene_path);
    if (!scene_uuid) {
      return std::unexpected(fmt::format("{} isn't among the cooked assets", start_scene));
    }

    self.scene = std::make_unique<Scene>("Main");
    if (!self.scene->load_from_asset(scene_uuid)) {
      return std::unexpected(fmt::format("Couldn't load {}", start_scene));
    }

    self.scene->runtime_start();
    self.scene_load_handler = App::get_event_system()
                                .subscribe<SceneLoadRequestEvent>([&self](const SceneLoadRequestEvent& event) {
                                  self.requested_scene = event.scene;
                                })
                                .value_or(HandlerId{});
    return {};
  }

  auto deinit(this SmokeGame& self) -> std::expected<void, std::string> {
    ZoneScoped;

    std::ignore = App::get_event_system().unsubscribe<SceneLoadRequestEvent>(self.scene_load_handler);

    exit_code = !self.is_smoke_test || self.check_smoke_test() ? 0 : 1;

    // before DotNetScripting deinits, the scene's scripts live in it
    self.scene.reset();
    return {};
  }

  auto update(this SmokeGame& self, const Timestep& timestep) -> void {
    ZoneScoped;

    if (self.requested_scene.has_value()) {
      self.load_requested_scene();
    }

    self.scene->runtime_update(timestep);

    if (
      const auto rendered = App::get()->render_scene(*self.scene);
      !rendered && rendered.error() != VK_NOT_READY && rendered.error() != VK_ERROR_OUT_OF_DATE_KHR
    ) {
      OX_LOG_ERROR("Couldn't render the frame ({})", std::to_underlying(rendered.error()));
    }

    self.frame++;
    if (self.is_smoke_test && self.frame >= SMOKE_TEST_FRAMES) {
      App::get()->should_stop();
    }
  }

  // the next scene loads before the current one goes, so the assets both use stay loaded through the swap
  auto load_requested_scene(this SmokeGame& self) -> void {
    ZoneScoped;

    const auto uuid = *self.requested_scene;
    self.requested_scene = nullopt;
    auto next = std::make_unique<Scene>("Main");
    if (!next->load_from_asset(uuid)) {
      OX_LOG_ERROR("Couldn't load scene {}, the current one keeps running", uuid.str());
      return;
    }

    self.scene = std::move(next);
    self.scene->runtime_start();
  }

  auto check_smoke_test(this const SmokeGame& self) -> bool {
    auto* world = self.scene->world.c_ptr();
    const auto stats = ecs_lookup(world, "Stats");
    const auto frames_component = ecs_lookup(world, "SmokeGame.Frames");
    const auto* frames = stats && frames_component ? static_cast<const i32*>(ecs_get_id(world, stats, frames_component))
                                                   : nullptr;
    if (!frames || *frames < SMOKE_TEST_FRAMES / 2) {
      OX_LOG_ERROR("Smoke test failed, the C# scene script counted {} frames", frames ? *frames : 0);
      return false;
    }

    OX_LOG_INFO("Smoke test passed, the C# scene script counted {} of {} frames", *frames, self.frame);
    return true;
  }
};
} // namespace ox

auto main(int argc, char** argv) -> int {
  const auto base_dir = std::filesystem::path(SDL_GetBasePath());

  auto app = ox::App(argc, argv);
  app.with_name("SmokeGame")
    .with_window(
      ox::WindowInfo{
        .title = "SmokeGame",
        .width = 1280,
        .height = 720,
        .flags = ox::WindowFlag::Centered | ox::WindowFlag::Resizable | ox::WindowFlag::HighPixelDensity,
      }
    )
    // next to the executable whatever directory the game was started from
    .with_assets_directory(base_dir / "Assets")
    .with_scripts("SmokeGame")
    .with(ox::DefaultModules{});

  const auto is_smoke_test = app.get_command_line_args().contains("--smoke-test");
  const auto is_ui_showcase = app.get_command_line_args().contains("--ui-showcase");
  app.with<ox::SmokeGame>(is_smoke_test, is_ui_showcase).run();

  return ox::SmokeGame::exit_code;
}
