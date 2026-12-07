#pragma once

#include "Core/AppCommandLineArgs.hpp"
#include "Core/EventSystem.hpp"
#include "Core/JobManager.hpp"
#include "Core/ModuleRegistry.hpp"
#include "Core/VFS.hpp"
#include "Render/Fwd.hpp"
#include "Render/Window.hpp"
#include "Utils/Timestep.hpp"

namespace ox {
class ImGuiLayer;
class RenderContext;
class Scene;
struct GameFrame;
struct ProjectSettings;

struct WindowResizeEvent {
  u32 width = 0;
  u32 height = 0;
};

struct AppCloseEvent {};

class App {
public:
  App(int argc, char** argv);
  ~App();

  static App* get() { return instance_; }
  static void set_instance(App* instance);

  auto init(this App& self) -> void;
  auto step(this App& self) -> void;
  auto render_scene(this App& self, Scene& scene, std::function<auto()->void> draw_ui = {})
    -> std::expected<vir::SubmitTicket, VkResult>;
  auto run(this App& self) -> void;
  auto stop(this App& self) -> void;
  auto should_stop(this App& self) -> void;

  auto with_name(this App& self, std::string name) -> App&;
  auto with_window(this App& self, WindowInfo window_info) -> App&;
  auto with_working_directory(this App& self, const std::filesystem::path& dir) -> App&;
  auto with_assets_directory(this App& self, const std::filesystem::path& dir) -> App&;
  // for headless tools and tests that bring their own device, `init` makes one for a window
  auto with_render_context(this App& self, std::unique_ptr<RenderContext> context) -> App&;
  // the game's C# scripts published with NativeAOT, relative to the executable and without the platform's library
  // extension. DotNetScripting loads them at init
  auto with_scripts(this App& self, const std::filesystem::path& path) -> App&;

  // Sets the number of worker threads for the JobManager, overriding the default hardware-based auto-detection.
  auto with_workers(this App& self, const u32 count) -> App&;

  template <typename F>
  static void defer_to_next_frame(F&& func) {
    std::function<void()> task = std::forward<F>(func);

    auto lock = std::unique_lock(get()->mutex);
    get()->pending_tasks.push_back(std::move(task));
  }

  template <typename T, typename... Args>
  auto with(this App& self, Args&&... args) -> App& {
    ZoneScoped;

    self.registry.add<T>(std::forward<Args>(args)...);

    return self;
  }

  template <typename... Modules>
  auto with(this App& self, std::tuple<Modules...>) -> App& {
    (..., [&] {
      self.with<Modules>();
    }());

    return self;
  }

  template <typename T>
  static auto mod() -> T& {
    return get()->registry.get<T>();
  }

  template <typename T>
  static auto has_mod() -> bool {
    return get()->registry.has<T>();
  }

  auto with_frame_limit(this App& self, i32 frame_limit) -> App& {
    self.frame_limit = frame_limit;
    return self;
  }

  auto get_command_line_args(this const App& self) -> const AppCommandLineArgs&;
  auto get_scripts_path(this const App& self) -> const std::filesystem::path&;

  static auto get_window() -> const Window&;
  static auto has_window() -> bool { return instance_ && instance_->window.has_value(); }
  static auto get_rendercontext() -> RenderContext&;
  static auto get_ui_scale() -> f32;
  static auto get_timestep() -> const Timestep&;
  static auto set_max_step_millis(f64 millis) -> void;
  static auto get_vfs() -> VFS&;
  static auto get_project_settings() -> const ProjectSettings&;
  static auto set_project_settings(ProjectSettings settings) -> void;
  static auto get_job_manager() -> JobManager&;
  static auto get_event_system() -> EventSystem&;

private:
  static App* instance_;

  std::shared_mutex mutex;
  std::vector<std::function<void()>> pending_tasks;
  std::vector<std::function<void()>> processing_tasks;

  std::string name = "Oxylus App";
  std::filesystem::path assets_path = "Assets";
  std::filesystem::path working_directory = {};
  std::filesystem::path scripts_path = {};
  AppCommandLineArgs command_line_args = {};
  option<WindowInfo> window_info = nullopt;

  std::unique_ptr<ProjectSettings> project_settings;
  std::unique_ptr<RenderContext> render_context;
  std::unique_ptr<GameFrame> game_frame;
  option<Window> window = nullopt;

  VFS vfs = {};
  JobManager job_manager = {};
  EventSystem event_system = {};
  ModuleRegistry registry = {};

  Timestep timestep = {};
  i32 frame_limit = 0;

  bool is_running = true;

  auto run_deferred_tasks(this App& self) -> void;
};

App* create_application(const AppCommandLineArgs& args);
} // namespace ox
