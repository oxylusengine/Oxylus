#include <algorithm>
#include <cmath>
#include <fmt/format.h>
#include <string>
#include <tracy/Tracy.hpp>
#include <utility>
#include <vector>

#include "Core/App.hpp"
#include "Editor.hpp"
#include "Mcp/McpArgs.hpp"
#include "Mcp/McpRefs.hpp"
#include "Mcp/McpTools.hpp"
#include "Render/RenderContext.hpp"
#include "Utils/CVars.hpp"
#include "Utils/StringUtils.hpp"

namespace ox {
constexpr static std::string_view HIDDEN_VALUE = "<hidden>";
constexpr static usize SUGGESTION_COUNT = 5;

enum class CVarScopeFilter : u8 { All, Scene, Context, Editor };

template <>
struct ArgEnum<CVarScopeFilter> {
  constexpr static std::pair<std::string_view, CVarScopeFilter> VALUES[] = {
    {"all", CVarScopeFilter::All},
    {"scene", CVarScopeFilter::Scene},
    {"context", CVarScopeFilter::Context},
    {"editor", CVarScopeFilter::Editor},
  };
};

struct CVarScope {
  std::string_view name = {};
  CVarSystem* system = nullptr;
};

struct CVarEntry {
  std::string_view scope = {};
  CVarSystem* system = nullptr;
  CVarParameter* parameter = nullptr;
};

static auto has_flag(const CVarParameter& parameter, CVarFlags flag) -> bool {
  return (std::to_underlying(parameter.flags) & std::to_underlying(flag)) != 0;
}

static auto is_protected(const CVarParameter& parameter) -> bool {
  return parameter.name == "editor.mcp_token" || parameter.name == "editor.mcp_enabled" ||
         parameter.name == "editor.mcp_port";
}

static auto scope_name(CVarScopeFilter scope) -> std::string_view {
  for (const auto& [name, candidate] : ArgEnum<CVarScopeFilter>::VALUES) {
    if (candidate == scope) {
      return name;
    }
  }

  return {};
}

static auto scope_filter(Editor& editor, CVarScopeFilter scope) -> std::expected<std::vector<CVarScope>, std::string> {
  auto scopes = std::vector<CVarScope>();

  const auto* active = active_scene(editor);
  if (active != nullptr && active->is_valid()) {
    scopes.push_back({"scene", &active->get_scene()->renderer_cvar.system});
  }

  scopes.push_back({"context", &App::get_rendercontext().context_cvar.system});
  scopes.push_back({"editor", &editor.editor_cvar.system});
  if (scope == CVarScopeFilter::All) {
    return scopes;
  }

  std::erase_if(scopes, [scope](const CVarScope& item) { return item.name != scope_name(scope); });
  if (scopes.empty()) {
    return std::unexpected("the scene scope needs an open scene");
  }

  return scopes;
}

static auto all_entries(std::span<const CVarScope> scopes) -> std::vector<CVarEntry> {
  auto entries = std::vector<CVarEntry>();
  for (const auto& scope : scopes) {
    for (auto& item : scope.system->int_cvars) {
      entries.push_back({scope.name, scope.system, item.parameter});
    }

    for (auto& item : scope.system->float_cvars) {
      entries.push_back({scope.name, scope.system, item.parameter});
    }

    for (auto& item : scope.system->string_cvars) {
      entries.push_back({scope.name, scope.system, item.parameter});
    }
  }

  std::ranges::sort(entries, [](const CVarEntry& a, const CVarEntry& b) {
    return a.scope != b.scope ? a.scope < b.scope : a.parameter->name < b.parameter->name;
  });

  return entries;
}

static auto type_name(const CVarParameter& parameter) -> std::string_view {
  switch (parameter.type) {
    case CVarType::INT   : return has_flag(parameter, CVarFlags::EditCheckbox) ? "bool" : "int";
    case CVarType::FLOAT : return "float";
    case CVarType::STRING: return "string";
  }

  return "int";
}

static auto format_int(const CVarParameter& parameter, i32 value) -> std::string {
  return has_flag(parameter, CVarFlags::EditCheckbox) ? std::string(value != 0 ? "true" : "false")
                                                      : std::to_string(value);
}

static auto value_text(const CVarEntry& entry, bool is_default) -> std::string {
  const auto& parameter = *entry.parameter;
  if (parameter.name == "editor.mcp_token") {
    return std::string(HIDDEN_VALUE);
  }

  switch (parameter.type) {
    case CVarType::INT: {
      const auto& item = entry.system->int_cvars[parameter.array_index];

      return format_int(parameter, is_default ? item.initial : item.current);
    }
    case CVarType::FLOAT: {
      const auto& item = entry.system->float_cvars[parameter.array_index];

      return fmt::format("{}", is_default ? item.initial : item.current);
    }
    case CVarType::STRING: {
      const auto& item = entry.system->string_cvars[parameter.array_index];

      return fmt::format("\"{}\"", is_default ? item.initial : item.current);
    }
  }

  return {};
}

// the default is only worth its tokens when the value moved away from it
static auto entry_line(const CVarEntry& entry) -> std::string {
  const auto value = value_text(entry, false);
  const auto initial = value_text(entry, true);

  return fmt::format(
    "{} {} = {}{}: {}",
    entry.scope,
    entry.parameter->name,
    value,
    value == initial ? std::string() : fmt::format(" (default {})", initial),
    entry.parameter->description
  );
}

static auto find_entry(Editor& editor, std::string_view name, CVarScopeFilter scope)
  -> std::expected<CVarEntry, std::string> {
  const auto scopes = scope_filter(editor, scope);
  if (!scopes) {
    return std::unexpected(scopes.error());
  }

  const auto hash = std::hash<std::string>{}(std::string(name));
  auto found = std::vector<CVarEntry>();
  for (const auto& item : *scopes) {
    if (auto* parameter = item.system->get_cvar(hash)) {
      found.push_back({item.name, item.system, parameter});
    }
  }

  if (found.size() == 1) {
    return found.front();
  }

  if (found.size() > 1) {
    auto names = std::string();
    for (const auto& entry : found) {
      names += fmt::format("{}{}", names.empty() ? "" : ", ", entry.scope);
    }

    return std::unexpected(fmt::format("'{}' exists in several scopes ({}), pass scope", name, names));
  }

  auto suggestions = std::string();
  auto suggested = 0_sz;
  for (const auto& entry : all_entries(*scopes)) {
    if (suggested < SUGGESTION_COUNT && StringUtils::icontains(entry.parameter->name, name)) {
      suggestions += fmt::format("{}{}", suggestions.empty() ? "" : ", ", entry.parameter->name);
      suggested += 1;
    }
  }

  return std::unexpected(
    fmt::format(
      "no cvar '{}'{}",
      name,
      suggestions.empty() ? ", cvar_list shows the names" : fmt::format(", similar: {}", suggestions)
    )
  );
}

struct CVarListArgs {
  std::string filter = {};
  CVarScopeFilter scope = CVarScopeFilter::All;
  PageArgs page = {};

  auto declare(this auto& self, auto& args) -> void {
    args.optional("filter", self.filter, "case-insensitive substring of the name");
    args.optional("scope", self.scope, "scene is the active scene's renderer settings, context the global ones");
    self.page.declare(args);
  }
};

static auto cvar_list(Editor& editor, const CVarListArgs& args) -> ToolResult {
  ZoneScoped;

  const auto scopes = scope_filter(editor, args.scope);
  if (!scopes) {
    return std::unexpected(scopes.error());
  }

  auto lines = std::vector<std::string>();
  for (const auto& entry : all_entries(*scopes)) {
    if (StringUtils::icontains(entry.parameter->name, args.filter)) {
      lines.push_back(entry_line(entry));
    }
  }

  return page_text(lines, args.page);
}

static auto is_number(simdjson::dom::element_type type) -> bool {
  return type == simdjson::dom::element_type::INT64 || type == simdjson::dom::element_type::UINT64 ||
         type == simdjson::dom::element_type::DOUBLE;
}

static auto apply_value(CVarEntry& entry, const simdjson::dom::element value) -> ArgStatus {
  const auto& parameter = *entry.parameter;
  const auto hash = std::hash<std::string>{}(parameter.name);
  const auto type = value.type();

  switch (parameter.type) {
    case CVarType::INT: {
      if (type != simdjson::dom::element_type::BOOL && !is_number(type)) {
        return std::unexpected("value: expected a number or a boolean");
      }

      const auto number = type == simdjson::dom::element_type::BOOL ? (bool(value) ? 1.0 : 0.0) : double(value);
      if (std::floor(number) != number || number < -2147483648.0 || number > 2147483647.0) {
        return std::unexpected("value: expected an integer");
      }

      entry.system->set_int_cvar(hash, static_cast<i32>(number));

      return {};
    }
    case CVarType::FLOAT: {
      if (!is_number(type)) {
        return std::unexpected("value: expected a number");
      }

      entry.system->set_float_cvar(hash, static_cast<f32>(double(value)));

      return {};
    }
    case CVarType::STRING: {
      if (type != simdjson::dom::element_type::STRING) {
        return std::unexpected("value: expected a string");
      }

      entry.system->set_string_cvar(hash, std::string_view(value));

      return {};
    }
  }

  return {};
}

struct CVarSetArgs {
  std::string name = {};
  simdjson::dom::element value = {};
  CVarScopeFilter scope = CVarScopeFilter::All;

  auto declare(this auto& self, auto& args) -> void {
    args.required("name", self.name, "full cvar name from cvar_list");
    args.required("value", self.value, "new value: number, boolean or string");
    args.optional("scope", self.scope, "needed when the name exists in several scopes");
  }

  auto aim(this const CVarSetArgs& self, Editor&) -> AgentAim { return {.subject = self.name}; }
};

static auto cvar_set(Editor& editor, const CVarSetArgs& args) -> ToolResult {
  ZoneScoped;

  auto entry = find_entry(editor, args.name, args.scope);
  if (!entry) {
    return std::unexpected(entry.error());
  }

  if (is_protected(*entry->parameter)) {
    return std::unexpected(fmt::format("'{}' can only be changed in the editor settings", args.name));
  }

  if (has_flag(*entry->parameter, CVarFlags::EditReadOnly)) {
    return std::unexpected(fmt::format("'{}' is read only", args.name));
  }

  if (const auto applied = apply_value(*entry, args.value); !applied) {
    return std::unexpected(fmt::format("'{}' is {}, {}", args.name, type_name(*entry->parameter), applied.error()));
  }

  if (entry->scope == "context") {
    App::get_rendercontext().context_cvar.save();
  } else if (entry->scope == "editor") {
    editor.editor_cvar.save();
  }

  return entry_line(*entry);
}

auto register_settings_tools(McpServer& server) -> void {
  ZoneScoped;

  add_tool(
    server,
    {
      .name = "cvar_list",
      .title = "List cvars",
      .description = "Lists settings, one per line: scope name = value (default d, only when it differs): "
                     "description. Scene settings are saved with the scene, context ones are the global render and "
                     "window settings, editor ones the editor's own.",
      .is_read_only = true,
      .is_idempotent = true,
    },
    cvar_list
  );

  add_tool(
    server,
    {
      .name = "cvar_set",
      .title = "Set cvar",
      .description = "Changes one setting and returns its line. The value is a JSON number, boolean or string matching "
                     "the cvar type, integers reject fractions. Context and editor settings are saved to disk right "
                     "away. The MCP server's own settings cannot be changed here.",
      .is_idempotent = true,
    },
    cvar_set
  );
}
} // namespace ox
