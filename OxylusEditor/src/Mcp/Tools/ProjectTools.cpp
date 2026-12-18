#include <filesystem>
#include <fmt/format.h>
#include <memory>
#include <string>
#include <system_error>
#include <tracy/Tracy.hpp>

#include "Actions/ProjectActions.hpp"
#include "Asset/AssetManager.hpp"
#include "Core/App.hpp"
#include "Core/VFS.hpp"
#include "Editor.hpp"
#include "Mcp/McpArgs.hpp"
#include "Mcp/McpRefs.hpp"
#include "Mcp/McpTools.hpp"
#include "Panels/LoadingPanel.hpp"
#include "Utils/AsyncResult.hpp"

namespace ox {
constexpr static usize OPEN_REPORTED_ERRORS = 5;

static auto last_log_id(Editor& editor) -> u64 {
  editor.notification_system.drain_pending();
  const auto& history = editor.notification_system.notification_history;

  return history.empty() ? 0 : history.back().id;
}

// the errors logged since `first_log_id`, the first few of them as lines
static auto logged_errors_text(Editor& editor, const u64 first_log_id) -> std::string {
  editor.notification_system.drain_pending();

  usize error_count = 0;
  auto lines = std::string();
  for (const auto& entry : editor.notification_system.notification_history) {
    if (entry.id <= first_log_id || entry.type != Notification::Error) {
      continue;
    }

    error_count += 1;
    if (error_count <= OPEN_REPORTED_ERRORS) {
      lines += fmt::format("\n  {} {}", entry.id, entry.title.substr(0, entry.title.find('\n')));
    }
  }

  return fmt::format("{} errors in the log{}", error_count, lines);
}

struct ProjectOpenArgs {
  std::string path = {};

  auto declare(this auto& self, auto& args) -> void {
    args.required("path", self.path, "absolute path of the .oxproj file");
  }
};

static auto project_open(Editor& editor, const ProjectOpenArgs& args) -> ToolResult {
  ZoneScoped;

  if (const auto opened = open_project(editor, std::filesystem::path(args.path)); !opened) {
    return std::unexpected(opened.error());
  }

  const auto first_log_id = last_log_id(editor);

  return McpResult::pending([&editor, first_log_id]() -> option<ToolAnswer> {
    auto& loading = editor.editor_panel_registry.get<LoadingPanel>();
    if (loading.is_failed()) {
      auto message = fmt::format("could not open the project: {}", loading.failure_text());
      loading.dismiss_failure();

      return std::unexpected(std::move(message));
    }

    const auto is_opened = loading.is_past_scan() && !editor.pending_start_scene.has_value() && !asset_scan_active();
    if (!is_opened) {
      return nullopt;
    }

    return McpContent(
      fmt::format(
        "opened '{}', {} assets registered, {}",
        editor.active_project->get_config().name,
        App::mod<AssetManager>().get_registry_snapshot().size(),
        logged_errors_text(editor, first_log_id)
      )
    );
  });
}

struct ProjectNewArgs {
  std::string directory = {};
  std::string name = {};
  std::string asset_directory = "Assets";

  auto declare(this auto& self, auto& args) -> void {
    args.required("directory", self.directory, "existing parent folder, absolute");
    args.required("name", self.name, "project name, also the folder and file name");
    args.optional("asset_directory", self.asset_directory, "asset folder inside the project, default Assets");
  }
};

static auto project_new(Editor& editor, const ProjectNewArgs& args) -> ToolResult {
  ZoneScoped;

  const auto asset_path = std::filesystem::path(args.asset_directory).lexically_normal();
  if (
    const auto created = new_project(editor, std::filesystem::path(args.directory), args.name, asset_path); !created
  ) {
    return std::unexpected(created.error());
  }

  return fmt::format(
    "created project '{}' in {}, the asset scan runs in the background, editor_wait assets waits for it",
    args.name,
    editor.active_project->get_project_directory().string()
  );
}

struct ProjectSetArgs {
  option<std::string> name = nullopt;
  option<ExistingPath> start_scene = nullopt;

  auto declare(this auto& self, auto& args) -> void {
    args.optional("name", self.name, "new project name");
    args.optional("start_scene", self.start_scene, "project-relative .oxscene path inside the asset directory");
  }
};

// the path relative to the asset directory, as the project file keeps it
static auto start_scene_text(const std::filesystem::path& scene) -> std::expected<std::string, std::string> {
  if (scene.extension() != ".oxscene") {
    return std::unexpected("argument 'start_scene' must be an .oxscene file");
  }

  auto error = std::error_code();
  const auto asset_root = std::filesystem::weakly_canonical(
    App::get_vfs().resolve_physical_dir(VFS::ASSETS_DIR, ""),
    error
  );
  const auto relative = scene.lexically_relative(asset_root);
  if (relative.empty() || *relative.begin() == "..") {
    return std::unexpected("argument 'start_scene' must be inside the project's asset directory");
  }

  return relative.generic_string();
}

static auto project_set(Editor& editor, const ProjectSetArgs& args) -> ToolResult {
  ZoneScoped;

  if (!args.name.has_value() && !args.start_scene.has_value()) {
    return std::unexpected("give a name or a start_scene");
  }

  auto start = option<std::string>(nullopt);
  if (args.start_scene.has_value()) {
    const auto text = start_scene_text(args.start_scene->path);
    if (!text) {
      return std::unexpected(text.error());
    }

    start = *text;
  }

  const auto name_view = args.name.has_value() ? option<std::string_view>(*args.name) : nullopt;
  const auto start_view = start.has_value() ? option<std::string_view>(*start) : nullopt;
  if (const auto saved = set_project(editor, name_view, start_view); !saved) {
    return std::unexpected(saved.error());
  }

  const auto& config = editor.active_project->get_config();

  return fmt::format(
    "project saved: name '{}', start scene {}",
    config.name,
    config.start_scene.empty() ? "none" : config.start_scene
  );
}

struct ProjectCookArgs {
  std::string folder = {};

  auto declare(this auto& self, auto& args) -> void {
    args.required("folder", self.folder, "output folder, absolute or project-relative");
  }
};

static auto project_cook(Editor& editor, const ProjectCookArgs& args) -> ToolResult {
  ZoneScoped;

  auto folder = std::filesystem::path(args.folder);
  if (!folder.is_absolute()) {
    const auto resolved = resolve_path(editor, args.folder, false);
    if (!resolved) {
      return std::unexpected(fmt::format("argument 'folder': {}", resolved.error()));
    }

    folder = *resolved;
  }

  const auto status = editor.cook_assets_into(folder);
  if (!status) {
    return std::unexpected(status.error());
  }

  return McpResult::pending([cook_status = *status]() -> option<ToolAnswer> {
    if (!cook_status->is_ready()) {
      return nullopt;
    }

    if (!cook_status->result) {
      return std::unexpected(cook_status->result.error());
    }

    return McpContent(fmt::format("cooked the project assets into {}", cook_status->result->string()));
  });
}

auto register_project_tools(McpServer& server) -> void {
  ZoneScoped;

  add_tool(
    server,
    {
      .name = "project_open",
      .title = "Open project",
      .description = "Opens an .oxproj project, replacing the current one and closing its scenes. Waits for the "
                     "asset scan and the start scene, a cold project can take minutes. Returns the registered asset "
                     "count and the errors logged during the open. Unsaved scenes are lost.",
      .is_destructive = true,
      .timeout_ms = 600000,
    },
    project_open
  );

  add_tool(
    server,
    {
      .name = "project_new",
      .title = "New project",
      .description = "Creates a project in <directory>/<name> with its asset folder and an empty scene, and opens "
                     "it. The directory must exist and the project folder must not. Replaces the current project, "
                     "unsaved scenes are lost.",
      .is_destructive = true,
    },
    project_new
  );

  add_tool(
    server,
    {
      .name = "project_set",
      .title = "Set project settings",
      .description = "Changes the project name and start scene and saves the project file.",
      .is_idempotent = true,
    },
    project_set
  );

  add_tool(
    server,
    {
      .name = "project_cook",
      .title = "Cook project",
      .description = "Cooks the project's assets the way a game build does, into <folder>/.cooked. Waits until the "
                     "cook is done.",
      .timeout_ms = 600000,
    },
    project_cook
  );
}
} // namespace ox
