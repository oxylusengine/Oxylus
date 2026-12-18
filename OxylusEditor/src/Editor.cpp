#include "Editor.hpp"

#include <ImGuizmo.h>
#include <algorithm>
#include <filesystem>
#include <icons/IconsMaterialDesignIcons.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <implot.h>
#include <vir/Program.hpp>
#include <vir/RenderGraph.hpp>

#include "Actions/ProjectActions.hpp"
#include "Actions/SceneActions.hpp"
#include "Asset/AssetImporter.hpp"
#include "Asset/AssetMeta.hpp"
#include "Core/App.hpp"
#include "Core/Enum.hpp"
#include "Core/Input.hpp"
#include "Core/JobManager.hpp"
#include "Core/VFS.hpp"
#include "Mcp/McpInstall.hpp"
#include "Mcp/McpTools.hpp"
#include "Panels/AboutPanel.hpp"
#include "Panels/ActivityLogPanel.hpp"
#include "Panels/AnimationEditorPanel.hpp"
#include "Panels/AssetManagerPanel.hpp"
#include "Panels/CinematicEditorPanel.hpp"
#include "Panels/ContentPanel.hpp"
#include "Panels/EditorSettingsPanel.hpp"
#include "Panels/InspectorPanel.hpp"
#include "Panels/JobsPanel.hpp"
#include "Panels/LoadingPanel.hpp"
#include "Panels/ParticleEditorPanel.hpp"
#include "Panels/ProjectPanel.hpp"
#include "Panels/SceneHierarchyPanel.hpp"
#include "Panels/TextEditorPanel.hpp"
#include "Render/RenderContext.hpp"
#include "Render/Window.hpp"
#include "UI/ImGuiRenderer.hpp"
#include "UI/RmlUI.hpp"
#include "UI/UI.hpp"
#include "Utils/AsyncResult.hpp"
#include "Utils/Command.hpp"

namespace ox {
Editor::Editor() = default;
Editor::~Editor() = default;

auto Editor::init(this Editor& self) -> std::expected<void, std::string> {
  ZoneScoped;

  ImPlot::CreateContext();

  const auto& command_line_args = App::get()->get_command_line_args();
  if (const auto project_index = command_line_args.get_index("--project"); project_index.has_value()) {
    const auto project_arg = command_line_args.get(project_index.value() + 1);
    if (project_arg.has_value()) {
      self.startup_project = std::filesystem::path(project_arg->arg_str);
    } else {
      OX_LOG_ERROR("--project needs the path of a .oxproj file");
    }
  }

  register_editor_tools(self.mcp_server);
  register_entity_tools(self.mcp_server);
  register_scene_tools(self.mcp_server);
  register_project_tools(self.mcp_server);
  register_settings_tools(self.mcp_server);
  register_asset_tools(self.mcp_server);
  register_file_tools(self.mcp_server);
  register_script_tools(self.mcp_server);
  register_view_tools(self.mcp_server);

  // the editor's own files are APP_DIR; game content only exists once a project mounts it
  auto& vfs = App::get_vfs();
  vfs.unmount_dir(VFS::ASSETS_DIR);
  vfs.mount_dir(VFS::COOKED_DIR, cache_dir());

  auto& job_man = App::get_job_manager();
  job_man.get_tracker().start_tracking();

  self.undo_redo_system = std::make_unique<UndoRedoSystem>();

  self.editor_theme.init();

  auto& input = App::mod<Input>();
  // the editor's shortcuts sit beside the game's actions rather than replacing their context
  input.set_context_persistent("editor", true);
  std::ignore = input.bind_action(
    ActionBinding{
      .action_id = "new_scene",
      .primary_inputs = {InputCode(ScanCode::N, ModCode::AnyControl)},
      .context = "editor",
      .on_pressed_callback = [&self](const ActionContext&) { self.new_scene(); }
    }
  );
  std::ignore = input.bind_action(
    ActionBinding{
      .action_id = "undo",
      .primary_inputs = {InputCode(ScanCode::Z, ModCode::AnyControl)},
      .context = "editor",
      .on_pressed_callback = [&self](const ActionContext&) { self.undo(); }
    }
  );
  std::ignore = input.bind_action(
    ActionBinding{
      .action_id = "redo",
      .primary_inputs = {InputCode(ScanCode::Y, ModCode::AnyControl)},
      .context = "editor",
      .on_pressed_callback = [&self](const ActionContext&) { self.redo(); }
    }
  );
  std::ignore = input.bind_action(
    ActionBinding{
      .action_id = "save_scene",
      .primary_inputs = {InputCode(ScanCode::S, ModCode::AnyControl)},
      .context = "editor",
      .on_pressed_callback = [&self](const ActionContext&) { self.save_scene(); }
    }
  );
  std::ignore = input.bind_action(
    ActionBinding{
      .action_id = "open_scene_file_dialog",
      .primary_inputs = {InputCode(ScanCode::O, ModCode::AnyControl)},
      .context = "editor",
      .on_pressed_callback = [&self](const ActionContext&) { self.open_scene_file_dialog(); }
    }
  );
  std::ignore = input.bind_action(
    ActionBinding{
      .action_id = "save_scene_as",
      .primary_inputs = {InputCode(ScanCode::S, ModCode::AnyControl | ModCode::AnyShift)},
      .context = "editor",
      .on_pressed_callback = [&self](const ActionContext&) { self.save_scene_as(); }
    }
  );
  std::ignore = input.bind_action(
    ActionBinding{
      .action_id = "fullscreen_viewport",
      .primary_inputs = {InputCode(ScanCode::F11)},
      .context = "editor",
      .on_pressed_callback = [&self](const ActionContext&) { self.main_viewport_panel.toggle_fullscreen(); }
    }
  );

  self.active_project = std::make_unique<Project>();

  self.editor_panel_registry.add<SceneHierarchyPanel>();
  self.editor_panel_registry.add<ContentPanel>();
  self.editor_panel_registry.add<InspectorPanel>();
  self.editor_panel_registry.add<EditorSettingsPanel>();
  self.editor_panel_registry.add<ProjectPanel>();
  // after ProjectPanel so its modal renders on top when a project hands off to it
  self.editor_panel_registry.add<LoadingPanel>();
  self.editor_panel_registry.add<AssetManagerPanel>();
  self.editor_panel_registry.add<ParticleEditorPanel>();
  self.editor_panel_registry.add<AnimationEditorPanel>();
  self.editor_panel_registry.add<CinematicEditorPanel>();
  auto activity_log_panel = self.editor_panel_registry.add<ActivityLogPanel>();
  activity_log_panel->set_system(&self.notification_system);
  self.editor_panel_registry.add<JobsPanel>();
  self.editor_panel_registry.add<TextEditorPanel>();
  self.editor_panel_registry.add<AboutPanel>();

  self.main_viewport_panel.init();

  auto& event_system = App::get_event_system();
  self.scene_play_handler = event_system
                              .subscribe<ScenePlayEvent>([&self](const ScenePlayEvent& e) {
                                self.editor_context.reset();
                                auto& sh = self.editor_panel_registry.get<SceneHierarchyPanel>();
                                sh.set_scene(nullptr);
                              })
                              .value_or(0);
  self.scene_stop_handler = event_system
                              .subscribe<SceneStopEvent>([&self](const SceneStopEvent& e) {
                                self.scene_manager.remove_scene(e.scene_id);
                                self.editor_context.reset();
                                auto& sh = self.editor_panel_registry.get<SceneHierarchyPanel>();
                                sh.set_scene(nullptr);
                              })
                              .value_or(0);

  Log::add_callback(
    "editor_notifications",
    [](void* user_data, const loguru::Message& message) {
      auto* e = reinterpret_cast<Editor*>(user_data);
      auto type = Notification::Type::Info;
      if (message.verbosity == loguru::NamedVerbosity::Verbosity_ERROR) {
        type = Notification::Type::Error;
      } else if (message.verbosity == loguru::NamedVerbosity::Verbosity_WARNING) {
        type = Notification::Type::Warn;
      } else if (message.verbosity == loguru::NamedVerbosity::Verbosity_INFO || message.verbosity > 0) {
        type = Notification::Type::Info;
      }
      auto notification = Notification(message.message, true, type);
      e->notification_system.add(std::move(notification));
    },
    &self,
    loguru::Verbosity_INFO
  );

  self.thumbnail_manager.init();

  return {};
}

auto Editor::deinit(this Editor& self) -> std::expected<void, std::string> {
  ZoneScoped;

  self.mcp_server.stop();

  // Modules tear down in reverse registration order, so the compiler and the asset manager an
  // in-flight scan is using are still alive here and will not be a frame later.
  wait_for_asset_scans();

  auto& job_man = App::get_job_manager();
  job_man.get_tracker().stop_tracking();

  auto& event_system = App::get_event_system();
  std::ignore = event_system.unsubscribe<ScenePlayEvent>(self.scene_play_handler);
  std::ignore = event_system.unsubscribe<SceneStopEvent>(self.scene_stop_handler);

  self.thumbnail_manager.deinit();

  self.main_viewport_panel.deinit();
  self.main_viewport_panel.reset();

  self.editor_panel_registry.get<SceneHierarchyPanel>().set_scene(nullptr);
  self.editor_context.reset();
  self.undo_redo_system->clear();
  self.scene_manager.reset();

  self.rml_live_reload.close();
#ifdef OX_DOTNET
  self.csharp_scripts.close();
#endif

  Log::remove_callback("editor_notifications");

  ImPlot::DestroyContext();

  return {};
}

auto Editor::update(this Editor& self, const Timestep& timestep) -> void {
  ZoneScoped;

  self.mcp_server.pump(self);
  self.editor_context.drop_dead_entity();

  if (self.startup_project.has_value()) {
    const auto project_file = self.startup_project.value();
    self.startup_project = nullopt;
    if (const auto opened = open_project(self, project_file); !opened) {
      OX_LOG_ERROR("--project {}: {}", project_file.string(), opened.error());
    }
  }

  poll_asset_scans();

  // the panels below read the notification containers, and workers only ever queue into them
  self.notification_system.drain_pending();

#ifdef OX_DOTNET
  const auto is_scripts_loading = self.csharp_scripts.is_loading();
#else
  const auto is_scripts_loading = false;
#endif

  // A scene names its assets by UUID, and those only exist once the scan has registered them, so
  // opening it waits for the import rather than landing on entities with missing meshes. Its C#
  // components only exist once the scripts load, and a save would write the scene without them.
  if (self.pending_start_scene.has_value() && !asset_scan_active() && !is_scripts_loading) {
    const auto scene_path = self.pending_start_scene.value();
    self.pending_start_scene = nullopt;
    if (!self.open_scene(scene_path)) {
      self.new_scene();
    }
  }

  self.editor_panel_registry.update_all();

  // before the scenes tick, which lays the reloaded documents out this frame
  self.rml_live_reload.update();

  auto& shp = self.editor_panel_registry.get<SceneHierarchyPanel>();
  self.main_viewport_panel.update(timestep, &shp);

#ifdef OX_DOTNET
  self.csharp_scripts.update(self.main_viewport_panel.is_any_scene_playing());
#endif

  auto& render_context = App::get_rendercontext();
  auto& imgui_renderer = App::mod<ImGuiRenderer>();
  auto& window = App::get_window();

  const auto frame = render_context.new_frame();
  if (!frame) {
    // a minimized window has no swapchain to draw into
    if (frame.error() == VK_NOT_READY) {
      return;
    }

    OX_LOG_FATAL("failed to start frame ({})", std::to_underlying(frame.error()));
  }

  self.thumbnail_manager.update();

  imgui_renderer.keyboard_input_enabled = !self.main_viewport_panel.is_any_scene_playing();

  self.editor_theme.sync_scale(App::get_ui_scale());
  imgui_renderer.begin_frame(timestep.get_seconds(), window.get_logical_size(), window.get_real_size());
  ImGuizmo::SetImGuiContext(ImGui::GetCurrentContext());
  ImGuizmo::BeginFrame();

  // panels render their scenes as they draw, each one ahead of this frame's UI on the same queue
  self.render(*frame);

  auto* scene = self.get_selected_scene();
  imgui_renderer.end_frame(scene ? &scene->renderer_cvar.system : nullptr);

  // the UI over the swapchain image, recorded again only when the swapchain is replaced
  if (!self.frame_program || self.frame_program_generation != frame->generation) {
    self.frame_program.reset();

    auto module = vir::Module{};
    auto image = render_context.acquire_next_image(module);
    image = module.clear(image, vir::ClearValue::rgba_f32(0.0f, 0.0f, 0.0f, 1.0f));
    image = imgui_renderer.record(module, image, self.imgui_variables);
    module.present(image);

    auto compiled = render_context.compile(std::move(module));
    if (!compiled) {
      OX_LOG_ERROR("failed to compile the editor frame ({})", std::to_underlying(compiled.error()));
      return;
    }

    self.frame_program = std::make_unique<vir::Program>(std::move(*compiled));
    self.frame_program_generation = frame->generation;
  }

  imgui_renderer.bind(*self.frame_program, self.imgui_variables);
  const auto ticket = render_context.execute(*self.frame_program);
  if (!ticket) {
    if (ticket.error() == VK_ERROR_OUT_OF_DATE_KHR) {
      self.frame_program.reset();
      render_context.handle_resize();
      return;
    }

    OX_LOG_ERROR("failed to present the editor frame ({})", std::to_underlying(ticket.error()));
    return;
  }

  // anything released this frame waits for everything the frame submitted
  render_context.seal_retirements(*ticket);
}

auto Editor::render(this Editor& self, const SwapchainInfo& swapchain_info) -> void {
  ZoneScoped;

  auto& job_man = App::get_job_manager();

  // only transitions are sent, a spinner per frame would also bump the activity log's repeat count
  job_man.get_tracker().active_names(self.active_job_names);
  std::erase(self.active_job_names, "Completion callback");
  for (const auto& name : self.active_job_names) {
    if (std::ranges::find(self.loading_job_names, name) == self.loading_job_names.end()) {
      self.notification_system.add(Notification(name, false, Notification::Type::Loading));
    }
  }

  for (const auto& name : self.loading_job_names) {
    if (std::ranges::find(self.active_job_names, name) == self.active_job_names.end()) {
      self.notification_system.add(Notification(name, true, Notification::Type::Loading));
    }
  }

  std::swap(self.loading_job_names, self.active_job_names);
  self.notification_system.draw();

  if (self.editor_cvar.cvar_show_style_editor.get())
    ImGui::ShowStyleEditor();
  if (self.editor_cvar.cvar_show_imgui_demo.get())
    ImGui::ShowDemoWindow();

  constexpr ImGuiDockNodeFlags dockspace_flags = ImGuiDockNodeFlags_PassthruCentralNode;

  constexpr ImGuiWindowFlags window_flags = ImGuiWindowFlags_MenuBar | ImGuiWindowFlags_NoDocking |
                                            ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoNavFocus |
                                            ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar |
                                            ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                                            ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoSavedSettings;

  const float bottom_bar_height = UI::scale(30.0f);

  ImGuiViewport* viewport = ImGui::GetMainViewport();
  ImGui::SetNextWindowPos(viewport->WorkPos);
  ImGui::SetNextWindowSize(ImVec2(viewport->WorkSize.x, viewport->WorkSize.y - bottom_bar_height));
  ImGui::SetNextWindowViewport(viewport->ID);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
  if (ImGui::Begin("DockSpace", nullptr, window_flags)) {
    ImGui::PopStyleVar(3);

    const ImGuiIO& io = ImGui::GetIO();
    if (io.ConfigFlags & ImGuiConfigFlags_DockingEnable) {
      self.dockspace_id = ImGui::GetID("MainDockspace");
      ImGui::DockSpace(self.dockspace_id, ImVec2(0.0f, 0.0f), dockspace_flags);
    }

    if (self.pending_layout.has_value()) {
      self.set_docking_layout(self.pending_layout.value());
      self.pending_layout = nullopt;
      self.main_viewport_panel.update_dockspace();
    }

    self.main_viewport_panel.on_render(swapchain_info);

    if (!self.main_viewport_panel.is_fullscreen()) {
      self.editor_panel_registry.render_all(swapchain_info);
    }

    self.draw_menubar();

    static bool dock_layout_initalized = false;
    if (!dock_layout_initalized) {
      self.set_docking_layout(self.current_layout);
      dock_layout_initalized = true;
    }
  }

  ImGui::End();

  self.draw_bottom_toolbar(bottom_bar_height);

  if (self.editor_cvar.cvar_mcp_cursor.as_bool()) {
    self.agent_cursor.draw(self, self.mcp_server.is_working());
  }
}

void Editor::reset(this Editor& self) {
  ZoneScoped;

  self.main_viewport_panel.reset();

  auto& sh = self.editor_panel_registry.get<SceneHierarchyPanel>();
  sh.set_scene(nullptr);

  self.undo_redo_system->clear();
  self.editor_context.reset();
  self.mcp_server.held_assets.clear();
  self.scene_manager.reset();
}

auto Editor::new_scene(this Editor& self) -> EditorScene* {
  ZoneScoped;

  App::get_rendercontext().wait();

  const auto scene_id = self.scene_manager.new_scene();
  self.scene_manager.load_default_scene(scene_id);
  auto scene = self.scene_manager.get_scene(scene_id);
  self.main_viewport_panel.add_new_scene(scene);

  return scene.get();
}

auto Editor::open_scene(this Editor& self, const std::filesystem::path& path)
  -> std::expected<EditorScene*, std::string> {
  ZoneScoped;

  if (auto* open = self.scene_manager.find_edit_scene(path)) {
    std::ignore = focus_scene(self, *open);

    return open;
  }

  const auto scene_id = self.scene_manager.load_scene(path);
  if (!scene_id.has_value()) {
    return std::unexpected(fmt::format("could not load '{}', see the log", path.string()));
  }

  auto scene = self.scene_manager.get_scene(scene_id.value());
  self.main_viewport_panel.add_new_scene(scene);

  return scene.get();
}

void Editor::open_scene_file_dialog() {
  ZoneScoped;

  const auto& window = App::get_window();
  FileDialogFilter dialog_filters[] = {{.name = "Oxylus scene file(.oxscene)", .pattern = "oxscene"}};
  window.show_dialog({
    .kind = DialogKind::OpenFile,
    .user_data = this,
    .callback =
      [](void* user_data, const c8* const* files, i32) {
        auto* e = static_cast<Editor*>(user_data);
        if (!e || !files || !*files) {
          return;
        }

        const auto first_path_cstr = *files;
        const auto first_path_len = std::strlen(first_path_cstr);
        const auto path = std::string(first_path_cstr, first_path_len);
        if (!path.empty())
          e->open_scene(path);
      },
    .title = "Oxylus scene file...",
    .default_path = std::filesystem::current_path(),
    .filters = dialog_filters,
    .multi_select = false,
  });
}

void Editor::save_scene() {
  ZoneScoped;

  auto* focused_viewport = main_viewport_panel.get_focused_viewport();
  if (!focused_viewport)
    return;

  auto* scene = focused_viewport->get_scene();

  if (!scene || scene->is_playing()) {
    return;
  }

  if (!scene->get_path().empty()) {
    if (const auto saved = save_scene_to(*scene, nullopt); !saved) {
      OX_LOG_ERROR("Couldn't save the scene: {}", saved.error());
    }
  } else {
    save_scene_as();
  }
}

auto Editor::sync_terrain_edits_asset(Scene& scene, const std::filesystem::path& scene_path) -> std::filesystem::path {
  ZoneScoped;

  if (scene.terrain == nullptr || !scene.terrain_entity || !scene.terrain_entity.has<TerrainComponent>()) {
    return {};
  }

  auto& c = scene.terrain_entity.get_mut<TerrainComponent>();
  auto& asset_man = App::mod<AssetManager>();

  if (!c.terrain_edits) {
    if (!scene.terrain->edits_dirty) {
      return {};
    }

    auto edits_path = scene_path;
    edits_path.replace_extension(".oxterrain");

    // loads the still empty payload the readback fills in, and the component holds its reference
    c.terrain_edits = AssetHandle<TerrainEdits>::acquire(asset_man.create_asset(AssetType::Terrain, edits_path));
    scene.terrain_edits_ref = c.terrain_edits.uuid();
  }

  scene.sync_terrain_edits();

  auto asset = asset_man.get_asset(c.terrain_edits.uuid());

  return asset ? App::get_vfs().to_physical(asset->path) : std::filesystem::path{};
}

auto Editor::save_scene_to(this Editor& self, EditorScene& editor_scene, option<std::filesystem::path> path)
  -> std::expected<std::shared_ptr<AsyncResult<std::filesystem::path>>, std::string> {
  ZoneScoped;

  if (editor_scene.is_playing()) {
    return std::unexpected("stop the scene before saving");
  }

  auto target = path.has_value() ? path.value() : editor_scene.get_path();
  if (target.empty()) {
    return std::unexpected("the scene has no file yet, give a path");
  }

  if (target.extension() != ".oxscene") {
    return std::unexpected(fmt::format("'{}' must end in .oxscene", target.string()));
  }

  std::error_code error;
  if (const auto parent = target.parent_path(); !parent.empty() && !std::filesystem::is_directory(parent, error)) {
    return std::unexpected(fmt::format("the folder '{}' does not exist", parent.string()));
  }

  auto status = std::make_shared<AsyncResult<std::filesystem::path>>();
  App::defer_to_next_frame([&self, scene = &editor_scene, scene_path = std::move(target), save_status = status] {
    // a scene is called what its file is called
    auto scene_name = scene_path.stem().string();
    if (scene->get_scene()->scene_name != scene_name) {
      scene->get_scene()->scene_name = std::move(scene_name);
      if (auto* viewport = self.main_viewport_panel.find_viewport(scene)) {
        viewport->set_name(fmt::format("Viewport:{}", scene->get_scene()->scene_name));
      }
    }

    // The readback records GPU work, so it has to finish here on the main thread; the job below
    // only writes files.
    auto edits_path = sync_terrain_edits_asset(*scene->get_scene(), scene_path);
    // a scrubbed cinematic has written into the live scene, and the file has to hold the authored
    // values instead
    scene->get_scene()->restore_cinematics();
    auto edits_uuid = UUID{};
    if (!edits_path.empty()) {
      edits_uuid = scene->get_scene()->terrain_edits_ref;
    }

    auto& job_man = App::get_job_manager();
    job_man.push_job_name("Saving scene");
    job_man.submit(Job::create([scene, scene_path, edits_path, edits_uuid, save_status] {
      const auto is_saved = scene->get_scene()->save_to_file(scene_path);
      // a scene saved for the first time gets its sidecar, and so its UUID, now rather than on the next scan. A warm
      // one is already registered and this only reads its sidecar
      import_asset(App::mod<AssetManager>(), scene_path);
      if (edits_uuid) {
        export_asset(App::mod<AssetManager>(), edits_uuid, edits_path);
      }
      scene->set_path(scene_path);
      if (is_saved) {
        save_status->finish(scene_path);
      } else {
        save_status->fail(fmt::format("the scene file '{}' could not be written", scene_path.string()));
      }
    }));
    job_man.pop_job_name();
  });

  return status;
}

void Editor::save_scene_as() {
  ZoneScoped;

  auto* focused_viewport = main_viewport_panel.get_focused_viewport();
  if (!focused_viewport)
    return;

  auto* focused_viewport_scene = focused_viewport->get_scene();
  if (!focused_viewport_scene || focused_viewport_scene->is_playing())
    return;

  const auto& window = App::get_window();
  FileDialogFilter dialog_filters[] = {{.name = "Oxylus Scene(.oxscene)", .pattern = "oxscene"}};
  struct UData {
    Editor* editor = {};
    EditorScene* scene = {};
  };

  const auto u_data = new UData{.editor = this, .scene = focused_viewport_scene};

  window.show_dialog({
    .kind = DialogKind::SaveFile,
    .user_data = u_data,
    .callback =
      [](void* user_data, const c8* const* files, i32) {
        const auto udata = static_cast<UData*>(user_data);
        if (!files || !*files) {
          if (udata) {
            delete udata;
          }
          return;
        }

        const auto first_path_cstr = *files;
        const auto first_path_len = std::strlen(first_path_cstr);
        const auto path = std::string(first_path_cstr, first_path_len);

        if (!path.empty()) {
          auto scene_path = std::filesystem::path(path);
          if (scene_path.extension() != ".oxscene") {
            scene_path += ".oxscene";
          }

          if (const auto saved = udata->editor->save_scene_to(*udata->scene, scene_path); !saved) {
            OX_LOG_ERROR("Couldn't save the scene: {}", saved.error());
          }
        }

        delete udata;
      },
    .title = "New Scene...",
    .default_path = "NewScene.oxscene",
    .filters = dialog_filters,
    .multi_select = false,
  });
}

void Editor::set_docking_layout(this Editor& self, EditorLayout layout) {
  ZoneScoped;

  self.current_layout = layout;
  ImGui::DockBuilderRemoveNode(self.dockspace_id);
  ImGui::DockBuilderAddNode(self.dockspace_id, ImGuiDockNodeFlags_PassthruCentralNode);

  const ImVec2 size = ImGui::GetMainViewport()->WorkSize;
  ImGui::DockBuilderSetNodeSize(self.dockspace_id, size);

  if (layout == EditorLayout::BigViewport) {
    const ImGuiID
      right_dock = ImGui::DockBuilderSplitNode(self.dockspace_id, ImGuiDir_Right, 0.8f, nullptr, &self.dockspace_id);
    ImGuiID
      left_dock = ImGui::DockBuilderSplitNode(self.dockspace_id, ImGuiDir_Left, 0.2f, nullptr, &self.dockspace_id);
    const ImGuiID left_split_dock = ImGui::DockBuilderSplitNode(left_dock, ImGuiDir_Down, 0.4f, nullptr, &left_dock);

    ImGui::DockBuilderDockWindow(self.main_viewport_panel.get_id(), right_dock);
    ImGui::DockBuilderDockWindow(self.editor_panel_registry.get<SceneHierarchyPanel>().get_id(), left_dock);
    ImGui::DockBuilderDockWindow(self.editor_panel_registry.get<ContentPanel>().get_id(), left_split_dock);
    ImGui::DockBuilderDockWindow(self.editor_panel_registry.get<InspectorPanel>().get_id(), left_dock);
  } else if (layout == EditorLayout::Classic) {
    const ImGuiID
      right_dock = ImGui::DockBuilderSplitNode(self.dockspace_id, ImGuiDir_Right, 0.2f, nullptr, &self.dockspace_id);
    ImGuiID
      left_dock = ImGui::DockBuilderSplitNode(self.dockspace_id, ImGuiDir_Left, 0.85f, nullptr, &self.dockspace_id);
    const ImGuiID left_bottom_dock = ImGui::DockBuilderSplitNode(left_dock, ImGuiDir_Down, 0.3f, nullptr, &left_dock);
    const ImGuiID
      left_vertical_split_dock = ImGui::DockBuilderSplitNode(left_dock, ImGuiDir_Left, 0.2f, nullptr, &left_dock);

    ImGui::DockBuilderDockWindow(self.editor_panel_registry.get<InspectorPanel>().get_id(), right_dock);
    ImGui::DockBuilderDockWindow(self.main_viewport_panel.get_id(), left_dock);
    ImGui::DockBuilderDockWindow(self.editor_panel_registry.get<ContentPanel>().get_id(), left_bottom_dock);
    ImGui::DockBuilderDockWindow(
      self.editor_panel_registry.get<SceneHierarchyPanel>().get_id(),
      left_vertical_split_dock
    );
  }

  ImGui::DockBuilderFinish(self.dockspace_id);
}

void Editor::reset_current_docking_layout() {
  ZoneScoped;

  set_docking_layout(current_layout);

  main_viewport_panel.update_dockspace();
}

auto Editor::cook_assets_into(this Editor& self, const std::filesystem::path& folder)
  -> std::expected<std::shared_ptr<AsyncResult<std::filesystem::path>>, std::string> {
  ZoneScoped;

  if (self.cooking_assets.exchange(true, std::memory_order_acq_rel)) {
    return std::unexpected("a cook is already running");
  }

  auto& vfs = App::get_vfs();
  if (!vfs.is_mounted_dir(VFS::ASSETS_DIR)) {
    self.cooking_assets.store(false, std::memory_order_release);
    return std::unexpected("no project assets are mounted, open a project first");
  }

  // a .cooked subfolder, so the cook never prunes anything in the folder that was picked
  auto assets_dir = vfs.resolve_physical_dir(VFS::ASSETS_DIR, "");
  auto output_dir = folder / VFS::COOKED_SUBDIR;

  auto status = std::make_shared<AsyncResult<std::filesystem::path>>();
  auto& job_man = App::get_job_manager();
  job_man.push_job_name("Cooking assets");
  job_man.submit(
    Job::create(
      [&self, source_directory = std::move(assets_dir), output_directory = std::move(output_dir), status]() -> void {
        const auto is_ok = cook_project_assets(source_directory, output_directory);
        if (!is_ok) {
          OX_LOG_ERROR("Cooking assets into {} failed, see the errors above.", output_directory);
        }

        self.cooking_assets.store(false, std::memory_order_release);
        if (is_ok) {
          status->finish(output_directory);
        } else {
          status->fail(fmt::format("cooking into '{}' failed, see the log", output_directory.string()));
        }
      }
    )
  );
  job_man.pop_job_name();

  return status;
}

void Editor::draw_menubar(this Editor& self) {
  ZoneScoped;

  if (ImGui::BeginMenuBar()) {
    if (ImGui::BeginMenu("File")) {
      ImGui::Separator();
      if (ImGui::MenuItem("Launcher...")) {
        self.editor_panel_registry.get<ProjectPanel>().visible = true;
      }
      ImGui::Separator();
      if (ImGui::MenuItem("Exit")) {
        App::get()->should_stop();
      }
      ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Edit")) {
      ImGui::BeginDisabled(self.undo_redo_system->get_undo_count() < 1);
      if (ImGui::MenuItem("Undo", "Ctrl + Z")) {
        self.undo();
      }
      ImGui::EndDisabled();
      ImGui::BeginDisabled(self.undo_redo_system->get_redo_count() < 1);
      if (ImGui::MenuItem("Redo", "Ctrl + Y")) {
        self.redo();
      }
      ImGui::EndDisabled();
      if (ImGui::MenuItem("Settings")) {
        self.editor_panel_registry.get<EditorSettingsPanel>().visible = true;
      }
      ImGui::EndMenu();
    }
#ifdef OX_DOTNET
    if (self.csharp_scripts.is_open() && ImGui::BeginMenu("Scripts")) {
      ImGui::BeginDisabled(!self.csharp_scripts.can_attach_debugger());
      if (ImGui::MenuItem("Attach Debugger...")) {
        self.csharp_scripts.attach_debugger();
      }
      ImGui::EndDisabled();

      auto is_waiting_on_play = self.editor_cvar.cvar_wait_for_debugger.as_bool();
      if (ImGui::MenuItem("Wait for Debugger on Play", nullptr, &is_waiting_on_play)) {
        self.editor_cvar.cvar_wait_for_debugger.set(is_waiting_on_play);
        self.editor_cvar.save();
      }

      ImGui::Separator();
      ImGui::TextDisabled(self.csharp_scripts.is_debugger_attached() ? "Debugger attached" : "No debugger attached");
      ImGui::EndMenu();
    }
#endif
    if (ImGui::BeginMenu("Window")) {
      ImGui::MenuItem("Inspector", nullptr, &self.editor_panel_registry.get<InspectorPanel>().visible);
      ImGui::MenuItem("Scene hierarchy", nullptr, &self.editor_panel_registry.get<SceneHierarchyPanel>().visible);
      ImGui::MenuItem("Text Editor", nullptr, &self.editor_panel_registry.get<TextEditorPanel>().visible);
      ImGui::MenuItem("Particle Editor", nullptr, &self.editor_panel_registry.get<ParticleEditorPanel>().visible);
      ImGui::MenuItem("Cinematic Editor", nullptr, &self.editor_panel_registry.get<CinematicEditorPanel>().visible);
      if (App::has_mod<RmlUI>()) {
        auto& rml_ui = App::mod<RmlUI>();
        auto* scene = self.get_selected_scene();
        auto* rml_context = scene ? scene->get_rml_context() : nullptr;
        auto is_debugger_visible = rml_ui.is_debugger_visible(rml_context);
        ImGui::BeginDisabled(!rml_context);
        if (ImGui::MenuItem("UI Debugger", "F8", &is_debugger_visible)) {
          if (is_debugger_visible) {
            rml_ui.show_debugger(rml_context);
          } else {
            rml_ui.hide_debugger();
          }
        }

        ImGui::EndDisabled();
      }

      if (ImGui::BeginMenu("Layout")) {
        if (ImGui::MenuItem("Classic")) {
          self.set_docking_layout(EditorLayout::Classic);
        }
        if (ImGui::MenuItem("Big Viewport")) {
          self.set_docking_layout(EditorLayout::BigViewport);
        }
        ImGui::EndMenu();
      }
      ImGui::EndMenu();
    }

    if (ImGui::BeginMenu("Assets")) {
      if (ImGui::MenuItem("Asset Manager")) {
        self.editor_panel_registry.get<AssetManagerPanel>().visible = true;
      }

      auto& vfs = App::get_vfs();
      const auto cooking = self.cooking_assets.load(std::memory_order_acquire);
      ImGui::BeginDisabled(!vfs.is_mounted_dir(VFS::ASSETS_DIR) || cooking);
      if (ImGui::MenuItem(cooking ? "Cooking Assets..." : "Cook Assets (test)...")) {
        App::get_window().show_dialog({
          .kind = DialogKind::OpenFolder,
          .user_data = &self,
          .callback =
            [](void* user_data, const c8* const* files, i32) {
              auto* editor = static_cast<Editor*>(user_data);
              if (!editor || !files || !*files) {
                return;
              }

              auto folder = std::filesystem::path(std::string(*files));
              App::defer_to_next_frame([editor, f = std::move(folder)]() -> void {
                std::ignore = editor->cook_assets_into(f);
              });
            },
          .title = "Cook assets into (a game build's Assets folder works)",
          .default_path = vfs.resolve_physical_dir(VFS::ASSETS_DIR, "").parent_path(),
          .multi_select = false,
        });
      }
      ImGui::EndDisabled();
      UI::tooltip_hover(
        "Optional, for testing: runs the cook a game build does (rcli --cook-assets) into the chosen folder's "
        ".cooked subfolder, the layout a game reads. Editing and shipping never need it."
      );
      ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Tools")) {
      if (ImGui::BeginMenu("MCP")) {
        const auto& mcp = self.mcp_server;
        if (mcp.is_running) {
          ImGui::TextDisabled("listening on http://127.0.0.1:%u/mcp", static_cast<u32>(mcp.bound_port));
        } else if (mcp.last_error.empty()) {
          ImGui::TextDisabled("not running");
        } else {
          ImGui::TextDisabled("not running: %s", mcp.last_error.c_str());
        }

        auto is_mcp_enabled = self.editor_cvar.cvar_mcp_enabled.as_bool();
        if (ImGui::MenuItem("Enabled", nullptr, &is_mcp_enabled)) {
          self.editor_cvar.cvar_mcp_enabled.set(is_mcp_enabled);
          self.editor_cvar.save();
        }

        auto is_cursor_shown = self.editor_cvar.cvar_mcp_cursor.as_bool();
        if (ImGui::MenuItem("Show Agent Cursor", nullptr, &is_cursor_shown)) {
          self.editor_cvar.cvar_mcp_cursor.set(is_cursor_shown);
          self.editor_cvar.save();
        }

        ImGui::Separator();

        const auto has_project = self.active_project && !self.active_project->get_project_directory().empty();
        const auto project_dir = has_project ? self.active_project->get_project_directory() : std::filesystem::path();

        ImGui::BeginDisabled(!mcp.is_running);
        if (ImGui::MenuItem("Copy Claude Code command")) {
          const auto command = mcp_claude_command(mcp.bound_port);
          ImGui::SetClipboardText(command.c_str());
          OX_LOG_INFO("Copied: {}", command);
        }
        ImGui::EndDisabled();

        ImGui::BeginDisabled(!has_project);
        if (ImGui::MenuItem("Copy stdio config")) {
          const auto config = mcp_stdio_config(std::filesystem::absolute(project_dir));
          ImGui::SetClipboardText(config.c_str());
          OX_LOG_INFO("Copied: {}", config);
        }

        if (ImGui::MenuItem("Install agent files into project")) {
          install_agent_files(std::filesystem::absolute(project_dir));
        }
        ImGui::EndDisabled();

        ImGui::EndMenu();
      }
      ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Help")) {
      if (ImGui::MenuItem("About")) {
        self.editor_panel_registry.get<AboutPanel>().visible = true;
      }
      ImGui::EndMenu();
    }
    ImGui::SameLine();

    {
      // Project name text
      const std::string& project_name = self.active_project->get_config().name;
      ImGui::SetCursorPos(
        ImVec2(ImGui::GetMainViewport()->Size.x - UI::scale(10.0f) - ImGui::CalcTextSize(project_name.c_str()).x, 0)
      );
      ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.2f, 0.2f, 0.2f, 0.7f));
      ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.2f, 0.2f, 0.2f, 0.7f));
      ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.2f, 0.2f, 0.2f, 0.7f));
      ImGui::Button(project_name.c_str());
      ImGui::PopStyleColor(3);
    }

    ImGui::EndMenuBar();
  }
}

void Editor::draw_bottom_toolbar(this Editor& self, float height) {
  ZoneScoped;

  ImGuiViewport* viewport = ImGui::GetMainViewport();
  ImGui::SetNextWindowPos(ImVec2(viewport->WorkPos.x, viewport->WorkPos.y + viewport->WorkSize.y - height));
  ImGui::SetNextWindowSize(ImVec2(viewport->WorkSize.x, height));
  ImGui::SetNextWindowViewport(viewport->ID);

  constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoDocking |
                                     ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                                     ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus;

  ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, UI::scale(ImVec2(8.0f, 4.0f)));
  ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
  ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
  ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.11f, 0.11f, 0.11f, 1.0f));

  if (ImGui::Begin("##BottomToolbar", nullptr, flags)) {
    auto& content_panel = self.editor_panel_registry.get<ContentPanel>();
    auto content_panel_text = fmt::format("{} {}", content_panel.get_icon(), "Content Panel");
    const bool was_content_visible = content_panel.visible;
    if (was_content_visible)
      ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));

    if (
      UI::toggle_button(
        content_panel_text.c_str(),
        content_panel.visible,
        {},
        1.0f,
        1.0f,
        ImGuiButtonFlags_None,
        ImGuiCol_Header
      )
    ) {
      content_panel.visible = !content_panel.visible;
    }
    if (ImGui::IsItemHovered())
      ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

    if (was_content_visible)
      ImGui::PopStyleColor();

    ImGui::SameLine();

    auto activity_log_text = fmt::format("{} {}", ICON_MDI_FORUM, "Activity Log");
    auto& activity_log_panel_state = self.editor_panel_registry.get<ActivityLogPanel>().visible;
    const bool was_activity_log_visible = activity_log_panel_state;

    if (was_activity_log_visible)
      ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));

    if (
      UI::toggle_button(
        activity_log_text.c_str(),
        activity_log_panel_state,
        {},
        1.0f,
        1.0f,
        ImGuiButtonFlags_None,
        ImGuiCol_Header
      )
    ) {
      activity_log_panel_state = !activity_log_panel_state;
    }
    if (ImGui::IsItemHovered())
      ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

    if (was_activity_log_visible)
      ImGui::PopStyleColor();

    ImGui::SameLine();

    auto& jobs_panel = self.editor_panel_registry.get<JobsPanel>();
    const bool was_jobs_visible = jobs_panel.visible;
    const auto stall_threshold = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
      std::chrono::duration<f32>(jobs_panel.stall_seconds)
    );
    const auto stalled_jobs = App::get_job_manager().get_tracker().count_stalled(stall_threshold);
    const auto jobs_text = stalled_jobs > 0 ? fmt::format("{} {} stalled", ICON_MDI_ALERT, stalled_jobs)
                                            : fmt::format("{} Jobs", ICON_MDI_COGS);

    if (stalled_jobs > 0)
      ImGui::PushStyleColor(ImGuiCol_Text, Gruvbox::bright_yellow.Value);
    else if (was_jobs_visible)
      ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));

    if (
      UI::toggle_button(jobs_text.c_str(), jobs_panel.visible, {}, 1.0f, 1.0f, ImGuiButtonFlags_None, ImGuiCol_Header)
    ) {
      jobs_panel.visible = !jobs_panel.visible;
    }
    if (ImGui::IsItemHovered())
      ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

    if (stalled_jobs > 0 || was_jobs_visible)
      ImGui::PopStyleColor();

    if (stalled_jobs > 0)
      UI::tooltip_hover("Jobs have been running longer than the stall threshold. Click to open the Jobs panel");

    ImGui::SameLine();
    ImGui::SeparatorEx(ImGuiSeparatorFlags_Vertical);
    ImGui::SameLine();

    ImGui::TextDisabled("Cmd: `~` to open console");

    const auto& io = ImGui::GetIO();
    auto last_notification = self.notification_system.get_last_notification();
    if (last_notification.has_value()) {
      auto& notif = *last_notification;
      std::string icon_text = {};
      ImColor icon_color = {};
      switch (notif.type) {
        case Notification::Info:
          icon_text = ICON_MDI_INFORMATION;
          icon_color = Gruvbox::bright_blue;
          break;
        case Notification::Warn:
          icon_text = ICON_MDI_ALERT;
          icon_color = Gruvbox::bright_yellow;
          break;
        case Notification::Error:
          icon_text = ICON_MDI_EXCLAMATION;
          icon_color = Gruvbox::bright_red;
          break;
        case Notification::Loading:
          icon_text = ICON_MDI_PROGRESS_CLOCK;
          icon_color = Gruvbox::bright_aqua;
          break;
      }

      const float max_width = UI::scale(600.0f);
      const float padding_x = UI::scale(8.0f);
      const float spacing = UI::scale(6.0f);
      const float icon_width = ImGui::CalcTextSize(icon_text.c_str()).x;
      const float title_width = ImGui::CalcTextSize(notif.title.c_str()).x;
      const float content_width = icon_width + spacing + title_width + padding_x * 2.0f;
      const float button_width = std::min(content_width, max_width);

      const float min_pos_x = ImGui::GetItemRectMax().x + UI::scale(8.0f);
      const float pos_x = std::max(min_pos_x, ImGui::GetWindowWidth() - button_width - UI::scale(16.0f));
      ImGui::SameLine(pos_x);

      const ImVec4 btn_bg = activity_log_panel_state ? ImVec4(0.22f, 0.22f, 0.22f, 0.9f)
                                                     : ImVec4(0.16f, 0.16f, 0.16f, 0.0f);
      ImGui::PushStyleColor(ImGuiCol_Button, btn_bg);
      ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.26f, 0.26f, 0.26f, 1.0f));
      ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.32f, 0.32f, 0.32f, 1.0f));
      ImGui::PushStyleColor(
        ImGuiCol_Border,
        activity_log_panel_state ? ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive) : Gruvbox::dark1.Value
      );
      ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
      ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, UI::scale(4.0f));

      if (ImGui::ButtonEx("##BottomBarNotification", ImVec2(button_width, 0))) {
        activity_log_panel_state = !activity_log_panel_state;
      }

      ImGui::PopStyleVar(2);
      ImGui::PopStyleColor(4);

      const ImVec2 btn_min = ImGui::GetItemRectMin();
      const ImVec2 btn_max = ImGui::GetItemRectMax();
      auto* draw_list = ImGui::GetWindowDrawList();

      const float text_y = btn_min.y + (btn_max.y - btn_min.y - ImGui::GetTextLineHeight()) * 0.5f;
      const float icon_x = btn_min.x + padding_x;
      draw_list->AddText({icon_x, text_y}, ImU32(icon_color), icon_text.c_str());

      const float text_x = icon_x + icon_width + spacing;
      const float text_max_x = btn_max.x - padding_x;
      if (text_max_x > text_x) {
        ImGui::RenderTextEllipsis(
          draw_list,
          {text_x, text_y},
          {text_max_x, text_y + ImGui::GetTextLineHeight()},
          text_max_x,
          notif.title.data(),
          notif.title.data() + notif.title.size(),
          nullptr
        );
      }

      if (ImGui::IsItemHovered()) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
        if (ImGui::BeginTooltip()) {
          ImGui::TextColored(icon_color.Value, "%s", icon_text.c_str());
          ImGui::SameLine();
          ImGui::TextUnformatted(notif.title.c_str());
          ImGui::Spacing();
          ImGui::TextDisabled("Click to toggle Activity Log");
          ImGui::EndTooltip();
        }
      }
    }
  }

  ImGui::End();
  ImGui::PopStyleColor();
  ImGui::PopStyleVar(3);
}

auto Editor::undo(this Editor& self) -> bool {
  ZoneScoped;

  const auto is_stepped = self.undo_redo_system->undo();
  self.editor_context.drop_dead_entity();

  return is_stepped;
}

auto Editor::redo(this Editor& self) -> bool {
  ZoneScoped;

  const auto is_stepped = self.undo_redo_system->redo();
  self.editor_context.drop_dead_entity();

  return is_stepped;
}
} // namespace ox
