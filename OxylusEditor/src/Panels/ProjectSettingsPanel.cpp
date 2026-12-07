#include "ProjectSettingsPanel.hpp"

#include <ResourceCompiler.hpp>
#include <icons/IconsMaterialDesignIcons.h>
#include <imgui.h>
#include <misc/cpp/imgui_stdlib.h>

#include "Core/App.hpp"
#include "Core/ProjectSettings.hpp"
#include "Editor.hpp"
#include "Project/Project.hpp"
#include "UI/UI.hpp"
#include "Utils/Log.hpp"

namespace ox {
static auto apply_settings(const Project& project, const ProjectSettings& settings) -> void {
  ZoneScoped;

  App::set_project_settings(settings);
  App::mod<rc::ResourceCompiler>().set_import_defaults({.sampling_mode = settings.default_sampling_mode});

  const auto written = settings.write(project.settings_path());
  if (!written.has_value()) {
    OX_LOG_ERROR("Couldn't write project settings: {}", written.error());
  }
}

ProjectSettingsPanel::ProjectSettingsPanel() : EditorPanelState("Project Settings", ICON_MDI_COGS, false) {
  this->window_default_size = {500, 220};
  this->window_sizing_cond = ImGuiCond_Always;
  this->window_center_at_appear = true;
}

auto ProjectSettingsPanel::on_render(this ProjectSettingsPanel& self, const SwapchainInfo& swapchain_info) -> void {
  constexpr ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoDocking |
                                            ImGuiWindowFlags_NoResize;
  if (!self.on_begin(window_flags)) {
    return;
  }

  const auto& project = App::mod<Editor>().active_project;
  if (!project || project->get_project_file_path().empty()) {
    ImGui::TextUnformatted("Open a project to edit its settings");
    self.on_end();
    return;
  }

  const auto settings_path = project->settings_path();
  if (self.draft_path != settings_path || ImGui::IsWindowAppearing()) {
    self.draft = App::get_project_settings();
    self.draft_path = settings_path;
  }

  auto& settings = self.draft;
  auto is_changed = false;

  UI::begin_properties(UI::default_properties_flags | ImGuiTableFlags_BordersInnerH, true, 0.4f);

  UI::begin_property_grid("Start Scene", "Scene opened by the editor and the game on start, relative to the assets");
  ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
  ImGui::InputText("##start_scene", &settings.start_scene);
  is_changed |= ImGui::IsItemDeactivatedAfterEdit();
  UI::end_property_grid();

  constexpr auto sampler_modes = std::array{
    SamplingMode::LinearRepeated,
    SamplingMode::LinearClamped,
    SamplingMode::NearestRepeated,
    SamplingMode::NearestClamped,
    SamplingMode::LinearRepeatedAnisotropy,
  };
  const char* sampler_names[sampler_modes.size()] = {};
  for (usize i = 0; i < sampler_modes.size(); i++) {
    sampler_names[i] = to_sampling_mode_name(sampler_modes[i]).data();
  }

  auto sampler_index = 0;
  for (usize i = 0; i < sampler_modes.size(); i++) {
    if (sampler_modes[i] == settings.default_sampling_mode) {
      sampler_index = static_cast<i32>(i);
    }
  }

  if (
    UI::property(
      "Default Sampler",
      &sampler_index,
      sampler_names,
      static_cast<i32>(sampler_modes.size()),
      "Applies to newly created and newly imported materials. A glTF texture sampler set to nearest still wins"
    )
  ) {
    settings.default_sampling_mode = sampler_modes[static_cast<usize>(sampler_index)];
    is_changed = true;
  }

  UI::end_properties();

  if (is_changed) {
    apply_settings(*project, settings);
  }

  self.on_end();
}
} // namespace ox
