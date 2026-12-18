#include <algorithm>
#include <filesystem>
#include <fmt/format.h>
#include <string>
#include <tracy/Tracy.hpp>
#include <vector>

#include "Actions/FileActions.hpp"
#include "Asset/AssetImporter.hpp"
#include "Asset/AssetManager.hpp"
#include "Core/App.hpp"
#include "Core/VFS.hpp"
#include "Editor.hpp"
#include "Mcp/McpArgs.hpp"
#include "Mcp/McpRefs.hpp"
#include "Mcp/McpServer.hpp"
#include "Mcp/McpTools.hpp"
#include "Memory/Stack.hpp"
#include "Panels/ContentPanel.hpp"

namespace ox {
static auto is_hidden(const std::filesystem::path& path) -> bool { return path.filename().string().starts_with('.'); }

static auto sidecar_note(Editor& editor, const std::filesystem::path& path) -> std::string {
  std::error_code error;
  const auto meta = meta_file_path(path);
  if (meta.empty() || meta == path || !std::filesystem::exists(meta, error)) {
    return {};
  }

  return fmt::format("\nsidecar {}", project_relative_text(editor, meta));
}

struct FileListArgs {
  option<ExistingPath> path = nullopt;
  bool recursive = false;
  bool show_meta = false;
  PageArgs page = {};

  auto declare(this auto& self, auto& args) -> void {
    args.optional("path", self.path, "folder to list, default the asset directory");
    args.optional("recursive", self.recursive, "include everything below it");
    args.optional("show_meta", self.show_meta, "list .oxasset sidecars too");
    self.page.declare(args);
  }

  auto aim(this const FileListArgs&, Editor& editor) -> AgentAim {
    return {.spot = PanelSpot{.window_id = editor.editor_panel_registry.get<ContentPanel>().get_id()}};
  }
};

struct FileRow {
  std::string sort_key = {};
  std::string line = {};
};

static auto file_row(Editor& editor, const FileListArgs& args, const std::filesystem::directory_entry& entry)
  -> option<FileRow> {
  memory::ScopedStack stack;
  std::error_code error;
  const auto path_text = project_relative_text(editor, entry.path());
  if (entry.is_directory(error)) {
    return FileRow{.sort_key = "0" + std::string(stack.to_lower(path_text)), .line = path_text + "/"};
  }

  if (!args.show_meta && entry.path().extension() == ".oxasset") {
    return nullopt;
  }

  auto asset_path = entry.path();
  if (asset_path.extension() == ".oxasset") {
    asset_path.replace_extension();
  }

  const auto uuid = App::mod<AssetManager>().find_asset(asset_path);
  const auto size = entry.file_size(error);

  return FileRow{
    .sort_key = "1" + std::string(stack.to_lower(path_text)),
    .line = fmt::format(
      "{} {} {} {}",
      path_text,
      error ? 0 : size,
      uuid ? uuid.str() : std::string("-"),
      file_type_label(classify_file_type(entry.path()))
    ),
  };
}

static auto file_list(Editor& editor, const FileListArgs& args) -> ToolResult {
  ZoneScoped;

  const auto& vfs = App::get_vfs();
  if (!vfs.is_mounted_dir(VFS::ASSETS_DIR)) {
    return std::unexpected("no project is open");
  }

  const auto root = args.path.has_value() ? args.path->path : vfs.resolve_physical_dir(VFS::ASSETS_DIR, "");

  std::error_code error;
  if (!std::filesystem::is_directory(root, error)) {
    return std::unexpected(fmt::format("'{}' is not a folder", project_relative_text(editor, root)));
  }

  auto rows = std::vector<FileRow>();
  const auto options = std::filesystem::directory_options::skip_permission_denied;
  if (args.recursive) {
    auto it = std::filesystem::recursive_directory_iterator(root, options, error);
    for (; !error && it != std::filesystem::recursive_directory_iterator(); it.increment(error)) {
      if (is_hidden(it->path())) {
        it.disable_recursion_pending();
        continue;
      }

      if (auto row = file_row(editor, args, *it)) {
        rows.push_back(std::move(*row));
      }
    }
  } else {
    auto it = std::filesystem::directory_iterator(root, options, error);
    for (; !error && it != std::filesystem::directory_iterator(); it.increment(error)) {
      if (is_hidden(it->path())) {
        continue;
      }

      if (auto row = file_row(editor, args, *it)) {
        rows.push_back(std::move(*row));
      }
    }
  }

  std::ranges::sort(rows, [](const FileRow& lhs, const FileRow& rhs) { return lhs.sort_key < rhs.sort_key; });

  auto lines = std::vector<std::string>();
  lines.reserve(rows.size());
  for (auto& row : rows) {
    lines.push_back(std::move(row.line));
  }

  return page_text(lines, args.page);
}

struct FileMkdirArgs {
  ProjectPath path = {};

  auto declare(this auto& self, auto& args) -> void {
    args.required("path", self.path, "project-relative folder to create, its parent must exist");
  }

  auto aim(this const FileMkdirArgs& self, Editor&) -> AgentAim { return aim_at(self.path.path); }
};

static auto file_mkdir(Editor& editor, const FileMkdirArgs& args) -> ToolResult {
  ZoneScoped;

  const auto created = create_folder(editor, args.path.path.parent_path(), args.path.path.filename().string());
  if (!created) {
    return std::unexpected(created.error());
  }

  return fmt::format("created {}/", project_relative_text(editor, *created));
}

struct FileMoveArgs {
  ExistingPath from = {};
  ProjectPath to = {};

  auto declare(this auto& self, auto& args) -> void {
    args.required("from", self.from, "project-relative file or folder");
    args.required("to", self.to, "an existing folder to move into, or the new full path to rename or move to");
  }

  auto aim(this const FileMoveArgs& self, Editor&) -> AgentAim { return aim_at(self.from.path); }
};

static auto file_move(Editor& editor, const FileMoveArgs& args) -> ToolResult {
  ZoneScoped;

  std::error_code error;
  const auto is_folder = std::filesystem::is_directory(args.to.path, error);
  const auto destination = is_folder ? args.to.path / args.from.path.filename() : args.to.path;

  const auto moved = relocate_content_entry(editor, args.from.path, destination);
  if (!moved) {
    return std::unexpected(moved.error());
  }

  editor.agent_cursor.visit({aim_at(*moved)});

  return fmt::format("moved to {}{}", project_relative_text(editor, *moved), sidecar_note(editor, *moved));
}

struct FileDeleteArgs {
  ExistingPath path = {};
  bool force = false;

  auto declare(this auto& self, auto& args) -> void {
    args.required("path", self.path, "project-relative file or folder");
    args.optional(
      "force",
      self.force,
      "delete the files even when assets under them are in use, those assets stay registered until restart"
    );
  }

  auto aim(this const FileDeleteArgs& self, Editor&) -> AgentAim { return aim_at(self.path.path); }
};

static auto file_delete(Editor& editor, const FileDeleteArgs& args) -> ToolResult {
  ZoneScoped;

  const auto deleted = delete_content_entry(editor, args.path.path, args.force);
  if (!deleted) {
    return std::unexpected(deleted.error());
  }

  auto& asset_man = App::mod<AssetManager>();
  std::erase_if(editor.mcp_server.held_assets, [&asset_man](const AssetRef& held) {
    return !asset_man.get_asset(held.uuid());
  });

  auto out = fmt::format(
    "deleted {}, {} asset(s) unregistered",
    project_relative_text(editor, deleted->path),
    deleted->unregistered.size()
  );
  for (const auto& uuid : deleted->unregistered) {
    out += "\n" + uuid.str();
  }

  if (!deleted->kept.empty()) {
    out += fmt::format(
      "\n{} asset(s) are still in use and stay registered until the editor restarts:",
      deleted->kept.size()
    );
    for (const auto& uuid : deleted->kept) {
      out += "\n" + uuid.str();
    }
  }

  return out;
}

struct FileOpenArgs {
  ExistingPath path = {};

  auto declare(this auto& self, auto& args) -> void { args.required("path", self.path, "project-relative file"); }

  auto aim(this const FileOpenArgs& self, Editor&) -> AgentAim { return aim_at(self.path.path); }
};

static auto file_open(Editor& editor, const FileOpenArgs& args) -> ToolResult {
  ZoneScoped;

  const auto opened = open_file(editor, args.path.path);
  if (!opened) {
    return std::unexpected(opened.error());
  }

  return fmt::format("{}: {}", project_relative_text(editor, args.path.path), *opened);
}

auto register_file_tools(McpServer& server) -> void {
  ZoneScoped;

  add_tool(
    server,
    {
      .name = "file_list",
      .title = "List files",
      .description = "Lists the asset directory or a folder in it, folders first. One line per entry: 'dir/' for "
                     "folders, 'path size uuid type' for files, with the uuid of the asset registered for the file or "
                     "'-'. .oxasset sidecars are hidden unless show_meta.",
      .is_read_only = true,
      .is_idempotent = true,
    },
    file_list
  );

  add_tool(
    server,
    {
      .name = "file_mkdir",
      .title = "Create folder",
      .description = "Creates a folder inside the asset directory. Returns its path.",
    },
    file_mkdir
  );

  add_tool(
    server,
    {
      .name = "file_move",
      .title = "Move or rename file or folder",
      .description = "Moves and renames a file or folder of the asset directory. Use this instead of a shell mv: the "
                     ".oxasset sidecar moves along and the asset registry follows, so uuids and every reference to "
                     "them survive. Returns the new path.",
    },
    file_move
  );

  add_tool(
    server,
    {
      .name = "file_delete",
      .title = "Delete file or folder",
      .description =
        "Deletes a file or folder of the asset directory for good, with its sidecar, and unregisters every "
        "asset that came from it. Refuses while any of those assets is still loaded, the error lists "
        "them. With force it deletes anyway, and whatever still points at them ends up with a missing "
        "asset.",
      .is_destructive = true,
    },
    file_delete
  );

  add_tool(
    server,
    {
      .name = "file_open",
      .title = "Open file",
      .description = "Does what double-clicking the file in the content panel does: scenes open as a new scene, "
                     "particle systems and cinematics open in their editors, scripts and shaders in the external "
                     "editor, other known files in the system's default application. Textures, models and materials "
                     "do nothing.",
    },
    file_open
  );
}
} // namespace ox
