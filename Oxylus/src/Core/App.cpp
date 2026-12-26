#include "Core/App.hpp"

#include <gir/gir.hpp>
#include <mutex>

#include "Asset/AssetManager.hpp"
#include "Core/EventSystem.hpp"
#include "Core/Input.hpp"
#include "Core/JobManager.hpp"
#include "Core/VFS.hpp"
#include "Core/Version.hpp"
#include "Render/RenderContext.hpp"
#include "Render/Renderer.hpp"
#include "Render/Window.hpp"
#include "Scene/Scene.hpp"
#include "UI/ImGuiRenderer.hpp"
#include "UI/UIScale.hpp"
#include "Utils/Log.hpp"

namespace ox {
App* App::instance_ = nullptr;

App::App(int argc, char** argv) {
  ZoneScoped;

  if (instance_) {
    OX_LOG_ERROR("Application already exists!");
    return;
  }

  instance_ = this;

  static auto logging_initialized = std::once_flag{};
  std::call_once(logging_initialized, [argc, argv]() -> void { Log::init(argc, argv); });

  instance_->command_line_args = AppCommandLineArgs{argc, argv};
}

App::~App() {
  is_running = false;
  instance_ = nullptr;
}

void App::set_instance(App* instance) { instance_ = instance; }

auto App::init(this App& self) -> void {
  if (self.command_line_args.contains("--verbose") || self.command_line_args.contains("-v")) {
    Log::set_verbose();
    OX_LOG_TRACE("Enabled verbose logging.");
  }

  const auto& build_info = engine_build_info();
  OX_LOG_INFO("Oxylus {} ({})", build_info.full_version, build_info.build_mode);

  if (self.working_directory.empty())
    self.working_directory = std::filesystem::current_path();
  else
    std::filesystem::current_path(self.working_directory);

  // a shipped game's resources and content are the same folder; the editor remounts ASSETS_DIR per project
  self.vfs.mount_dir(VFS::APP_DIR, self.assets_path);
  self.vfs.mount_dir(VFS::ASSETS_DIR, self.assets_path);
  self.vfs.mount_dir(VFS::COOKED_DIR, self.assets_path / VFS::COOKED_SUBDIR);

  if (self.window_info.has_value()) {
    self.window = Window::create(*self.window_info);
  }

  if (self.registry.has<Renderer>()) {
    self.render_context = std::make_unique<RenderContext>();
    self.render_context->context_cvar.initialize_ui_scale(
      self.window->get_content_scale(),
      self.window->get_dpi_scale()
    );

    const bool enable_validation = self.command_line_args.contains("--vulkan-validation");
    self.render_context->create_context(*self.window, enable_validation);
  }

  auto job_manager_init_result = self.job_manager.init();
  if (job_manager_init_result.has_value())
    OX_LOG_INFO("Initalized JobManager.");
  else
    OX_LOG_ERROR("Failed to initalize JobManager: {}", job_manager_init_result.error());

  auto event_system_init_result = self.event_system.init();
  if (event_system_init_result.has_value())
    OX_LOG_INFO("Initalized EventSystem.");
  else
    OX_LOG_ERROR("Failed to initalize EventSystem: {}", event_system_init_result.error());

  if (!self.registry.init()) {
    OX_LOG_ERROR("Stopping the app because a module failed to initialize.");
    self.is_running = false;
  }

  self.job_manager.wait();
}

auto App::step(this App& self) -> void {
  auto frame_limit = self.frame_limit;
  if (frame_limit <= 0 && self.render_context) {
    frame_limit = self.render_context->context_cvar.cvar_frame_limit.get();
  }
  if (frame_limit > 0) {
    self.timestep.set_max_frame_time(1000.0 / static_cast<f64>(frame_limit));
  } else {
    self.timestep.reset_max_frame_time();
  }

  self.timestep.on_update();

  self.run_deferred_tasks();

  if (self.window.has_value())
    self.window->update(self.timestep);

  if (!self.is_running)
    return;

  // before any module updates, so loads that finished on workers appear at a frame boundary
  if (self.registry.has<AssetManager>()) {
    self.mod<AssetManager>().commit();
  }

  self.registry.update(self.timestep);

  if (self.registry.has<Input>())
    self.mod<Input>().reset_pressed();
}

auto App::render_scene(this App& self, Scene& scene, std::function<auto()->void> draw_ui) -> void {
  ZoneScoped;

  auto& context = *self.render_context;
  auto module = context.begin_frame();
  if (!module) {
    return;
  }

  // the swapchain image is written once at the end, so nothing the scene does waits for the display to hand it over
  const auto extent = gir::Extent3D{context.swapchain_extent.width, context.swapchain_extent.height, 1};
  const auto image = module->transient_image({
    .extent = extent,
    .format = context.swapchain_format,
    .usage = gir::ImageUsage::ColorAttachment | gir::ImageUsage::Sampled | gir::ImageUsage::TransferSrc |
             gir::ImageUsage::TransferDst,
    .name = "game frame",
  });
  const auto size = glm::ivec2(extent.width, extent.height);
  scene.render(*module, image, {}, size, size, true);
  scene.render_ui(*module, image);

  if (self.registry.has<ImGuiRenderer>()) {
    auto& imgui = self.registry.get<ImGuiRenderer>();
    imgui.begin_frame(self.timestep.get_seconds(), self.window->get_logical_size(), self.window->get_real_size());
    if (draw_ui) {
      draw_ui();
    }
    imgui.end_frame(&scene.renderer_cvar.system);
    imgui.render(*module, image);
  }

  const auto swapchain_image = context.acquire_next_image(*module);
  module->copy_image(image, swapchain_image);
  context.end_frame(std::move(*module), swapchain_image);
}

auto App::run(this App& self) -> void {
  ZoneScoped;

  self.init();

  while (self.is_running) {
    self.step();
    FrameMark;
  }

  self.stop();
}

auto App::stop(this App& self) -> void {
  ZoneScoped;

  self.is_running = false;

  // Single point where the close is announced, so it fires no matter how the loop was left.
  std::ignore = self.event_system.emit<AppCloseEvent>(AppCloseEvent{});

  // Anything queued for "next frame" never got one. Run it while every module is still alive,
  // since those callbacks are how deferred destruction is expressed.
  self.run_deferred_tasks();

  self.job_manager.wait();

  // Modules release GPU resources in their deinit/destructor, so nothing may still be in flight.
  if (self.render_context != nullptr) {
    self.render_context->wait_idle();
  }

  self.registry.deinit();
  self.job_manager.wait();
  self.run_deferred_tasks();

  auto job_manager_deinit_result = self.job_manager.deinit();
  if (job_manager_deinit_result.has_value())
    OX_LOG_INFO("Deinitalized JobManager.");
  else
    OX_LOG_ERROR("Failed to deinitalize JobManager: {}", job_manager_deinit_result.error());

  auto event_system_deinit_result = self.event_system.deinit();
  if (event_system_deinit_result.has_value())
    OX_LOG_INFO("Deinitalized EventSystem.");
  else
    OX_LOG_ERROR("Failed to deinitalize EventSystem: {}", event_system_deinit_result.error());

  // The surface outlives the swapchain, and both outlive the window they were created from.
  if (self.render_context != nullptr) {
    self.render_context->destroy_context();
  }
  if (self.window.has_value()) {
    self.window->destroy();
  }
}

auto App::should_stop(this App& self) -> void {
  self.is_running = false; //
}

auto App::with_name(this App& self, std::string name) -> App& {
  self.name = name;
  return self;
}

auto App::with_window(this App& self, WindowInfo window_info) -> App& {
  self.window_info = window_info;
  return self;
}

auto App::with_working_directory(this App& self, const std::filesystem::path& dir) -> App& {
  self.working_directory = dir;
  return self;
}

auto App::with_assets_directory(this App& self, const std::filesystem::path& dir) -> App& {
  self.assets_path = dir;
  return self;
}

auto App::with_render_context(this App& self, std::unique_ptr<RenderContext> context) -> App& {
  self.render_context = std::move(context);
  return self;
}

auto App::with_scripts(this App& self, const std::filesystem::path& path) -> App& {
  self.scripts_path = path;
  return self;
}

auto App::with_workers(this App& self, const u32 count) -> App& {
  self.job_manager.set_thread_count(count);
  return self;
}

auto App::run_deferred_tasks(this App& self) -> void {
  {
    auto lock = std::unique_lock(self.mutex);
    std::swap(self.pending_tasks, self.processing_tasks);
  }

  for (auto& task : self.processing_tasks) {
    if (task) {
      task();
    }
  }

  self.processing_tasks.clear();
}

auto App::get_command_line_args(this const App& self) -> const AppCommandLineArgs& {
  return self.command_line_args; //
}

auto App::get_scripts_path(this const App& self) -> const std::filesystem::path& {
  return self.scripts_path; //
}

auto App::get_window() -> const Window& {
  OX_ASSERT(instance_->window.has_value());
  return instance_->window.value();
}

auto App::get_rendercontext() -> RenderContext& {
  return *instance_->render_context; //
}

auto App::get_ui_scale() -> f32 {
  return normalize_ui_scale_multiplier(get_rendercontext().context_cvar.cvar_ui_scale.get());
}

auto App::get_timestep() -> const Timestep& {
  return instance_->timestep; //
}

auto App::set_max_step_millis(f64 millis) -> void { instance_->timestep.max_step_millis = millis; }

auto App::get_vfs() -> VFS& {
  return instance_->vfs; //
}

auto App::get_job_manager() -> JobManager& {
  return instance_->job_manager; //
}

auto App::get_event_system() -> EventSystem& {
  return instance_->event_system; //
}
} // namespace ox
