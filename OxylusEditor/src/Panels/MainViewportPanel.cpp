#include "MainViewportPanel.hpp"

#include <algorithm>
#include <icons/IconsMaterialDesignIcons.h>
#include <imgui_internal.h>

#include "Asset/AssetImporter.hpp"
#include "Asset/AssetManager.hpp"
#include "Core/App.hpp"
#include "Editor.hpp"
#include "UI/PayloadData.hpp"
#include "UI/UI.hpp"

namespace ox {
MainViewportPanel::MainViewportPanel() : EditorPanelState("Scenes", ICON_MDI_VIDEO_3D, true, false) {}

auto MainViewportPanel::init(this MainViewportPanel& self) -> void {
  auto& event_system = App::get_event_system();
  self.app_close_handler = event_system
                             .subscribe<AppCloseEvent>([&self](const AppCloseEvent& e) {
                               for (auto& v : self.viewport_panels) {
                                 if (auto* scene = v->get_scene(); scene && scene->is_playing()) {
                                   scene->stop();
                                 }
                               }
                             })
                             .value_or(0);
  self.scene_load_handler = event_system
                              .subscribe<Editor::ViewportSceneLoadEvent>(
                                [&self](const Editor::ViewportSceneLoadEvent& e) { self.update_dockspace(); }
                              )
                              .value_or(0);
  self.scene_play_handler = event_system
                              .subscribe<Editor::ScenePlayEvent>([&self](const Editor::ScenePlayEvent& e) {
                                App::defer_to_next_frame([&self, scene_id = e.scene_id] {
                                  auto& editor = App::mod<Editor>();
                                  auto play_scene_id = editor.scene_manager.new_play_scene(scene_id);
                                  auto copy_scene = editor.scene_manager.get_scene(play_scene_id);
                                  self.add_new_play_scene(copy_scene);
                                });
                              })
                              .value_or(0);
  self.scene_stop_handler =
    event_system
      .subscribe<Editor::SceneStopEvent>([&self](const Editor::SceneStopEvent& e) {
        auto should_stop_and_remove = [e, &self](const std::unique_ptr<ViewportPanel>& panel) {
          if (!panel) {
            return true;
          }

          auto* editor_scene = panel->get_scene();

          if (editor_scene && editor_scene->get_id() == e.scene_id && editor_scene->is_playing()) {
            editor_scene->stop();
            auto& editor = App::mod<Editor>();
            editor.scene_manager.remove_scene(e.scene_id);
            self.update_dockspace();
            return true;
          }

          return false;
        };

        // We need this since we can't erase while iterating in on_render
        App::defer_to_next_frame([&self, should_stop_and_remove] {
          std::erase_if(self.viewport_panels, should_stop_and_remove);
          std::erase_if(self.pending_viewports, should_stop_and_remove);
        });
      })
      .value_or(0);
}

auto MainViewportPanel::deinit(this MainViewportPanel& self) -> void {
  ZoneScoped;

  // Every handler above captures `self`, and the event system outlives this panel.
  auto& event_system = App::get_event_system();
  std::ignore = event_system.unsubscribe<AppCloseEvent>(self.app_close_handler);
  std::ignore = event_system.unsubscribe<Editor::ViewportSceneLoadEvent>(self.scene_load_handler);
  std::ignore = event_system.unsubscribe<Editor::ScenePlayEvent>(self.scene_play_handler);
  std::ignore = event_system.unsubscribe<Editor::SceneStopEvent>(self.scene_stop_handler);
}

auto MainViewportPanel::reset(this MainViewportPanel& self) -> void {
  ZoneScoped;

  self.viewport_panels.clear();
  self.pending_viewports.clear();
}

auto MainViewportPanel::get_focused_viewport(this const MainViewportPanel& self) -> ViewportPanel* {
  ZoneScoped;

  for (auto& viewport : self.viewport_panels) {
    if (viewport->is_viewport_focused) {
      return viewport.get();
    }
  }

  return nullptr;
}

auto MainViewportPanel::find_viewport(this const MainViewportPanel& self, const EditorScene* scene) -> ViewportPanel* {
  ZoneScoped;

  if (scene == nullptr) {
    return nullptr;
  }

  for (const auto* list : {&self.viewport_panels, &self.pending_viewports}) {
    for (const auto& viewport : *list) {
      if (viewport != nullptr && viewport->get_scene() == scene) {
        return viewport.get();
      }
    }
  }

  return nullptr;
}

auto MainViewportPanel::preferred_viewport(this const MainViewportPanel& self) -> ViewportPanel* {
  ZoneScoped;

  auto* focused = self.get_focused_viewport();
  if (focused != nullptr && focused->get_scene() != nullptr) {
    return focused;
  }

  ViewportPanel* open = nullptr;
  for (const auto& viewport : self.viewport_panels) {
    if (viewport == nullptr || !viewport->visible || viewport->get_scene() == nullptr) {
      continue;
    }

    if (viewport->is_on_screen()) {
      return viewport.get();
    }

    open = open != nullptr ? open : viewport.get();
  }

  return open;
}

auto MainViewportPanel::get_visible_viwports(this const MainViewportPanel& self) -> std::vector<ViewportPanel*> {
  ZoneScoped;

  auto v = std::vector<ViewportPanel*>{};

  for (auto& viewport : self.viewport_panels) {
    if (viewport->visible) {
      v.emplace_back(viewport.get());
    }
  }

  return v;
}

auto MainViewportPanel::is_any_scene_playing(this const MainViewportPanel& self) -> bool {
  ZoneScoped;

  const auto playing = [](const std::unique_ptr<ViewportPanel>& panel) {
    const auto* scene = panel ? panel->get_scene() : nullptr;
    return scene != nullptr && scene->is_playing();
  };

  return std::ranges::any_of(self.viewport_panels, playing) || std::ranges::any_of(self.pending_viewports, playing);
}

auto MainViewportPanel::is_fullscreen(this const MainViewportPanel& self) -> bool {
  ZoneScoped;

  return self.fullscreen_viewport;
}

auto MainViewportPanel::toggle_fullscreen(this MainViewportPanel& self) -> void {
  ZoneScoped;

  self.fullscreen_viewport = !self.fullscreen_viewport;
}

auto MainViewportPanel::add_new_scene(this MainViewportPanel& self, const std::shared_ptr<EditorScene>& scene) -> void {
  ZoneScoped;

  auto* viewport = self.add_viewport();
  viewport->set_context(scene);

  self.update_dockspace();
}

auto MainViewportPanel::add_new_play_scene(this MainViewportPanel& self, const std::shared_ptr<EditorScene>& scene)
  -> void {
  auto* viewport = self.add_viewport();
  viewport->set_context(scene);
  viewport->set_icon(ICON_MDI_CONTROLLER);
  viewport->set_name(fmt::format("Game:{}", scene->get_scene()->scene_name));

  self.update_dockspace();
}

auto MainViewportPanel::add_viewport(this MainViewportPanel& self) -> ViewportPanel* {
  // We create the viewport in the pending queue,
  // this prevents on_render() from seeing it until on_update() has flushed the queue
  auto& viewport = self.pending_viewports.emplace_back(std::make_unique<ViewportPanel>());

  self.update_dockspace();

  return viewport.get();
}

void MainViewportPanel::on_render(this MainViewportPanel& self, const SwapchainInfo& swapchain_info) {
  if (self.on_begin(ImGuiWindowFlags_MenuBar)) {
    auto viewport_size = ImGui::GetContentRegionAvail();
    auto& style = ImGui::GetStyle();
    if (ImGui::BeginMenuBar()) {
      if (ImGui::MenuItem(ICON_MDI_PLUS_THICK)) {
        App::defer_to_next_frame([] { App::mod<Editor>().new_scene(); });
      }
      UI::tooltip_hover("New scene");
      if (ImGui::MenuItem(ICON_MDI_FOLDER_OPEN)) {
        App::defer_to_next_frame([] { App::mod<Editor>().open_scene_file_dialog(); });
      }
      UI::tooltip_hover("Open scene");
      auto button_width = ImGui::CalcTextSize(ICON_MDI_ARROW_EXPAND_ALL, nullptr, true);
      ImGui::SetCursorPosX(viewport_size.x - button_width.x - (style.ItemInnerSpacing.x * 2.f));
      if (ImGui::MenuItem(ICON_MDI_ARROW_EXPAND_ALL)) {
        self.fullscreen_viewport = !self.fullscreen_viewport;
      }
      ImGui::EndMenuBar();
    }

    auto dockspace_id = ImGui::GetID("ViewportDockspace");

    ImGui::DockSpace(dockspace_id, ImVec2(0.0f, 0.0f), ImGuiDockNodeFlags_PassthruCentralNode);

    self.drag_drop();

    if (self.dock_should_update) {
      self.set_dockspace();
      self.dock_should_update = false;
    }

    for (const auto& panel : self.viewport_panels) {
      panel->on_render(swapchain_info);
    }
  }

  self.on_end();
}

void MainViewportPanel::update(this MainViewportPanel& self, const Timestep& timestep, SceneHierarchyPanel* sh) {
  ZoneScoped;

  // Move pending viewports to the main list
  if (!self.pending_viewports.empty()) {
    self.viewport_panels.insert(
      self.viewport_panels.end(),
      std::make_move_iterator(self.pending_viewports.begin()),
      std::make_move_iterator(self.pending_viewports.end())
    );
    self.pending_viewports.clear();
    self.update_dockspace();
  }

  // the hierarchy follows the focused viewport. Until one is focused it takes the first with a scene, otherwise a
  // freshly opened project shows no scene, and the click that focuses the viewport would clear what it picks
  auto* hierarchy_scene = sh->get_scene();
  const auto is_hierarchy_scene_shown = hierarchy_scene != nullptr &&
                                        std::ranges::any_of(self.viewport_panels, [hierarchy_scene](const auto& panel) {
                                          return panel->get_scene() == hierarchy_scene;
                                        });
  auto active_panel = std::ranges::find_if(self.viewport_panels, [](const auto& panel) {
    return panel->is_viewport_focused;
  });
  if (active_panel == self.viewport_panels.end() && !is_hierarchy_scene_shown) {
    active_panel = std::ranges::find_if(self.viewport_panels, [](const auto& panel) {
      return panel->get_scene() != nullptr;
    });
  }

  if (active_panel != self.viewport_panels.end()) {
    auto* panel_scene = (*active_panel)->get_scene();
    // the hierarchy's scene is only safe to read while a viewport still shows it
    const auto is_same_scene = panel_scene == hierarchy_scene || (is_hierarchy_scene_shown && panel_scene &&
                                                                  hierarchy_scene->get_id() == panel_scene->get_id());
    if (!is_same_scene) {
      sh->set_scene(panel_scene);
    }
  }

  for (const auto& panel : self.viewport_panels) {
    auto* panel_scene = panel->get_scene();

    if (panel_scene) {
      panel_scene->get_scene()->input_focused = panel->is_viewport_focused;

      if (panel_scene->is_playing()) {
        panel_scene->get_scene()->enable_all_phases();
        panel_scene->get_scene()->runtime_update(timestep);
      } else {
        panel_scene->get_scene()->disable_phases({flecs::PreUpdate, flecs::OnUpdate});
        panel_scene->get_scene()->runtime_update(timestep);
      }
    }

    if (panel->visible) {
      panel->on_update();
    }
  }

  // history names entities of the scene a closing viewport shows
  const auto is_closing_edit_scene = std::ranges::any_of(self.viewport_panels, [](const auto& panel) {
    return panel != nullptr && !panel->visible && panel->get_scene() != nullptr && !panel->get_scene()->is_playing();
  });
  if (is_closing_edit_scene) {
    App::mod<Editor>().undo_redo_system->clear();
  }

  std::erase_if(self.viewport_panels, [](const std::unique_ptr<ViewportPanel>& ptr) {
    return ptr == nullptr || !ptr->visible;
  });
}

auto MainViewportPanel::update_dockspace(this MainViewportPanel& self) -> void {
  ZoneScoped;
  self.dock_should_update = true;
}

auto MainViewportPanel::set_dockspace(this const MainViewportPanel& self) -> void {
  auto dock_id = ImGui::GetID("ViewportDockspace");

  for (auto& panel : self.viewport_panels) {
    const auto* window = ImGui::FindWindowByName(panel->get_id());
    if (window && window->DockId != 0) {
      continue;
    }

    ImGui::DockBuilderDockWindow(panel->get_id(), dock_id);
  }

  ImGui::DockBuilderFinish(dock_id);
}

void MainViewportPanel::drag_drop(this MainViewportPanel& self) {
  if (ImGui::BeginDragDropTarget()) {
    if (const ImGuiPayload* imgui_payload = ImGui::AcceptDragDropPayload(PayloadData::DRAG_DROP_SOURCE)) {
      const auto* payload = PayloadData::from_payload(imgui_payload);
      const auto path = payload->get_path();
      if (path.extension() == ".oxscene") {
        App::defer_to_next_frame([path] {
          if (const auto opened = App::mod<Editor>().open_scene(path); !opened) {
            OX_LOG_ERROR("{}", opened.error());
          }
        });
      }
    }

    ImGui::EndDragDropTarget();
  }
}

} // namespace ox
