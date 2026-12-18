#include <algorithm>
#include <chrono>
#include <ctime>
#include <fmt/chrono.h>
#include <fmt/format.h>
#include <memory>
#include <ranges>
#include <span>
#include <string>
#include <tracy/Tracy.hpp>
#include <vector>

#include "Actions/SceneActions.hpp"
#include "Asset/AssetManager.hpp"
#include "Core/App.hpp"
#include "Core/JobManager.hpp"
#include "Core/VFS.hpp"
#include "Editor.hpp"
#include "Mcp/McpArgs.hpp"
#include "Mcp/McpRefs.hpp"
#include "Mcp/McpTools.hpp"
#include "OS/File.hpp"
#include "OS/OS.hpp"
#include "Panels/LoadingPanel.hpp"
#include "Panels/SceneHierarchyPanel.hpp"
#include "Panels/ViewportPanel.hpp"
#include "Project/Project.hpp"
#include "UI/ImGuiRenderer.hpp"
#include "UI/RuntimeConsole.hpp"
#include "Utils/StringUtils.hpp"

namespace ox {
constexpr static usize STATE_JOB_NAMES = 8;
constexpr static usize STATE_PROBLEMS = 5;
constexpr static usize STATE_TITLE_CHARS = 200;

enum class LogSeverity : u8 { Info, Warn, Error };

template <>
struct ArgEnum<LogSeverity> {
  constexpr static std::pair<std::string_view, LogSeverity> VALUES[] = {
    {"info", LogSeverity::Info},
    {"warn", LogSeverity::Warn},
    {"error", LogSeverity::Error},
  };
};

template <>
struct ArgEnum<Editor::EditorLayout> {
  constexpr static std::pair<std::string_view, Editor::EditorLayout> VALUES[] = {
    {"classic", Editor::EditorLayout::Classic},
    {"big_viewport", Editor::EditorLayout::BigViewport},
  };
};

template <>
struct ArgEnum<ViewGizmoMode> {
  constexpr static std::pair<std::string_view, ViewGizmoMode> VALUES[] = {
    {"none", ViewGizmoMode::None},
    {"translate", ViewGizmoMode::Translate},
    {"rotate", ViewGizmoMode::Rotate},
    {"scale", ViewGizmoMode::Scale},
    {"universal", ViewGizmoMode::Universal},
  };
};

template <>
struct ArgEnum<ViewGizmoSpace> {
  constexpr static std::pair<std::string_view, ViewGizmoSpace> VALUES[] = {
    {"local", ViewGizmoSpace::Local},
    {"world", ViewGizmoSpace::World},
  };
};

static auto one_line(std::string_view text, usize max_chars) -> std::string {
  auto out = std::string(text.substr(0, max_chars));
  std::ranges::replace(out, '\n', ' ');
  std::ranges::replace(out, '\r', ' ');

  return out;
}

static auto severity_of(Notification::Type type) -> LogSeverity {
  switch (type) {
    case Notification::Warn : return LogSeverity::Warn;
    case Notification::Error: return LogSeverity::Error;
    default                 : return LogSeverity::Info;
  }
}

static auto severity_letter(Notification::Type type) -> c8 {
  switch (severity_of(type)) {
    case LogSeverity::Warn : return 'W';
    case LogSeverity::Error: return 'E';
    default                : return 'I';
  }
}

static auto local_time_text(std::chrono::system_clock::time_point time) -> std::string {
  const auto local = os::local_time(std::chrono::system_clock::to_time_t(time));

  return local.has_value() ? fmt::format("{:%H:%M:%S}", local.value()) : std::string("--:--:--");
}

static auto entity_count(Scene& scene) -> usize {
  auto count = 0_sz;
  scene.world.query_builder<TransformComponent>()
    .with(flecs::Disabled)
    .optional()
    .build()
    .each([&count](flecs::entity entity, TransformComponent&) {
      if (!entity.has<Hidden>()) {
        count += 1;
      }
    });

  return count;
}

static auto write_project(JsonWriter& writer, Editor& editor) -> void {
  auto& project = *editor.active_project;

  writer.key("project");
  if (project.get_project_file_path().empty()) {
    writer = nullptr;

    return;
  }

  const auto& config = project.get_config();
  writer.begin_obj();
  writer["name"] = config.name;
  writer["dir"] = project.get_project_directory().generic_string();
  writer["assets"] = config.asset_directory.generic_string();
  if (!config.start_scene.empty()) {
    writer["start_scene"] = config.start_scene;
  }

  if (!config.scripts_project.empty()) {
    writer["scripts_project"] = config.scripts_project.generic_string();
  }

#ifdef OX_DOTNET
  writer["csharp"] = true;
#else
  writer["csharp"] = false;
#endif
  writer.end_obj();
}

static auto write_scenes(JsonWriter& writer, Editor& editor) -> void {
  const auto* active = active_scene(editor);
  const auto* focused_viewport = editor.main_viewport_panel.get_focused_viewport();
  const auto* focused = focused_viewport != nullptr ? focused_viewport->get_scene() : nullptr;

  writer.key("scenes");
  writer.begin_array();
  editor.scene_manager.for_each_scene([&](SceneID id, EditorScene& scene) {
    writer.begin_obj();
    writer["id"] = std::to_underlying(id);
    if (scene.is_valid()) {
      writer["name"] = scene.get_scene()->scene_name;
    }

    if (!scene.get_path().empty()) {
      writer["path"] = project_relative_text(editor, scene.get_path());
    }

    writer["state"] = scene.is_playing() ? "Play" : "Edit";
    if (&scene == active) {
      writer["active"] = true;
    }

    if (&scene == focused) {
      writer["focused"] = true;
    }

    if (scene.is_playing() && scene.source != SceneID::Invalid) {
      writer["source"] = std::to_underlying(scene.source);
    }

    writer["entities"] = static_cast<u64>(scene.is_valid() ? entity_count(*scene.get_scene()) : 0);
    writer.end_obj();
  });
  writer.end_array();
}

static auto write_selection(JsonWriter& writer, Editor& editor) -> void {
  const auto& context = editor.get_context();

  writer.key("selection");
  if (context.type == EditorContext::Type::None) {
    writer = nullptr;

    return;
  }

  writer.begin_obj();
  switch (context.type) {
    case EditorContext::Type::Entity: {
      const auto is_alive = context.entity.has_value() && context.entity->is_alive();
      writer["entity"] = is_alive ? entity_ref_text(*context.entity) : std::string("gone");
      break;
    }
    case EditorContext::Type::File  : writer["file"] = context.str.value_or(""); break;
    case EditorContext::Type::Script: writer["script"] = context.str.value_or(""); break;
    default                         : break;
  }
  writer.end_obj();
}

static auto write_panels(JsonWriter& writer, Editor& editor) -> void {
  writer.key("panels");
  writer.begin_array();
  for (const auto& panel : editor.editor_panel_registry.panel_metadata) {
    if (*panel.visible) {
      writer.str(panel.name);
    }
  }
  writer.end_array();
}

static auto write_activity(JsonWriter& writer, Editor& editor) -> void {
  auto names = std::vector<std::string>();
  App::get_job_manager().get_tracker().active_names(names);

  writer.key("jobs");
  writer.begin_obj();
  writer["running"] = static_cast<u64>(names.size());
  if (!names.empty()) {
    writer.key("names");
    writer.begin_array();
    for (const auto& name : std::span(names).first(std::min(names.size(), STATE_JOB_NAMES))) {
      writer.str(name);
    }
    writer.end_array();
  }
  writer.end_obj();

  writer.key("asset_scan");
  if (asset_scan_active()) {
    const auto progress = asset_scan_progress();
    writer.begin_obj();
    writer["compiled"] = fmt::format("{}/{}", progress.compiled_completed, progress.compiled_total);
    writer["registered"] = fmt::format("{}/{}", progress.registered_completed, progress.registered_total);
    writer["file"] = progress.current_file;
    writer.end_obj();
  } else {
    writer = "idle";
  }

#ifdef OX_DOTNET
  writer.key("scripts");
  writer.begin_obj();
  writer["open"] = editor.csharp_scripts.is_open();
  writer["building"] = editor.csharp_scripts.is_building();
  writer["loading"] = editor.csharp_scripts.is_loading();
  writer.end_obj();
#else
  std::ignore = editor;
#endif
}

static auto write_stack(JsonWriter& writer, std::string_view name, const std::vector<std::unique_ptr<Command>>& stack)
  -> void {
  writer.key(name);
  writer.begin_obj();
  writer["count"] = static_cast<u64>(stack.size());
  if (!stack.empty()) {
    writer["top"] = stack.back()->get_id();
  }
  writer.end_obj();
}

static auto write_problems(JsonWriter& writer, Editor& editor) -> void {
  const auto& history = editor.notification_system.notification_history;
  auto problems = std::vector<const Notification*>();
  for (auto it = history.rbegin(); it != history.rend() && problems.size() < STATE_PROBLEMS; ++it) {
    if (severity_of(it->type) != LogSeverity::Info) {
      problems.push_back(&*it);
    }
  }

  writer.key("problems");
  writer.begin_array();
  for (const auto* problem : std::views::reverse(problems)) {
    writer.begin_obj();
    writer["id"] = problem->id;
    writer["level"] = std::string(1, severity_letter(problem->type));
    writer["text"] = one_line(problem->title, STATE_TITLE_CHARS);
    writer.end_obj();
  }
  writer.end_array();
}

static auto editor_state(Editor& editor, const NoArgs&) -> ToolResult {
  ZoneScoped;

  editor.notification_system.drain_pending();

  auto writer = JsonWriter::compact();
  writer.begin_obj();
  write_project(writer, editor);
  write_scenes(writer, editor);
  write_selection(writer, editor);
  write_panels(writer, editor);
  write_activity(writer, editor);
  write_stack(writer, "undo", editor.undo_redo_system->get_undo_stack());
  write_stack(writer, "redo", editor.undo_redo_system->get_redo_stack());
  write_problems(writer, editor);
  writer.end_obj();

  return writer.stream.str();
}

struct LogReadArgs {
  u64 since_id = 0;
  LogSeverity min_severity = LogSeverity::Info;
  std::string filter = {};
  u32 limit = 100;

  auto declare(this auto& self, auto& args) -> void {
    args.optional("since_id", self.since_id, "only entries with an id greater than this");
    args.optional("min_severity", self.min_severity, "lowest severity to include");
    args.optional("filter", self.filter, "case-insensitive substring the text must contain");
    args.optional("limit", self.limit, "newest entries to return", {.min = 1, .max = 1000});
  }
};

static auto log_read(Editor& editor, const LogReadArgs& args) -> ToolResult {
  ZoneScoped;

  editor.notification_system.drain_pending();
  const auto& history = editor.notification_system.notification_history;

  auto matches = std::vector<const Notification*>();
  for (const auto& entry : history) {
    const auto is_shown = entry.id > args.since_id && severity_of(entry.type) >= args.min_severity &&
                          StringUtils::icontains(entry.title, args.filter);
    if (is_shown) {
      matches.push_back(&entry);
    }
  }

  const auto first = matches.size() > args.limit ? matches.size() - args.limit : 0_sz;
  auto out = std::string();
  for (const auto* entry : std::span(matches).subspan(first)) {
    out += fmt::format(
      "{} {} {} {}",
      entry->id,
      local_time_text(entry->wall_time),
      severity_letter(entry->type),
      one_line(entry->title, entry->title.size())
    );
    if (entry->repeat_count > 1) {
      out += fmt::format(" (x{})", entry->repeat_count);
    }

    out += '\n';
  }

  const auto last_id = history.empty() ? args.since_id : std::max(args.since_id, history.back().id);
  out += fmt::format("last_id {}", last_id);

  return out;
}

static auto guide_dir() -> std::filesystem::path {
  return App::get_vfs().resolve_physical_dir(VFS::APP_DIR, "Mcp/guide");
}

static auto guide_topics() -> std::vector<std::pair<std::string, std::string>> {
  auto topics = std::vector<std::pair<std::string, std::string>>();

  auto error = std::error_code();
  for (const auto& entry : std::filesystem::directory_iterator(guide_dir(), error)) {
    if (!entry.is_regular_file() || entry.path().extension() != ".md") {
      continue;
    }

    const auto content = File::to_string(entry.path());
    const auto heading = std::string_view(content).substr(0, content.find_first_of("\r\n"));
    topics.emplace_back(
      entry.path().stem().string(),
      heading.substr(std::min(heading.find_first_not_of("# "), heading.size()))
    );
  }

  std::ranges::sort(topics);

  return topics;
}

static auto topic_list(std::span<const std::pair<std::string, std::string>> topics) -> std::string {
  auto out = std::string();
  for (const auto& [name, heading] : topics) {
    out += fmt::format("{}: {}\n", name, heading);
  }

  return out;
}

struct EditorGuideArgs {
  std::string topic = {};

  auto declare(this auto& self, auto& args) -> void {
    args.optional("topic", self.topic, "guide topic, omit to list all");
  }
};

static auto editor_guide(Editor&, const EditorGuideArgs& args) -> ToolResult {
  ZoneScoped;

  const auto topics = guide_topics();
  if (args.topic.empty()) {
    return "guide topics:\n" + topic_list(topics);
  }

  const auto is_known = std::ranges::any_of(topics, [&args](const auto& item) { return item.first == args.topic; });
  if (!is_known) {
    return std::unexpected(fmt::format("unknown topic '{}', valid topics:\n{}", args.topic, topic_list(topics)));
  }

  const auto content = File::try_to_string(guide_dir() / fmt::format("{}.md", args.topic));
  if (!content) {
    return std::unexpected(fmt::format("could not read the guide '{}'", args.topic));
  }

  return *content;
}

struct EditorSelectArgs : SceneArgs {
  option<flecs::entity> entity = nullopt;
  option<UUID> asset = nullopt;
  option<ExistingPath> path = nullopt;

  auto declare(this auto& self, auto& args) -> void {
    self.SceneArgs::declare(args);
    args.optional("entity", self.entity, "entity path or #id, in the scene argument's scene");
    args.optional("asset", self.asset, "asset uuid or path, selects the file it was imported from");
    args.optional("path", self.path, "project file or folder");
  }

  auto aim(this const EditorSelectArgs& self, Editor&) -> AgentAim {
    if (self.entity.has_value()) {
      return aim_at(*self.scene.editor_scene, *self.entity);
    }

    if (self.asset.has_value()) {
      return aim_at(*self.asset);
    }

    return self.path.has_value() ? aim_at(self.path->path) : AgentAim{};
  }
};

static auto select_file(Editor& editor, const std::filesystem::path& path) -> std::string {
  editor.get_context().reset(EditorContext::Type::File, path.string());

  return fmt::format("selected file {}", project_relative_text(editor, path));
}

static auto select_asset(Editor& editor, const UUID& uuid) -> ToolResult {
  auto source = std::filesystem::path();
  if (const auto asset = App::mod<AssetManager>().get_asset(uuid)) {
    source = asset->source_path;
  }

  if (source.empty()) {
    return std::unexpected("the asset has no file of its own to select");
  }

  return select_file(editor, App::get_vfs().to_physical(source));
}

static auto editor_select(Editor& editor, const EditorSelectArgs& args) -> ToolResult {
  ZoneScoped;

  const auto given = args.entity.has_value() + args.asset.has_value() + args.path.has_value();
  if (given > 1) {
    return std::unexpected("give an entity, an asset or a path, not several");
  }

  if (args.path.has_value()) {
    return select_file(editor, args.path->path);
  }

  if (args.asset.has_value()) {
    return select_asset(editor, *args.asset);
  }

  if (args.entity.has_value()) {
    std::ignore = focus_scene(editor, *args.scene.editor_scene);
    editor.get_context().reset(EditorContext::Type::Entity, nullopt, *args.entity);

    return fmt::format("selected {}", entity_ref_text(*args.entity));
  }

  editor.get_context().reset();

  return std::string("selection cleared");
}

struct GizmoArgs {
  option<ViewGizmoMode> mode = nullopt;
  option<ViewGizmoSpace> space = nullopt;
  option<bool> snap = nullopt;
  option<f32> snap_amount = nullopt;
  option<f32> rotate_snap_amount = nullopt;

  auto declare(this auto& self, auto& args) -> void {
    args.optional("mode", self.mode, "gizmo mode");
    args.optional("space", self.space, "gizmo space");
    args.optional("snap", self.snap, "snap to the step sizes");
    args.optional("snap_amount", self.snap_amount, "translate and scale step", {.min = 0.0001});
    args.optional("rotate_snap_amount", self.rotate_snap_amount, "rotation step in degrees", {.min = 0.0001});
  }
};

static auto gizmo_text(const ViewGizmoState& state) -> std::string {
  auto mode_name = std::string_view("bounds");
  for (const auto& [name, candidate] : ArgEnum<ViewGizmoMode>::VALUES) {
    if (candidate == state.mode) {
      mode_name = name;
    }
  }

  return fmt::format(
    "gizmo mode {} space {} snap {} snap_amount {} rotate_snap_amount {}",
    mode_name,
    state.space == ViewGizmoSpace::World ? "world" : "local",
    state.use_snap ? "on" : "off",
    state.snap_amount,
    state.rotate_snap_amount
  );
}

struct EditorUiArgs {
  NamedArgs<bool> panels = {};
  option<Editor::EditorLayout> layout = nullopt;
  option<bool> fullscreen = nullopt;
  option<GizmoArgs> gizmo = nullopt;

  auto declare(this auto& self, auto& args) -> void {
    args.optional("panels", self.panels, "panel name to true or false, names match case-insensitively");
    args.optional("layout", self.layout, "dock layout, applies on the next frame");
    args.optional("fullscreen", self.fullscreen, "make the viewport fill the window");
    args.optional("gizmo", self.gizmo, "transform gizmo of the focused viewport");
  }
};

static auto find_panel(Editor& editor, std::string_view name) -> PanelMetadata* {
  for (auto& panel : editor.editor_panel_registry.panel_metadata) {
    if (StringUtils::iequals(panel.name, name)) {
      return &panel;
    }
  }

  return nullptr;
}

static auto panel_names(Editor& editor) -> std::string {
  auto names = std::string();
  for (const auto& panel : editor.editor_panel_registry.panel_metadata) {
    names += fmt::format("{}{}", names.empty() ? "" : ", ", panel.name);
  }

  return names;
}

static auto visible_panels(Editor& editor) -> std::string {
  auto panels = std::string();
  for (const auto& panel : editor.editor_panel_registry.panel_metadata) {
    if (*panel.visible) {
      panels += fmt::format("{}{}", panels.empty() ? "" : ", ", panel.name);
    }
  }

  return panels.empty() ? "none" : panels;
}

static auto editor_ui(Editor& editor, const EditorUiArgs& args) -> ToolResult {
  ZoneScoped;

  for (const auto& item : args.panels.items) {
    if (find_panel(editor, item.first) == nullptr) {
      return std::unexpected(fmt::format("no panel '{}', valid panels: {}", item.first, panel_names(editor)));
    }
  }

  auto* viewport = editor.main_viewport_panel.preferred_viewport();
  if (args.gizmo.has_value() && viewport == nullptr) {
    return std::unexpected("no viewport shows a scene, open one with scene_open or scene_focus");
  }

  for (const auto& [name, is_visible] : args.panels.items) {
    *find_panel(editor, name)->visible = is_visible;
  }

  if (args.fullscreen.has_value() && *args.fullscreen != editor.main_viewport_panel.is_fullscreen()) {
    editor.main_viewport_panel.toggle_fullscreen();
  }

  if (args.layout.has_value()) {
    editor.pending_layout = *args.layout;
  }

  auto out = fmt::format(
    "visible panels: {}\nfullscreen viewport: {}",
    visible_panels(editor),
    editor.main_viewport_panel.is_fullscreen() ? "on" : "off"
  );
  if (args.gizmo.has_value()) {
    const auto& gizmo = *args.gizmo;
    out += "\n" +
           gizmo_text(
             viewport->set_gizmo(gizmo.mode, gizmo.space, gizmo.snap, gizmo.snap_amount, gizmo.rotate_snap_amount)
           );
  }

  return out;
}

enum class HistoryAction : u8 { Undo, Redo };

template <>
struct ArgEnum<HistoryAction> {
  constexpr static std::pair<std::string_view, HistoryAction> VALUES[] = {
    {"undo", HistoryAction::Undo},
    {"redo", HistoryAction::Redo},
  };
};

struct EditorHistoryArgs {
  HistoryAction action = HistoryAction::Undo;
  u32 count = 1;

  auto declare(this auto& self, auto& args) -> void {
    args.required("action", self.action, "step back or forward through the edit history");
    args.optional("count", self.count, "how many edits to step", {.min = 1, .max = 100});
  }
};

static auto editor_history(Editor& editor, const EditorHistoryArgs& args) -> ToolResult {
  ZoneScoped;

  const auto is_undo = args.action == HistoryAction::Undo;
  const auto& history = *editor.undo_redo_system;
  auto out = std::string();
  auto steps = 0_u32;
  while (steps < args.count) {
    const auto& stack = is_undo ? history.get_undo_stack() : history.get_redo_stack();
    if (stack.empty()) {
      break;
    }

    const auto label = std::string(stack.back()->get_id());
    if (!(is_undo ? editor.undo() : editor.redo())) {
      break;
    }

    out += fmt::format("{} {}\n", is_undo ? "undid" : "redid", label);
    steps += 1;
  }

  if (steps < args.count) {
    out += fmt::format("nothing more to {}\n", is_undo ? "undo" : "redo");
  }

  return out;
}

enum class WaitTarget : u8 { Jobs, Assets, Scripts };

template <>
struct ArgEnum<WaitTarget> {
  constexpr static std::pair<std::string_view, WaitTarget> VALUES[] = {
    {"jobs", WaitTarget::Jobs},
    {"assets", WaitTarget::Assets},
    {"scripts", WaitTarget::Scripts},
  };
};

struct EditorWaitArgs {
  std::vector<WaitTarget> targets = {};
  u32 timeout_ms = 30000;

  auto declare(this auto& self, auto& args) -> void {
    args.optional("for", self.targets, "what to wait for, default all of them");
    args.optional("timeout_ms", self.timeout_ms, "give up after this long", {.min = 1, .max = 600000});
  }
};

static auto is_jobs_idle() -> bool {
  auto names = std::vector<std::string>();
  App::get_job_manager().get_tracker().active_names(names);

  return std::ranges::all_of(names, [](const std::string& name) { return name == "Completion callback"; });
}

static auto is_assets_idle(Editor& editor) -> bool {
  return !asset_scan_active() && !editor.pending_start_scene.has_value() &&
         !editor.editor_panel_registry.get<LoadingPanel>().is_loading();
}

static auto is_scripts_idle(Editor& editor) -> bool {
#ifdef OX_DOTNET
  return !editor.csharp_scripts.is_building() && !editor.csharp_scripts.is_loading();
#else
  std::ignore = editor;

  return true;
#endif
}

// names the targets that are still busy
static auto busy_targets(Editor& editor, const EditorWaitArgs& args) -> std::string {
  const auto is_waited_for = [&args](const WaitTarget target) {
    return args.targets.empty() || std::ranges::contains(args.targets, target);
  };

  auto names = std::string();
  if (is_waited_for(WaitTarget::Jobs) && !is_jobs_idle()) {
    names += " jobs";
  }

  if (is_waited_for(WaitTarget::Assets) && !is_assets_idle(editor)) {
    names += " assets";
  }

  if (is_waited_for(WaitTarget::Scripts) && !is_scripts_idle(editor)) {
    names += " scripts";
  }

  return names;
}

static auto editor_wait(Editor& editor, const EditorWaitArgs& args) -> ToolResult {
  ZoneScoped;

  const auto started = std::chrono::steady_clock::now();

  return McpResult::pending([&editor, args, started]() -> option<ToolAnswer> {
    editor.notification_system.drain_pending();

    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - started
    );
    const auto busy = busy_targets(editor, args);
    if (busy.empty()) {
      return ToolAnswer(McpContent(fmt::format("idle after {} ms", elapsed.count())));
    }

    if (elapsed.count() >= args.timeout_ms) {
      return std::unexpected(fmt::format("still busy after {} ms:{}", elapsed.count(), busy));
    }

    return nullopt;
  });
}

struct ConsoleExecArgs {
  std::string command = {};

  auto declare(this auto& self, auto& args) -> void { args.required("command", self.command, "console command line"); }

  auto aim(this const ConsoleExecArgs& self, Editor&) -> AgentAim { return {.subject = self.command}; }
};

static auto console_exec(Editor& editor, const ConsoleExecArgs& args) -> ToolResult {
  ZoneScoped;

  if (args.command.empty()) {
    return std::unexpected("the command is empty");
  }

  auto* console = App::mod<ImGuiRenderer>().get_console();
  if (console == nullptr) {
    return std::unexpected("the console is not available");
  }

  const auto* scene = active_scene(editor);
  auto* scene_cvars = scene != nullptr && scene->is_valid() ? &scene->get_scene()->renderer_cvar.system : nullptr;

  auto out = std::string();
  for (const auto& line : console->execute(args.command, scene_cvars)) {
    out += line;
    out += '\n';
  }

  return out.empty() ? "ok, the command logged nothing" : out;
}

auto register_editor_tools(McpServer& server) -> void {
  ZoneScoped;

  add_tool(
    server,
    {
      .name = "editor_state",
      .title = "Editor state",
      .description = "Summary of the live editor as JSON: the project, open scenes, selection, visible panels, running "
                     "jobs, asset scan, script state, undo and redo depth and the latest warnings. Call this first to "
                     "orient.",
      .is_read_only = true,
      .is_idempotent = true,
    },
    editor_state
  );

  add_tool(
    server,
    {
      .name = "editor_guide",
      .title = "Editor guide",
      .description = "Workflow guides for driving the editor. Without a topic it lists the topics, with one it "
                     "returns that guide. Read the relevant guide before a multi-step job.",
      .is_read_only = true,
      .is_idempotent = true,
    },
    editor_guide
  );

  add_tool(
    server,
    {
      .name = "editor_select",
      .title = "Select",
      .description = "Sets the editor selection the inspector shows to an entity, an asset's file or a project path. "
                     "With none of them the selection is cleared.",
      .is_idempotent = true,
    },
    editor_select
  );

  add_tool(
    server,
    {
      .name = "editor_ui",
      .title = "Editor UI",
      .description = "Shows or hides editor panels, switches the dock layout, toggles the fullscreen viewport and sets "
                     "the transform gizmo. Returns the visible panels and the gizmo state when it was given.",
      .is_idempotent = true,
    },
    editor_ui
  );

  add_tool(
    server,
    {
      .name = "editor_history",
      .title = "Undo or redo",
      .description = "Steps back or forward through the edit history and returns the label of each edit. Play scene "
                     "edits are never in the history.",
    },
    editor_history
  );

  add_tool(
    server,
    {
      .name = "editor_wait",
      .title = "Wait for idle",
      .description = "Waits until background work is done: jobs (imports, saves, cooks), assets (asset scan and "
                     "project open) or scripts (C# build and load).",
      .is_read_only = true,
      .is_idempotent = true,
      .timeout_ms = 600000,
    },
    editor_wait
  );

  add_tool(
    server,
    {
      .name = "log_read",
      .title = "Read editor log",
      .description = "Reads the editor log, one line per entry: id, time, severity (I, W or E) and text. Ends with "
                     "'last_id N', pass it as since_id to read only newer entries.",
      .is_read_only = true,
      .is_idempotent = true,
    },
    log_read
  );

  add_tool(
    server,
    {
      .name = "console_exec",
      .title = "Run console command",
      .description = "Runs a runtime console command (a cvar name with an optional value, help, clear) against the "
                     "active scene's settings and returns the lines it logged.",
    },
    console_exec
  );
}
} // namespace ox
