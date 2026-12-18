#include <fmt/format.h>
#include <string>
#include <string_view>
#include <tracy/Tracy.hpp>
#include <utility>

#include "Editor.hpp"
#include "Mcp/McpArgs.hpp"
#include "Mcp/McpRefs.hpp"
#include "Mcp/McpTools.hpp"

#ifdef OX_DOTNET
  #include <algorithm>
  #include <chrono>
  #include <memory>
  #include <span>

  #include "Actions/FileActions.hpp"
  #include "Core/App.hpp"
  #include "Scripting/DotNetProject.hpp"
  #include "Scripting/DotNetScripting.hpp"
  #include "Utils/StringUtils.hpp"
#endif

namespace ox {
constexpr static u32 BUILD_TIMEOUT_MS = 300000;

enum class ScriptKindArg : u8 { EntityBehaviour, SceneBehaviour };

template <>
struct ArgEnum<ScriptKindArg> {
  constexpr static std::pair<std::string_view, ScriptKindArg> VALUES[] = {
    {"EntityBehaviour", ScriptKindArg::EntityBehaviour},
    {"SceneBehaviour", ScriptKindArg::SceneBehaviour},
  };
};

#ifdef OX_DOTNET
constexpr static usize STATUS_MAX_DIAGNOSTICS = 20;

static auto diagnostics_text(Editor& editor, const DotNetBuildResult& result) -> std::string {
  const auto is_error = [](const DotNetDiagnostic& diagnostic) {
    return diagnostic.severity == DotNetDiagnosticSeverity::Error;
  };
  const auto error_count = std::ranges::count_if(result.diagnostics, is_error);
  const auto warning_count = static_cast<i64>(result.diagnostics.size()) - error_count;

  auto out = fmt::format("errors {}, warnings {}", error_count, warning_count);
  const auto shown = std::min(result.diagnostics.size(), STATUS_MAX_DIAGNOSTICS);
  for (const auto& diagnostic : std::span(result.diagnostics).first(shown)) {
    const auto file = diagnostic.file.empty() ? std::string("-") : project_relative_text(editor, diagnostic.file);
    out += fmt::format(
      "\n{} {}:{}:{} {} {}",
      is_error(diagnostic) ? "error" : "warning",
      file,
      diagnostic.line,
      diagnostic.column,
      diagnostic.code,
      diagnostic.message
    );
  }

  if (result.diagnostics.size() > shown) {
    out += fmt::format("\n... {} more diagnostics, see log_read", result.diagnostics.size() - shown);
  }

  return out;
}

static auto build_state_text(const DotNetBuildResult& result) -> std::string_view {
  if (result.is_dotnet_missing) {
    return "dotnet missing";
  }

  return result.is_success ? "ok" : "failed";
}

static auto last_build_text(Editor& editor) -> std::string {
  const auto& scripts = editor.csharp_scripts;
  const auto& last = scripts.last_build_result();
  if (!last.has_value()) {
    return "last build: none yet";
  }

  const auto finished = scripts.last_build_finish_time();
  const auto age = finished.has_value()
                     ? std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - *finished)
                         .count()
                     : 0;

  return fmt::format(
    "last build: {}, finished {}s ago, {}",
    build_state_text(*last),
    age,
    diagnostics_text(editor, *last)
  );
}

static auto kind_text(const OxScriptKind kind) -> std::string_view {
  switch (kind) {
    case OxScriptKind::SceneBehaviour : return "SceneBehaviour";
    case OxScriptKind::EntityBehaviour: return "EntityBehaviour";
    case OxScriptKind::None           : break;
  }

  return "None";
}

// the loaded script types whose name has `filter` in it, one 'name kind' line each
static auto script_types_text(const std::string_view filter) -> std::string {
  if (!App::has_mod<DotNetScripting>() || !App::mod<DotNetScripting>().is_loaded()) {
    return "types: none, no C# build is loaded yet, see script_build";
  }

  auto out = std::string();
  for (const auto& type : App::mod<DotNetScripting>().script_types) {
    if (StringUtils::icontains(type.name, filter)) {
      out += fmt::format("\n{} {}", type.name, kind_text(type.kind));
    }
  }

  if (out.empty()) {
    return filter.empty() ? "types: none, create one with script_create" : "types: none match the filter";
  }

  return fmt::format(
    "types:{}\nEntityBehaviour types go into ScriptComponent.type_name through entity_update, SceneBehaviour types go "
    "through scene_scripts",
    out
  );
}
#endif

struct ScriptStatusArgs {
  bool types = true;
  std::string filter = {};

  auto declare(this auto& self, auto& args) -> void {
    args.optional("types", self.types, "list the C# behaviour and scene script types of the loaded build");
    args.optional("filter", self.filter, "case-insensitive substring of the type names to list");
  }
};

#ifdef OX_DOTNET
static auto script_status(Editor& editor, const ScriptStatusArgs& args) -> ToolResult {
  ZoneScoped;

  const auto& scripts = editor.csharp_scripts;
  if (!scripts.is_open()) {
    return std::string("scripts: closed, the project has no C# scripts project or no project is open");
  }

  auto out = fmt::format(
    "scripts: open\ncsproj: {}\nbuilding: {}\nloading: {}\nbuild generation: {}\nload generation: {}\n{}",
    editor.active_project->get_config().scripts_project.generic_string(),
    scripts.is_building() ? "yes" : "no",
    scripts.is_loading() ? "yes" : "no",
    scripts.build_generation(),
    scripts.load_generation(),
    last_build_text(editor)
  );

  if (args.types) {
    out += fmt::format("\n{}", script_types_text(args.filter));
  }

  return out;
}
#endif

struct ScriptBuildArgs {
  bool wait = true;

  auto declare(this auto& self, auto& args) -> void { args.optional("wait", self.wait, "wait for the build and load"); }
};

#ifdef OX_DOTNET
static auto script_build(Editor& editor, const ScriptBuildArgs& args) -> ToolResult {
  ZoneScoped;

  auto& scripts = editor.csharp_scripts;
  if (!scripts.is_open()) {
    return std::unexpected("the project has no open C# scripts project");
  }

  const auto is_already_building = scripts.is_building();
  const auto target_generation = scripts.build_generation() + (is_already_building ? 2 : 1);
  scripts.request_build();
  if (!args.wait) {
    return std::string("build requested, read the result with script_status or editor_wait with 'scripts'");
  }

  return McpResult::pending([&editor, target_generation, is_already_building]() -> option<ToolAnswer> {
    const auto& current = editor.csharp_scripts;
    if (!current.is_open()) {
      return std::unexpected(std::string("the project was closed during the build"));
    }

    if (current.build_generation() < target_generation) {
      return nullopt;
    }

    const auto is_deferred = current.is_loading() && !current.is_building() &&
                             editor.main_viewport_panel.is_any_scene_playing();
    if (current.is_loading() && !is_deferred) {
      return nullopt;
    }

    const auto& last = current.last_build_result();
    auto out = fmt::format("build {}\n", last.has_value() ? build_state_text(*last) : "unknown");
    if (is_already_building) {
      out += "note: a build was already running, this is the build that started after it\n";
    }

    if (is_deferred) {
      out += "note: a scene is playing, the new build loads after Stop\n";
    }

    out += last.has_value() ? diagnostics_text(editor, *last) : std::string("no result");
    if (last.has_value() && !last->is_success) {
      return std::unexpected(std::move(out));
    }

    return McpContent(std::move(out));
  });
}
#endif

struct ScriptCreateArgs {
  ExistingPath path = {};
  std::string name = {};
  ScriptKindArg kind = ScriptKindArg::EntityBehaviour;

  auto declare(this auto& self, auto& args) -> void {
    args.required("path", self.path, "project-relative directory inside the asset directory");
    args.required("name", self.name, "script name, becomes the class name");
    args.required("kind", self.kind, "what the script derives from");
  }

  auto aim(this const ScriptCreateArgs& self, Editor&) -> AgentAim { return aim_at(self.path.path / self.name); }
};

#ifdef OX_DOTNET
static auto script_create(Editor& editor, const ScriptCreateArgs& args) -> ToolResult {
  ZoneScoped;

  const auto kind = args.kind == ScriptKindArg::SceneBehaviour ? CSharpScriptKind::SceneBehaviour
                                                               : CSharpScriptKind::EntityBehaviour;
  const auto created = create_csharp_script(editor, args.path.path, kind, args.name);
  if (!created) {
    return std::unexpected(created.error());
  }

  return fmt::format(
    "created {}\nthe scripts rebuild automatically when the file changes, use script_build to wait for the result",
    project_relative_text(editor, *created)
  );
}
#else
template <typename Args>
static auto script_unavailable(Editor&, const Args&) -> ToolResult {
  return std::unexpected("C# scripting is not compiled into this editor");
}
#endif

auto register_script_tools(McpServer& server) -> void {
  ZoneScoped;

#ifdef OX_DOTNET
  constexpr auto status_handler = script_status;
  constexpr auto build_handler = script_build;
  constexpr auto create_handler = script_create;
#else
  constexpr auto status_handler = script_unavailable<ScriptStatusArgs>;
  constexpr auto build_handler = script_unavailable<ScriptBuildArgs>;
  constexpr auto create_handler = script_unavailable<ScriptCreateArgs>;
#endif

  add_tool(
    server,
    {
      .name = "script_status",
      .title = "C# script status",
      .description = "State of the project's C# scripts: whether the scripts project is open, building or loading, the "
                     "build and load generation counters, the last build with the time since it finished, error and "
                     "warning counts and its first 20 diagnostics as 'severity file:line:col code message', and the "
                     "loaded script types as 'name kind'.",
      .is_read_only = true,
      .is_idempotent = true,
    },
    status_handler
  );

  add_tool(
    server,
    {
      .name = "script_build",
      .title = "Build C# scripts",
      .description = "Builds the project's C# scripts now. With wait returns when the build is done and loaded, with "
                     "the diagnostics block of script_status, as an error when it failed. When a scene is playing the "
                     "new build loads after Stop and the call returns after the build with a note. When a build is "
                     "already running this waits for the build after it, so the result reflects the files as they "
                     "are now. Takes up to 300 s.",
      .is_idempotent = true,
      .timeout_ms = BUILD_TIMEOUT_MS,
    },
    build_handler
  );

  add_tool(
    server,
    {
      .name = "script_create",
      .title = "Create C# script",
      .description = "Creates a new C# script file from the editor template. Returns the file path. The scripts "
                     "rebuild automatically when the file changes, use script_build to wait for the result.",
    },
    create_handler
  );
}
} // namespace ox
