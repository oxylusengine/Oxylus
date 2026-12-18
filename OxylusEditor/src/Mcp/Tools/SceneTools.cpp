#include <algorithm>
#include <filesystem>
#include <fmt/format.h>
#include <memory>
#include <string>
#include <tracy/Tracy.hpp>
#include <tuple>
#include <utility>
#include <vector>

#include "Actions/EntityActions.hpp"
#include "Actions/SceneActions.hpp"
#include "Editor.hpp"
#include "Mcp/McpArgs.hpp"
#include "Mcp/McpRefs.hpp"
#include "Mcp/McpTools.hpp"
#include "Scripting/SceneScript.hpp"
#include "Utils/AsyncResult.hpp"
#include "Utils/Command.hpp"
#include "Utils/Log.hpp"

#ifdef OX_DOTNET
  #include "Core/App.hpp"
  #include "Scripting/DotNetScripting.hpp"
#endif

namespace ox {
constexpr static f32 RAYCAST_DEFAULT_DISTANCE = 1000.0f;
constexpr static f64 MAX_SCRIPT_NAMES = 100.0;

struct SceneOpenArgs {
  option<ExistingPath> path = nullopt;

  auto declare(this auto& self, auto& args) -> void {
    args.optional("path", self.path, "project-relative .oxscene file, default a new empty scene");
  }

  auto aim(this const SceneOpenArgs& self, Editor&) -> AgentAim {
    return self.path.has_value() ? aim_at(self.path->path) : AgentAim{};
  }
};

static auto scene_open(Editor& editor, const SceneOpenArgs& args) -> ToolResult {
  ZoneScoped;

  if (!args.path.has_value()) {
    const auto* created = editor.new_scene();

    return fmt::format("created scene {}", std::to_underlying(created->get_id()));
  }

  const auto& path = args.path->path;
  if (path.extension() != ".oxscene") {
    return std::unexpected(fmt::format("'{}' is not an .oxscene file", path.generic_string()));
  }

  const auto opened = editor.open_scene(path);
  if (!opened) {
    return std::unexpected(opened.error());
  }

  std::ignore = focus_scene(editor, **opened);

  return fmt::format("opened scene {}", std::to_underlying((*opened)->get_id()));
}

struct SceneSaveArgs : SceneArgs {
  option<ProjectPath> path = nullopt;

  auto declare(this auto& self, auto& args) -> void {
    self.SceneArgs::declare(args);
    args.optional("path", self.path, "project-relative .oxscene path to save as, default the scene's own file");
  }
};

static auto scene_save(Editor& editor, const SceneSaveArgs& args) -> ToolResult {
  ZoneScoped;

  auto path = option<std::filesystem::path>(nullopt);
  if (args.path.has_value()) {
    path = args.path->path;
  }

  const auto status = editor.save_scene_to(*args.scene.editor_scene, path);
  if (!status) {
    return std::unexpected(status.error());
  }

  return McpResult::pending([&editor, save_status = *status]() -> option<ToolAnswer> {
    if (!save_status->is_ready()) {
      return nullopt;
    }

    if (!save_status->result) {
      return std::unexpected(save_status->result.error());
    }

    return McpContent(fmt::format("saved {}", project_relative_text(editor, *save_status->result)));
  });
}

// close and focus name their scene, there is no active one to fall back to
struct SceneTargetArgs {
  SceneArg scene = {};

  auto declare(this auto& self, auto& args) -> void {
    args.required("scene", self.scene, "scene id from editor_state");
  }
};

static auto scene_close(Editor& editor, const SceneTargetArgs& args) -> ToolResult {
  ZoneScoped;

  const auto id = args.scene.editor_scene->get_id();
  const auto was_playing = args.scene.editor_scene->is_playing();
  if (const auto closed = close_scene(editor, *args.scene.editor_scene); !closed) {
    return std::unexpected(closed.error());
  }

  return McpResult::pending([&editor, id, was_playing]() -> option<ToolAnswer> {
    if (editor.scene_manager.find_scene(id) != nullptr) {
      return nullopt;
    }

    return McpContent(
      fmt::format(
        "closed scene {}{}",
        std::to_underlying(id),
        was_playing ? " (stopped the play scene)" : ", unsaved changes are lost, the editor does not track them"
      )
    );
  });
}

static auto scene_focus(Editor& editor, const SceneTargetArgs& args) -> ToolResult {
  ZoneScoped;

  if (const auto focused = focus_scene(editor, *args.scene.editor_scene); !focused) {
    return std::unexpected(focused.error());
  }

  const auto id = args.scene.editor_scene->get_id();

  return McpResult::pending([&editor, id]() -> option<ToolAnswer> {
    const auto* active = active_scene(editor);
    if (active == nullptr || active->get_id() != id) {
      return nullopt;
    }

    return McpContent(fmt::format("scene {} is active", std::to_underlying(id)));
  });
}

struct SceneRunArgs : SceneArgs {
  // the play and stop buttons are at the top center of the viewport
  auto aim(this const SceneRunArgs& self, Editor&) -> AgentAim {
    return {.spot = ViewSpot{.scene = self.scene.editor_scene->get_id(), .uv = {0.5f, 0.025f}}};
  }
};

static auto scene_play(Editor& editor, const SceneRunArgs& args) -> ToolResult {
  ZoneScoped;

  const auto start = play_scene(editor, *args.scene.editor_scene, false);
  if (!start) {
    return std::unexpected(start.error());
  }

  const auto source = args.scene.editor_scene->get_id();
  const auto is_debugger_skipped = *start == PlayStart::StartedWithoutDebugger;

  return McpResult::pending([&editor, source, is_debugger_skipped]() -> option<ToolAnswer> {
    if (editor.scene_manager.find_scene(source) == nullptr) {
      return std::unexpected(std::string("the scene was closed before the play scene started"));
    }

    const auto* play = editor.scene_manager.find_play_scene(source);
    if (play == nullptr) {
      return nullopt;
    }

    return McpContent(
      fmt::format(
        "play scene {} started from scene {}. Edits there are not undoable and vanish at Stop{}",
        std::to_underlying(play->get_id()),
        std::to_underlying(source),
        is_debugger_skipped ? ". 'Wait for Debugger on Play' is on and was ignored for this call" : ""
      )
    );
  });
}

static auto scene_stop(Editor& editor, const SceneRunArgs& args) -> ToolResult {
  ZoneScoped;

  const auto stopped = stop_scene(editor, *args.scene.editor_scene);
  if (!stopped) {
    return std::unexpected(stopped.error());
  }

  return McpResult::pending([&editor, id = *stopped]() -> option<ToolAnswer> {
    if (editor.scene_manager.find_scene(id) != nullptr) {
      return nullopt;
    }

    return McpContent(fmt::format("stopped play scene {}", std::to_underlying(id)));
  });
}

struct SceneRaycastArgs : SceneArgs {
  glm::vec3 origin = {};
  glm::vec3 direction = {};
  f32 max_distance = RAYCAST_DEFAULT_DISTANCE;

  auto declare(this auto& self, auto& args) -> void {
    self.SceneArgs::declare(args);
    args.required("origin", self.origin, "ray start in world space");
    args.required("direction", self.direction, "ray direction, need not be normalized");
    args.optional("max_distance", self.max_distance, "ray length", {.min = 0.001});
  }

  auto aim(this const SceneRaycastArgs& self, Editor&) -> AgentAim {
    return {.spot = WorldSpot{.scene = self.scene.editor_scene->get_id(), .position = self.origin}};
  }
};

static auto vec3_text(const glm::vec3 value) -> std::string {
  return fmt::format("[{:.3f}, {:.3f}, {:.3f}]", value.x, value.y, value.z);
}

static auto scene_raycast(Editor&, const SceneRaycastArgs& args) -> ToolResult {
  ZoneScoped;

  if (glm::length(args.direction) < 1e-6f) {
    return std::unexpected("argument 'direction' must not be zero");
  }

  auto& scene = *args.scene.scene;
  const auto hit = scene.raycast(args.origin, args.direction, args.max_distance);
  if (!hit.has_value()) {
    return std::string("no hit");
  }

  const auto entity = hit->entity != 0 && scene.world.is_alive(hit->entity) ? scene.world.entity(hit->entity)
                                                                            : flecs::entity::null();

  return fmt::format(
    "hit {} point {} normal {} distance {:.3f}",
    entity.id() != 0 ? entity_ref_text(entity) : std::string("a body without an entity"),
    vec3_text(hit->point),
    vec3_text(hit->normal),
    hit->distance
  );
}

struct SceneScriptsArgs : SceneArgs {
  std::vector<std::string> add = {};
  std::vector<std::string> remove = {};

  auto declare(this auto& self, auto& args) -> void {
    self.SceneArgs::declare(args);
    args.optional("add", self.add, "SceneBehaviour type names to add, see script_status", {.max = MAX_SCRIPT_NAMES});
    args.optional("remove", self.remove, "type names to remove", {.max = MAX_SCRIPT_NAMES});
  }

  auto aim(this const SceneScriptsArgs&, Editor& editor) -> AgentAim {
    return {.spot = PanelSpot{.window_id = editor.editor_panel_registry.get<SceneHierarchyPanel>().get_id()}};
  }
};

static auto scene_scripts_listing(const Scene& scene) -> std::string {
  auto entries = std::vector<std::pair<std::string, std::string>>();
  for (const auto& [key, script] : scene.get_scripts()) {
    entries.emplace_back(key.type_name, script->display_name());
  }

  if (entries.empty()) {
    return "the scene has no scripts";
  }

  std::ranges::sort(entries);
  auto out = std::string();
  for (const auto& [type_name, display_name] : entries) {
    out += fmt::format("{}{} ({})", out.empty() ? "" : "\n", type_name, display_name);
  }

  return out;
}

// why `name` can't be added to a scene, nothing when it can
static auto scene_behaviour_error(const std::string_view name) -> ArgStatus {
#ifdef OX_DOTNET
  auto kind = OxScriptKind::None;
  if (App::has_mod<DotNetScripting>()) {
    for (const auto& type : App::mod<DotNetScripting>().script_types) {
      if (type.name == name) {
        kind = type.kind;
      }
    }
  }

  if (kind == OxScriptKind::None) {
    return std::unexpected("no such script type, see script_status");
  }

  if (kind != OxScriptKind::SceneBehaviour) {
    return std::unexpected("not a SceneBehaviour, entity behaviours go through ScriptComponent");
  }

  return {};
#else
  std::ignore = name;

  return std::unexpected("C# scripting is not compiled into this editor");
#endif
}

// adds or removes the script, which is what both the edit and its undo come down to
static auto apply_script(const std::weak_ptr<Scene>& weak_scene, const std::string& name, const bool is_add) -> void {
  const auto scene = weak_scene.lock();
  if (!scene) {
    return;
  }

  if (!is_add) {
    scene->remove_script(ScriptKey{.type_name = name});

    return;
  }

  if (const auto added = scene->add_script_type(name); !added) {
    OX_LOG_ERROR("{}", added.error());
  }
}

static auto record_script(EditTransaction& tx, const std::weak_ptr<Scene>& weak_scene, std::string name, bool is_add)
  -> void {
  tx.record(
    std::make_unique<LambdaCommand>(
      [weak_scene, name, is_add] { apply_script(weak_scene, name, is_add); },
      [weak_scene, name, is_add] { apply_script(weak_scene, name, !is_add); },
      "mcp: scene_scripts"
    )
  );
}

static auto scene_scripts_edit(EditTransaction& tx, Scene& scene, const SceneScriptsArgs& args)
  -> std::expected<std::string, std::string> {
  const auto weak_scene = std::weak_ptr<Scene>(args.scene.scene);
  auto report = std::string();

  for (const auto& name : args.remove) {
    const auto key = ScriptKey{.type_name = name};
    if (!scene.get_scripts().contains(key)) {
      return std::unexpected(fmt::format("remove '{}': the scene has no such script", name));
    }

    scene.remove_script(key);
    record_script(tx, weak_scene, name, false);
    report += fmt::format("removed {}\n", name);
  }

  for (const auto& name : args.add) {
    if (const auto error = scene_behaviour_error(name); !error) {
      return std::unexpected(fmt::format("add '{}': {}", name, error.error()));
    }

    if (scene.get_scripts().contains(ScriptKey{.type_name = name})) {
      return std::unexpected(fmt::format("add '{}': the scene already has this script", name));
    }

    if (const auto added = scene.add_script_type(name); !added) {
      return std::unexpected(fmt::format("add '{}': {}", name, added.error()));
    }

    record_script(tx, weak_scene, name, true);
    report += fmt::format("added {}\n", name);
  }

  return report;
}

static auto scene_scripts(Editor& editor, const SceneScriptsArgs& args) -> ToolResult {
  ZoneScoped;

  auto& scene = *args.scene.scene;
  if (args.add.empty() && args.remove.empty()) {
    return scene_scripts_listing(scene);
  }

  auto tx = begin_edit(editor, scene, "mcp: scene_scripts");
  auto report = scene_scripts_edit(tx, scene, args);
  if (!report) {
    const auto is_undone = tx.rollback();

    return std::unexpected(
      fmt::format(
        "{}. {}",
        report.error(),
        is_undone ? "Nothing was applied"
                  : "The scene is in Play mode, so the steps before this one were applied and can't be undone"
      )
    );
  }

  if (!tx.is_recording) {
    *report += "note: the scene is in Play mode, this edit is not undoable and is lost at Stop\n";
  }

  tx.commit();

  return *report;
}

auto register_scene_tools(McpServer& server) -> void {
  ZoneScoped;

  add_tool(
    server,
    {
      .name = "scene_open",
      .title = "Open scene",
      .description = "Opens a project .oxscene file, or a new empty scene without a path, and returns its scene id. "
                     "A scene that is already open is focused instead.",
    },
    scene_open
  );

  add_tool(
    server,
    {
      .name = "scene_save",
      .title = "Save scene",
      .description = "Saves a scene and waits for the file to be written. A scene without a file yet needs a path. "
                     "Play scenes cannot be saved.",
      .is_idempotent = true,
      .timeout_ms = 60000,
    },
    scene_save
  );

  add_tool(
    server,
    {
      .name = "scene_close",
      .title = "Close scene",
      .description = "Closes a scene. Unsaved changes are lost, the editor does not track them, so save first. "
                     "Closing a play scene stops it. A scene with a running play scene cannot be closed.",
      .is_destructive = true,
    },
    scene_close
  );

  add_tool(
    server,
    {
      .name = "scene_focus",
      .title = "Focus scene",
      .description = "Makes a scene the active one: its viewport takes focus and the hierarchy and inspector follow.",
      .is_idempotent = true,
    },
    scene_focus
  );

  add_tool(
    server,
    {
      .name = "scene_play",
      .title = "Play scene",
      .description = "Starts play mode. The runtime runs in a copy of the scene with its own id, which is returned. "
                     "A C# build may run first. Waits until the play scene exists.",
      .timeout_ms = 120000,
    },
    scene_play
  );

  add_tool(
    server,
    {
      .name = "scene_stop",
      .title = "Stop scene",
      .description = "Stops play mode and discards the play scene. Takes the play scene or the edit scene it came "
                     "from. Waits until the play scene is gone.",
      .timeout_ms = 60000,
    },
    scene_stop
  );

  add_tool(
    server,
    {
      .name = "scene_raycast",
      .title = "Raycast scene",
      .description = "Casts a ray against the scene's physics bodies, so only entities with colliders can be hit, and "
                     "terrain. Returns the first hit entity, point, normal and distance, or no hit. Play scenes have "
                     "the live physics state.",
      .is_read_only = true,
      .is_idempotent = true,
    },
    scene_raycast
  );

  add_tool(
    server,
    {
      .name = "scene_scripts",
      .title = "Scene scripts",
      .description = "Lists the scene's scripts as 'type_name (display_name)', or adds and removes them. Only "
                     "SceneBehaviour types can be added. Removes apply first. One call is one undo step, but undoing "
                     "a remove creates a fresh script and a removed script's runtime state is not restored. If any "
                     "name fails, everything the call did is undone.",
    },
    scene_scripts
  );
}
} // namespace ox
