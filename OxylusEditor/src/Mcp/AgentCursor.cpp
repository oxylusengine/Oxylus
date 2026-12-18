#include "Mcp/AgentCursor.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <fmt/format.h>
#include <glm/geometric.hpp>
#include <imgui_internal.h>
#include <iterator>
#include <tracy/Tracy.hpp>
#include <utility>

#include "Editor.hpp"
#include "Panels/ContentPanel.hpp"
#include "Panels/SceneHierarchyPanel.hpp"
#include "Panels/ViewportPanel.hpp"
#include "Scene/Scene.hpp"
#include "UI/UI.hpp"
#include "Utils/SceneManager.hpp"

namespace ox {
constexpr static auto LONGEST_TRAVEL = std::chrono::milliseconds(900);
constexpr static auto STOP_TIME = std::chrono::milliseconds(250);
constexpr static auto LINGER_TIME = std::chrono::seconds(4);
constexpr static f32 SMOOTH_TIME = 0.11f;
constexpr static f32 ARRIVAL_DISTANCE = 5.0f;
constexpr static f32 FADE_TIME = 0.25f;
constexpr static f32 RIPPLE_TIME = 0.45f;
// a frame that took longer than this would make the cursor jump
constexpr static f32 LONGEST_FRAME = 0.05f;

static auto window_center(const c8* window_id) -> option<ImVec2> {
  const auto* window = ImGui::FindWindowByName(window_id);
  if (window == nullptr || !window->Active || window->Hidden) {
    return nullopt;
  }

  return window->InnerRect.GetCenter();
}

static auto viewport_of(Editor& editor, const SceneID scene) -> const ViewportPanel* {
  const auto* editor_scene = editor.scene_manager.find_scene(scene);

  return editor_scene != nullptr ? editor.main_viewport_panel.find_viewport(editor_scene) : nullptr;
}

static auto locate_world(Editor& editor, const SceneID scene, const glm::vec3 position) -> option<ImVec2> {
  const auto* viewport = viewport_of(editor, scene);

  return viewport != nullptr ? viewport->world_to_screen(position) : nullopt;
}

auto AgentCursor::set_target(this AgentCursor& self, AgentAim aim) -> void {
  self.target = std::move(aim);
  self.marked = nullopt;
  self.is_there = false;
  self.aimed_at = Clock::now();
}

auto AgentCursor::next_stop(this AgentCursor& self) -> void {
  self.set_target(std::move(self.stops.front()));
  self.stops.pop_front();
}

auto AgentCursor::aim(this AgentCursor& self, const std::string_view action, AgentAim aim, const usize backlog)
  -> void {
  self.action = action;
  self.stops.clear();
  self.smooth_time = SMOOTH_TIME / (1.0f + 0.5f * static_cast<f32>(backlog));
  self.set_target(std::move(aim));
}

auto AgentCursor::has_arrived(this const AgentCursor& self) -> bool {
  return self.is_there || Clock::now() - self.aimed_at > LONGEST_TRAVEL;
}

auto AgentCursor::click(this AgentCursor& self) -> void { self.ripple = 0.0f; }

auto AgentCursor::visit(this AgentCursor& self, std::vector<AgentAim> touched) -> void {
  self.stops.assign(std::make_move_iterator(touched.begin()), std::make_move_iterator(touched.end()));
  if (!self.stops.empty()) {
    self.next_stop();
  }
}

auto AgentCursor::mark_last_item(this AgentCursor& self) -> void {
  if (!ImGui::IsItemVisible()) {
    return;
  }

  const auto min = ImGui::GetItemRectMin();
  const auto max = ImGui::GetItemRectMax();
  // rows span the panel and their text is on the left
  self.marked = ImVec2(std::min((min.x + max.x) * 0.5f, min.x + UI::scale(90.0f)), (min.y + max.y) * 0.5f);
}

auto AgentCursor::mark_item(this AgentCursor& self, const flecs::entity entity) -> void {
  if (const auto* spot = std::get_if<EntitySpot>(&self.target.spot); spot != nullptr && spot->entity == entity.id()) {
    self.mark_last_item();
  }
}

auto AgentCursor::mark_item(this AgentCursor& self, const std::filesystem::path& path) -> void {
  const auto* spot = std::get_if<FileSpot>(&self.target.spot);
  if (spot == nullptr) {
    return;
  }

  // an asset without a source file is known by its path without `.oxasset`
  const auto is_asset_file = path.extension() == ".oxasset" && path.parent_path() == spot->path.parent_path() &&
                             path.stem() == spot->path.filename();
  if (is_asset_file || path == spot->path) {
    self.mark_last_item();
  }
}

auto AgentCursor::locate(this const AgentCursor& self, Editor& editor) -> option<ImVec2> {
  auto& panels = editor.editor_panel_registry;

  if (const auto* world_spot = std::get_if<WorldSpot>(&self.target.spot)) {
    const auto point = locate_world(editor, world_spot->scene, world_spot->position);

    return point.has_value() ? point : window_center(panels.get<SceneHierarchyPanel>().get_id());
  }

  if (const auto* view_spot = std::get_if<ViewSpot>(&self.target.spot)) {
    const auto* viewport = viewport_of(editor, view_spot->scene);

    return viewport != nullptr ? viewport->uv_to_screen(view_spot->uv) : nullopt;
  }

  if (std::holds_alternative<FileSpot>(self.target.spot)) {
    return self.marked.has_value() ? self.marked : window_center(panels.get<ContentPanel>().get_id());
  }

  if (const auto* panel_spot = std::get_if<PanelSpot>(&self.target.spot)) {
    return window_center(panel_spot->window_id.c_str());
  }

  const auto* spot = std::get_if<EntitySpot>(&self.target.spot);
  const auto* editor_scene = spot != nullptr ? editor.scene_manager.find_scene(spot->scene) : nullptr;
  if (editor_scene == nullptr) {
    return nullopt;
  }

  const auto& world = editor_scene->get_scene()->world;
  if (!world.is_alive(spot->entity)) {
    return nullopt;
  }

  const auto entity = flecs::entity(world, spot->entity);
  if (entity.has<TransformComponent>()) {
    const auto origin = glm::vec3(Scene::get_world_transform(entity)[3]);
    if (const auto point = locate_world(editor, spot->scene, origin); point.has_value()) {
      return point;
    }
  }

  return self.marked.has_value() ? self.marked : window_center(panels.get<SceneHierarchyPanel>().get_id());
}

// a critically damped spring, so it can be aimed elsewhere at any time without a visible kink
auto AgentCursor::move(this AgentCursor& self, const glm::vec2 destination, const f32 delta) -> void {
  const auto omega = 2.0f / self.smooth_time;
  const auto x = omega * delta;
  const auto decay = 1.0f / (1.0f + x + 0.48f * x * x + 0.235f * x * x * x);
  const auto offset = *self.position - destination;
  const auto step = (self.velocity + offset * omega) * delta;

  self.velocity = (self.velocity - step * omega) * decay;
  self.position = destination + (offset + step) * decay;
}

auto AgentCursor::draw_shape(this const AgentCursor& self, const bool is_busy) -> void {
  const auto* viewport = ImGui::GetMainViewport();
  auto* list = ImGui::GetForegroundDrawList();
  const auto tip = ImVec2(self.position->x, self.position->y);

  const auto accent = [](const f32 alpha) {
    const auto color = ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive);

    return ImGui::ColorConvertFloat4ToU32(ImVec4(color.x, color.y, color.z, alpha));
  };

  if (self.ripple < 1.0f) {
    const auto left = 1.0f - self.ripple;
    const auto radius = UI::scale(4.0f + 22.0f * (1.0f - left * left));
    list->AddCircle(tip, radius, accent(left * self.opacity), 0, UI::scale(2.5f));
  }

  auto arrow = std::array{ImVec2(0.0f, 0.0f), ImVec2(17.0f, 7.0f), ImVec2(9.5f, 9.5f), ImVec2(7.0f, 17.0f)};
  for (auto& point : arrow) {
    point = tip + UI::scale(point);
  }

  const auto point_count = static_cast<i32>(arrow.size());
  const auto outline_color = ImGui::ColorConvertFloat4ToU32(ImVec4(1.0f, 1.0f, 1.0f, self.opacity));
  list->AddConcavePolyFilled(arrow.data(), point_count, accent(self.opacity));
  list->AddPolyline(arrow.data(), point_count, outline_color, ImDrawFlags_Closed, UI::scale(1.5f));

  const auto text = self.target.subject.empty() ? self.action : fmt::format("{}: {}", self.action, self.target.subject);
  const auto padding = UI::scale(ImVec2(8.0f, 4.0f));
  const auto spinner_width = is_busy ? ImGui::GetFontSize() : 0.0f;
  const auto text_size = ImGui::CalcTextSize(text.c_str());
  const auto chip_size = ImVec2(text_size.x + spinner_width + padding.x * 2.0f, text_size.y + padding.y * 2.0f);

  // stays on screen next to the right and bottom edges
  const auto limit = viewport->Pos + viewport->Size - chip_size;
  auto chip = tip + UI::scale(ImVec2(16.0f, 18.0f));
  chip.x = std::max(std::min(chip.x, limit.x), viewport->Pos.x);
  if (chip.y > limit.y) {
    chip.y = tip.y - chip_size.y - UI::scale(6.0f);
  }

  const auto text_color = ImGui::ColorConvertFloat4ToU32(ImVec4(0.08f, 0.08f, 0.08f, self.opacity));
  list->AddRectFilled(chip, chip + chip_size, accent(self.opacity), chip_size.y * 0.5f);
  list->AddText(chip + padding, text_color, text.c_str());

  if (is_busy) {
    const auto center = ImVec2(chip.x + chip_size.x - padding.x - spinner_width * 0.35f, chip.y + chip_size.y * 0.5f);
    const auto angle = static_cast<f32>(std::fmod(ImGui::GetTime() * 6.0, 2.0 * static_cast<f64>(IM_PI)));
    list->PathArcTo(center, spinner_width * 0.28f, angle, angle + IM_PI * 1.4f);
    list->PathStroke(text_color, UI::scale(2.0f), ImDrawFlags_None);
  }
}

auto AgentCursor::draw(this AgentCursor& self, Editor& editor, const bool is_busy) -> void {
  ZoneScoped;

  const auto now = Clock::now();
  if (self.aimed_at == Clock::time_point()) {
    return;
  }

  const auto is_active = is_busy || !self.stops.empty() || now - self.aimed_at < LINGER_TIME;
  if (!is_active && self.opacity <= 0.0f) {
    return;
  }

  const auto delta = std::min(ImGui::GetIO().DeltaTime, LONGEST_FRAME);
  self.opacity = std::clamp(self.opacity + (is_active ? delta : -delta) / FADE_TIME, 0.0f, 1.0f);
  self.ripple = std::min(self.ripple + delta / RIPPLE_TIME, 1.0f);

  if (!self.position.has_value()) {
    const auto center = ImGui::GetMainViewport()->GetCenter();
    self.position = glm::vec2(center.x, center.y);
  }

  // a tool that acts nowhere in particular only changes the text
  auto destination = *self.position;
  if (const auto point = self.locate(editor); point.has_value()) {
    destination = glm::vec2(point->x, point->y);
    self.move(destination, delta);
  }

  self.marked = nullopt;
  if (!self.is_there && glm::distance(*self.position, destination) < UI::scale(ARRIVAL_DISTANCE)) {
    self.is_there = true;
    self.arrived_at = now;
  }

  self.draw_shape(is_busy);

  // after drawing, so the panels get to mark the next stop before it is looked up
  if (!self.stops.empty() && self.is_there && now - self.arrived_at > STOP_TIME) {
    self.next_stop();
  }
}
} // namespace ox
