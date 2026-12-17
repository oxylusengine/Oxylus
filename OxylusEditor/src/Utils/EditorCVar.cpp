#include "EditorCVar.hpp"

#include <toml++/toml.hpp>
#include <tracy/Tracy.hpp>

#include "OS/File.hpp"
#include "Project/Project.hpp"

namespace ox {
EditorCVar::EditorCVar() {
  ZoneScoped;

  init();
  load();
}

EditorCVar::~EditorCVar() {
  ZoneScoped;

  save();
}

auto EditorCVar::init(this EditorCVar& self) -> void {
  ZoneScoped;

  self.cvar_draw_grid.init(self.system, "rr.draw_grid", "draw editor scene grid", 1);
  self.cvar_draw_grid_distance.init(self.system, "rr.grid_distance", "max grid distance", 1000.f);

  self.cvar_camera_speed.init(self.system, "editor.camera_speed", "editor camera speed", 5.0f);
  self.cvar_camera_sens.init(self.system, "editor.camera_sens", "editor camera sens", 0.1f);
  self.cvar_camera_smooth.init(self.system, "editor.camera_smooth", "editor camera smoothing", 1);
  self.cvar_camera_zoom.init(self.system, "editor.camera_zoom", "editor camera zoom for ortho projection", 1);

  self.cvar_scale_viewport_size_with_content_scale
    .init(self.system, "editor.scale_viewport_size_with_content_scale", "scale viewport size with pixel density", 1);
  self.cvar_viewport_scale_amount.init(self.system, "editor.viewport_scale_amount", "manual viewport render scale", 1);

  self.cvar_file_thumbnails.init(self.system, "editor.file_thumbnails", "show file thumbnails in content panel", 1);
  self.cvar_file_thumbnail_size
    .init(self.system, "editor.file_thumbnail_size", "file thumbnail size in content panel", 120.0f);
  self.cvar_thumbnail_pool_size
    .init(self.system, "editor.thumbnail_pool_size", "max live thumbnails kept in memory", 256);
  self.cvar_show_meta_files.init(self.system, "editor.show_meta_files", "show oxasset files in conten panel", 0);
  self.cvar_content_sort_field.init(self.system, "editor.content_sort_field", "content panel sort field", 0);
  self.cvar_content_sort_ascending
    .init(self.system, "editor.content_sort_ascending", "sort content panel entries in ascending order", 1);
  self.cvar_content_type_filter
    .init(self.system, "editor.content_type_filter", "content panel asset type filter bitmask", 0);
  self.cvar_show_style_editor.init(self.system, "ui.imgui_style_editor", "show imgui style editor", 0);
  self.cvar_show_imgui_demo.init(self.system, "ui.imgui_demo", "show imgui demo window", 0);
  self.cvar_external_editor
    .init(self.system, "editor.external_editor", "command that opens scripts, empty uses the system default", "");
  self.cvar_wait_for_debugger
    .init(self.system, "editor.wait_for_debugger", "Play waits for a debugger to attach to the C# scripts", 0);
  self.cvar_mcp_enabled.init(self.system, "editor.mcp_enabled", "run the MCP server inside the editor", 1);
  self.cvar_mcp_port.init(self.system, "editor.mcp_port", "first port the MCP server tries to listen on", 7780);
  self.cvar_mcp_token.init(self.system, "editor.mcp_token", "bearer token MCP clients must send, empty for none", "");
  self.cvar_mcp_follow.init(self.system, "editor.mcp_follow", "mutating MCP tools select what they touched", 1);
  self.cvar_mcp_cursor
    .init(self.system, "editor.mcp_cursor", "show a cursor where an agent works, edits wait for it to get there", 1);
}

auto EditorCVar::load(this EditorCVar& self) -> void {
  ZoneScoped;

  const auto& content = File::to_string(EDITOR_CONFIG_FILE_NAME);
  if (content.empty()) {
    return;
  }

  toml::table toml = toml::parse(content);
  const auto config = toml["editor_config"];
  for (auto& project : *config["recent_projects"].as_array()) {
    self.recent_projects.emplace_back(std::filesystem::path(**project.as_string()));
  }

  if (auto v = config["grid"].as_boolean())
    self.cvar_draw_grid.set(v->get());
  if (auto v = config["grid_distance"].as_floating_point())
    self.cvar_draw_grid_distance.set((float)v->get());
  if (auto v = config["camera_speed"].as_floating_point())
    self.cvar_camera_speed.set((float)v->get());
  if (auto v = config["camera_sens"].as_floating_point())
    self.cvar_camera_sens.set((float)v->get());
  if (auto v = config["camera_smooth"].as_boolean())
    self.cvar_camera_smooth.set(v->get());
  if (auto v = config["scale_viewport_size_with_content_scale"].as_boolean())
    self.cvar_scale_viewport_size_with_content_scale.set(v->get());
  if (auto v = config["viewport_scale_amount"].as_integer())
    self.cvar_viewport_scale_amount.set(static_cast<i32>(v->get()));
  if (auto v = config["file_thumbnails"].as_boolean())
    self.cvar_file_thumbnails.set(v->get());
  if (auto v = config["file_thumbnail_size"].as_floating_point())
    self.cvar_file_thumbnail_size.set(static_cast<f32>(v->get()));
  if (auto v = config["thumbnail_pool_size"].as_integer())
    self.cvar_thumbnail_pool_size.set(static_cast<i32>(v->get()));
  if (auto v = config["show_meta_files"].as_boolean())
    self.cvar_show_meta_files.set(v->get());
  if (auto v = config["content_sort_field"].as_integer()) {
    constexpr i64 MAX_CONTENT_SORT_FIELD = 3;
    if (v->get() >= 0 && v->get() <= MAX_CONTENT_SORT_FIELD)
      self.cvar_content_sort_field.set(static_cast<i32>(v->get()));
  }
  if (auto v = config["content_sort_ascending"].as_boolean())
    self.cvar_content_sort_ascending.set(v->get());
  // the content panel masks this down to the bits it knows about
  if (auto v = config["content_type_filter"].as_integer())
    self.cvar_content_type_filter.set(static_cast<i32>(v->get()));
  if (auto v = config["external_editor"].as_string())
    self.cvar_external_editor.set(std::string(v->get()));
  if (auto v = config["wait_for_debugger"].as_boolean())
    self.cvar_wait_for_debugger.set(v->get());
  if (auto v = config["mcp_enabled"].as_boolean())
    self.cvar_mcp_enabled.set(v->get());
  if (auto v = config["mcp_port"].as_integer())
    self.cvar_mcp_port.set(static_cast<i32>(v->get()));
  if (auto v = config["mcp_token"].as_string())
    self.cvar_mcp_token.set(std::string(v->get()));
  if (auto v = config["mcp_follow"].as_boolean())
    self.cvar_mcp_follow.set(v->get());
  if (auto v = config["mcp_cursor"].as_boolean())
    self.cvar_mcp_cursor.set(v->get());

  return;
}

auto EditorCVar::save(this EditorCVar& self) -> void {
  ZoneScoped;

  toml::array recent_projects_array;

  for (auto& project : self.recent_projects)
    recent_projects_array.emplace_back(project.string());

  const auto root = toml::table{
    {"editor_config",
     toml::table{
       {"recent_projects", recent_projects_array},
       {"grid", self.cvar_draw_grid.as_bool()},
       {"grid_distance", self.cvar_draw_grid_distance.get()},
       {"camera_speed", self.cvar_camera_speed.get()},
       {"camera_sens", self.cvar_camera_sens.get()},
       {"camera_smooth", self.cvar_camera_smooth.as_bool()},
       {"scale_viewport_size_with_content_scale", self.cvar_scale_viewport_size_with_content_scale.as_bool()},
       {"viewport_scale_amount", self.cvar_viewport_scale_amount.get()},
       {"file_thumbnails", self.cvar_file_thumbnails.as_bool()},
       {"file_thumbnail_size", self.cvar_file_thumbnail_size.get()},
       {"thumbnail_pool_size", self.cvar_thumbnail_pool_size.get()},
       {"show_meta_files", self.cvar_show_meta_files.as_bool()},
       {"content_sort_field", self.cvar_content_sort_field.get()},
       {"content_sort_ascending", self.cvar_content_sort_ascending.as_bool()},
       {"content_type_filter", self.cvar_content_type_filter.get()},
       {"external_editor", self.cvar_external_editor.get()},
       {"wait_for_debugger", self.cvar_wait_for_debugger.as_bool()},
       {"mcp_enabled", self.cvar_mcp_enabled.as_bool()},
       {"mcp_port", self.cvar_mcp_port.get()},
       {"mcp_token", self.cvar_mcp_token.get()},
       {"mcp_follow", self.cvar_mcp_follow.as_bool()},
       {"mcp_cursor", self.cvar_mcp_cursor.as_bool()},
     }}
  };

  std::stringstream ss;
  ss << "# Oxylus Editor config file \n";
  ss << root;
  auto file = File(EDITOR_CONFIG_FILE_NAME, FileAccess::Write);
  file.write(ss.str());
  file.close();
}

auto EditorCVar::add_recent_project(this EditorCVar& self, const Project* project) -> void {
  const auto project_path = project->get_project_file_path().lexically_normal();
  std::erase_if(self.recent_projects, [&project_path](const std::filesystem::path& recent_path) {
    return recent_path.lexically_normal() == project_path;
  });
  self.recent_projects.emplace(self.recent_projects.begin(), project_path);
}

auto EditorCVar::remove_recent_project(this EditorCVar& self, const std::filesystem::path& path) -> void {
  const auto normalized_path = path.lexically_normal();
  std::erase_if(self.recent_projects, [&normalized_path](const std::filesystem::path& recent_path) {
    return recent_path.lexically_normal() == normalized_path;
  });
}

} // namespace ox
