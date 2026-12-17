#pragma once

#include <atomic>
#include <string>
#include <vector>
#include <vir/Fwd.hpp>

#include "Core/EventSystem.hpp"
#include "Mcp/AgentCursor.hpp"
#include "Mcp/McpServer.hpp"
#include "Panels/EditorPanelRegistry.hpp"
#include "Panels/MainViewportPanel.hpp"
#include "Panels/SceneHierarchyPanel.hpp"
#include "Project/Project.hpp"
#include "UI/ImGuiRenderer.hpp"
#include "Utils/Command.hpp"
#include "Utils/EditorCVar.hpp"
#include "Utils/EditorContext.hpp"
#include "Utils/EditorTheme.hpp"
#include "Utils/Notification.hpp"
#include "Utils/RmlLiveReload.hpp"
#include "Utils/SceneManager.hpp"
#include "Utils/ThumbnailManager.hpp"

#ifdef OX_DOTNET
  #include "Scripting/CSharpScripts.hpp"
#endif

namespace ox {
template <typename T>
struct AsyncResult;

class Editor {
public:
  constexpr static auto MODULE_NAME = "Editor";

  Editor();
  ~Editor();

  struct ViewportSceneLoadEvent {};

  struct ScenePlayEvent {
    SceneID scene_id;

    ScenePlayEvent(SceneID s) : scene_id(s) {}
  };

  struct SceneStopEvent {
    SceneID scene_id;

    SceneStopEvent(SceneID s) : scene_id(s) {}
  };

  enum class EditorLayout { Classic = 0, BigViewport };

  EditorCVar editor_cvar;

  // Panels
  MainViewportPanel main_viewport_panel = {};
  EditorPanelRegistry editor_panel_registry = {};

  SceneManager scene_manager = {};

  std::unique_ptr<Project> active_project = nullptr;
  // Set when a project opens, consumed once its asset scan has registered everything the scene names.
  option<std::filesystem::path> pending_start_scene = nullopt;
  // from `--project`, opened on the first update
  option<std::filesystem::path> startup_project = nullopt;

  EditorTheme editor_theme;

  ThumbnailManager thumbnail_manager;

  // Layout
  ImGuiID dockspace_id;
  EditorLayout current_layout = EditorLayout::Classic;
  // applied at the start of the next drawn frame, the dock builder needs an ImGui frame
  option<EditorLayout> pending_layout = nullopt;

  std::unique_ptr<UndoRedoSystem> undo_redo_system = nullptr;

  NotificationSystem notification_system = {};
  RmlLiveReload rml_live_reload = {};

  McpServer mcp_server = {};
  AgentCursor agent_cursor = {};

#ifdef OX_DOTNET
  CSharpScripts csharp_scripts;
#endif

  HandlerId scene_play_handler = {};
  HandlerId scene_stop_handler = {};

  auto init(this Editor& self) -> std::expected<void, std::string>;
  auto deinit(this Editor& self) -> std::expected<void, std::string>;

  auto update(this Editor& self, const Timestep& timestep) -> void;
  auto render(this Editor& self, const SwapchainInfo& swapchain_info) -> void;

  // Removes all viewports then adds one and resets the SceneManager
  auto reset(this Editor& self) -> void;

  auto new_scene(this Editor& self) -> EditorScene*;

  // Loads the scene from the path and appends the scene to the first viewport panel
  // focuses the scene when the file is already open
  auto open_scene(this Editor& self, const std::filesystem::path& path) -> std::expected<EditorScene*, std::string>;

  auto open_scene_file_dialog() -> void;
  auto save_scene() -> void;
  auto save_scene_as() -> void;
  auto save_scene_to(this Editor& self, EditorScene& scene, option<std::filesystem::path> path)
    -> std::expected<std::shared_ptr<AsyncResult<std::filesystem::path>>, std::string>;

  auto get_context() -> EditorContext& { return editor_context; }

  // false when there is nothing left to step
  auto undo(this Editor& self) -> bool;
  auto redo(this Editor& self) -> bool;

  auto get_selected_scene() -> Scene* {
    auto* sh_scene = editor_panel_registry.get<SceneHierarchyPanel>().get_scene();
    if (sh_scene) {
      return sh_scene->get_scene().get();
    }

    return nullptr;
  }

  auto set_docking_layout(this Editor& self, EditorLayout layout) -> void;
  auto reset_current_docking_layout() -> void;

  // refuses when a cook is already running or no assets are mounted, the result is the output folder once the cook
  // finishes
  auto cook_assets_into(this Editor& self, const std::filesystem::path& folder)
    -> std::expected<std::shared_ptr<AsyncResult<std::filesystem::path>>, std::string>;

private:
  // Context
  EditorContext editor_context = {};

  std::unique_ptr<vir::Program> frame_program = {};
  ImGuiVariables imgui_variables = {};
  u64 frame_program_generation = 0;

  // the optional test cook runs on a worker, one at a time
  std::atomic<bool> cooking_assets = false;

  // names of jobs with a spinner up, and this frame's scratch to diff them against
  std::vector<std::string> loading_job_names = {};
  std::vector<std::string> active_job_names = {};

  auto save_project(const std::string& path) -> void;

  // Points the terrain at an edits asset (creating one next to the scene the first time it is
  // painted) and refreshes its payload from the GPU. Returns the file the asset exports to.
  static auto sync_terrain_edits_asset(Scene& scene, const std::filesystem::path& scene_path) -> std::filesystem::path;

  auto draw_menubar(this Editor& self) -> void;
  void draw_bottom_toolbar(this Editor& self, float height);
};
} // namespace ox
