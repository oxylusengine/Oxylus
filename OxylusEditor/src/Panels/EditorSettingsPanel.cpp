#include "EditorSettingsPanel.hpp"

#include <algorithm>
#include <cmath>
#include <icons/IconsMaterialDesignIcons.h>
#include <imgui.h>
#include <misc/cpp/imgui_stdlib.h>

#include "Core/App.hpp"
#include "Core/Enum.hpp"
#include "Core/Input.hpp"
#include "Editor.hpp"
#include "Render/RenderContext.hpp"
#include "UI/UI.hpp"
#include "UI/UIScale.hpp"

namespace ox {
EditorSettingsPanel::EditorSettingsPanel() : EditorPanelState("Editor Settings", ICON_MDI_COGS, false) {
  this->window_default_size = {500, 380};
  this->window_sizing_cond = ImGuiCond_Always;
  this->window_center_at_appear = true;
}

auto EditorSettingsPanel::option_row_to_sv(OptionRows row) -> std::string_view {
  ZoneScoped;

  switch (row) {
    case OptionRows::General : return "General";
    case OptionRows::Keybinds: return "Keybinds";
    default                  : return "Unknown";
  }
}

auto EditorSettingsPanel::draw_general_tab(this EditorSettingsPanel& self) -> void {
  ZoneScoped;

  ImGui::BeginChild("right_panel", ImVec2(UI::scale(320.0f), 0.0f), ImGuiChildFlags_Borders);
  {
    auto& editor = App::mod<Editor>();
    auto& undo_redo_system = editor.undo_redo_system;
    UI::begin_properties(UI::default_properties_flags | ImGuiTableFlags_BordersInnerH, true, 0.4f);

    auto& context_cvar = App::get_rendercontext().context_cvar;
    auto& ui_scale_cvar = context_cvar.cvar_ui_scale;
    const auto os_ui_scale = ui_scale_from_content_scale(App::get_window().get_content_scale());
    const auto applied_ui_scale = normalize_ui_scale_multiplier(ui_scale_cvar.get());
    const auto applied_ui_scale_percent = static_cast<i32>(std::round(applied_ui_scale * 100.0f));
    if (!self.ui_scale_edit_initialized || !self.ui_scale_dirty) {
      self.pending_ui_scale_percent = applied_ui_scale_percent;
      self.ui_scale_edit_initialized = true;
    }

    UI::begin_property_grid("UI scale", "Sets the scale for ImGui and RmlUi.");
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
    if (ImGui::SliderInt("##ui_scale", &self.pending_ui_scale_percent, 50, 200, "%d%%")) {
      self.pending_ui_scale_percent = std::clamp(
        static_cast<i32>(std::round(self.pending_ui_scale_percent / 5.0f)) * 5,
        50,
        200
      );
    }

    const auto action_button_width = std::max(
      1.0f,
      (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f
    );
    if (ImGui::Button("Reset", ImVec2(action_button_width, 0.0f))) {
      self.pending_ui_scale_percent = static_cast<i32>(std::round(os_ui_scale * 100.0f));
    }

    self.ui_scale_dirty = self.pending_ui_scale_percent != applied_ui_scale_percent;
    ImGui::SameLine();
    ImGui::BeginDisabled(!self.ui_scale_dirty);
    if (ImGui::Button("Save", ImVec2(action_button_width, 0.0f))) {
      const auto multiplier = static_cast<f32>(self.pending_ui_scale_percent) / 100.0f;
      ui_scale_cvar.set(normalize_ui_scale_multiplier(multiplier));
      context_cvar.save();
      self.ui_scale_dirty = false;
    }
    ImGui::EndDisabled();
    UI::end_property_grid();

    UI::text("OS scale", fmt::format("{:.0f}%", os_ui_scale * 100.0f));

    if (self.ui_scale_dirty) {
      UI::text("After save", fmt::format("{}%", self.pending_ui_scale_percent));
    }

    auto current_history_size = undo_redo_system->get_max_history_size();
    if (UI::property("Undo history size", &current_history_size))
      undo_redo_system->set_max_history_size(current_history_size);
    UI::end_properties();

    ImGui::SeparatorText("External editor");

    auto external_editor = editor.editor_cvar.cvar_external_editor.get();
    ImGui::SetNextItemWidth(-FLT_MIN);
    if (ImGui::InputText("##external_editor", &external_editor)) {
      editor.editor_cvar.cvar_external_editor.set(std::move(external_editor));
    }

    if (ImGui::IsItemDeactivatedAfterEdit()) {
      editor.editor_cvar.save();
    }

    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("Placeholders: {file}, {line}, {column}, {root}");
    ImGui::TextWrapped("{root} is the project directory, empty uses the system default");
    ImGui::TextWrapped("VS Code: code {root} --goto {file}:{line}:{column}");
    ImGui::PopStyleColor();

    ImGui::SeparatorText("MCP");

    auto& cvar = editor.editor_cvar;
    auto is_mcp_enabled = cvar.cvar_mcp_enabled.as_bool();
    if (ImGui::Checkbox("Enabled##mcp", &is_mcp_enabled)) {
      cvar.cvar_mcp_enabled.set(is_mcp_enabled ? 1 : 0);
      cvar.save();
    }

    auto is_cursor_shown = cvar.cvar_mcp_cursor.as_bool();
    if (ImGui::Checkbox("Show Agent Cursor##mcp", &is_cursor_shown)) {
      cvar.cvar_mcp_cursor.set(is_cursor_shown ? 1 : 0);
      cvar.save();
    }
    ImGui::SetItemTooltip("Agents move a cursor to what they edit, and the edit waits for it to get there");

    if (!self.is_mcp_port_active) {
      self.mcp_port_edit = cvar.cvar_mcp_port.get();
    }
    ImGui::InputInt("Port##mcp", &self.mcp_port_edit, 0);
    self.is_mcp_port_active = ImGui::IsItemActive();
    if (ImGui::IsItemDeactivatedAfterEdit()) {
      cvar.cvar_mcp_port.set(std::clamp(self.mcp_port_edit, 1, 65535));
      cvar.save();
    }

    if (!self.is_mcp_token_active) {
      self.mcp_token_edit = cvar.cvar_mcp_token.get();
    }
    ImGui::InputTextWithHint(
      "##mcp_token",
      "token, empty for none",
      &self.mcp_token_edit,
      ImGuiInputTextFlags_Password
    );
    self.is_mcp_token_active = ImGui::IsItemActive();
    if (ImGui::IsItemDeactivatedAfterEdit()) {
      cvar.cvar_mcp_token.set(std::string(self.mcp_token_edit));
      cvar.save();
    }

    if (editor.mcp_server.is_running) {
      ImGui::TextWrapped("listening on http://127.0.0.1:%u/mcp", static_cast<u32>(editor.mcp_server.bound_port));
    } else if (!editor.mcp_server.last_error.empty()) {
      ImGui::TextWrapped("%s", editor.mcp_server.last_error.c_str());
    } else {
      ImGui::TextUnformatted("not running");
    }
  }
  ImGui::EndChild();
}

auto EditorSettingsPanel::draw_keybinds_tab() -> void {
  ZoneScoped;

  ImGui::BeginChild("right_panel", ImVec2(UI::scale(320.0f), 0.0f), ImGuiChildFlags_Borders);
  {
    auto& input = App::mod<Input>();
    auto bindings = input.get_bindings();
    static std::string waiting_for_bind = "";

    UI::begin_properties(UI::default_properties_flags | ImGuiTableFlags_BordersInnerH, true, 0.4f);

    for (auto& [binding_id, binding] : bindings) {
      if (binding.context == "editor") {
        ImGui::PushID(binding_id.c_str());

        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(binding.action_id.c_str());

        ImGui::TableNextColumn();

        if (waiting_for_bind == binding_id) {
          // --- LISTENING STATE ---
          ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.8f, 0.6f, 0.0f, 1.0f));
          ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
          ImGui::Button("Press any key...", ImVec2(-FLT_MIN, 0));
          ImGui::PopStyleColor(2);

          auto [numkeys, key_state] = input.get_keyboard_state();
          auto mod_code = input.get_mod_state();
          auto mod_code_as_scan_code = ScanCode::Unknown;
          if (mod_code & ModCode::AnyAlt) {
            mod_code_as_scan_code = ScanCode::LeftAlt;
          } else if (mod_code & ModCode::AnyControl) {
            mod_code_as_scan_code = ScanCode::LeftControl;
          } else if (mod_code & ModCode::AnyShift) {
            mod_code_as_scan_code = ScanCode::LeftShift;
          }

          if (key_state[static_cast<u32>(ScanCode::Escape)]) {
            waiting_for_bind = "";
          } else {
            for (u32 i = static_cast<u32>(ScanCode::A); i < numkeys; ++i) {
              auto scan_code = static_cast<ScanCode>(i);

              if (key_state[i] && scan_code != mod_code_as_scan_code) {
                std::ignore = input.rebind_action(binding_id, {InputCode(scan_code, mod_code)});

                waiting_for_bind = "";
                break;
              }
            }
          }
        } else {
          if (!binding.primary_inputs.empty()) {
            auto scan_code = binding.primary_inputs.front().scan_code;
            auto mod_code = binding.primary_inputs.front().mod_code;
            auto mod_code_to_scan_code = ScanCode::Unknown;
            if (mod_code & ModCode::AnyAlt) {
              mod_code_to_scan_code = ScanCode::LeftAlt;
            } else if (mod_code & ModCode::AnyControl) {
              mod_code_to_scan_code = ScanCode::LeftControl;
            } else if (mod_code & ModCode::AnyShift) {
              mod_code_to_scan_code = ScanCode::LeftShift;
            }
            std::string_view current_key_name = input.get_key_name(Input::get_key_code_from_scan_code(scan_code));
            std::string_view current_mod_name = input.get_key_name(
              Input::get_key_code_from_scan_code(mod_code_to_scan_code)
            );
            std::string button_name = current_key_name.data();
            if (!current_mod_name.empty()) {
              button_name = fmt::format("{} + {}", current_mod_name, current_key_name);
            }
            if (ImGui::Button(button_name.c_str(), ImVec2(-FLT_MIN, 0))) {
              waiting_for_bind = binding_id;
            }
          }
        }

        ImGui::PopID();
      }
    }

    UI::end_properties();
  }
  ImGui::EndChild();
}

auto EditorSettingsPanel::on_render(this EditorSettingsPanel& self, const SwapchainInfo& swapchain_info) -> void {
  constexpr ImGuiWindowFlags window_flags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoDocking |
                                            ImGuiWindowFlags_NoResize;
  if (self.on_begin(window_flags)) {
    constexpr auto table_flags = ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_BordersOuter |
                                 ImGuiTableFlags_BordersV | ImGuiTableFlags_BordersH;

    if (ImGui::BeginTable("options_table", 2, table_flags)) {
      ImGui::TableSetupColumn("##side_view", ImGuiTableColumnFlags_WidthFixed, UI::scale(100.0f));
      ImGui::TableNextRow();
      ImGui::TableNextColumn();
      if (ImGui::BeginTable("options_side", 1, ImGuiTableFlags_BordersH)) {
        for (u32 opt_index = 0; opt_index < static_cast<u32>(OptionRows::Count); opt_index++) {
          auto opt = static_cast<OptionRows>(opt_index);
          auto opt_sv = self.option_row_to_sv(opt);
          ImGui::TableNextRow();
          ImGui::TableNextColumn();
          if (ImGui::Selectable(opt_sv.data(), self.selected_row == opt)) {
            self.selected_row = opt;
          }
        }
        ImGui::EndTable();
      }
      ImGui::TableNextColumn();

      switch (self.selected_row) {
        case OptionRows::General: {
          self.draw_general_tab();
          break;
        }
        case OptionRows::Keybinds: {
          self.draw_keybinds_tab();
          break;
        }
        default: break;
      }

      ImGui::EndTable();
    }

    self.on_end();
  }
}
} // namespace ox
