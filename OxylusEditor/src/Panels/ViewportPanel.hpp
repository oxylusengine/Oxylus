#pragma once

#include <atomic>
#include <expected>
#include <gir/types.hpp>
#include <glm/vec2.hpp>
#include <glm/vec3.hpp>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "EditorPanelState.hpp"
#include "Utils/AsyncResult.hpp"
#include "Utils/FrameReadback.hpp"
#include "Utils/SceneManager.hpp"
#include "Utils/SceneTarget.hpp"
#include "Utils/VertexSnap.hpp"

namespace ox {
struct RenderedView;

struct ViewCapture {
  std::string png = {};
  u32 width = 0;
  u32 height = 0;
};

// nullopt when the pixel shows no entity
using ViewPick = AsyncResult<option<flecs::entity_t>>;

struct ViewCameraPose {
  glm::vec3 position = {};
  glm::vec2 yaw_pitch = {};
  f32 fov = 0.0f;
  f32 near_clip = 0.0f;
  f32 far_clip = 0.0f;
  glm::vec2 viewport_size = {};
};

enum class ViewGizmoMode : u8 { None, Translate, Rotate, Scale, Universal, Bounds };

enum class ViewGizmoSpace : u8 { Local, World };

struct ViewGizmoState {
  ViewGizmoMode mode = ViewGizmoMode::None;
  ViewGizmoSpace space = ViewGizmoSpace::Local;
  bool use_snap = false;
  f32 snap_amount = 0.0f;
  f32 rotate_snap_amount = 0.0f;
};

class ViewportPanel : public EditorPanelState {
public:
  flecs::entity editor_camera = {};
  // while set, the fly-cam mirrors this entity's pose instead of taking input, so the viewport looks
  // through a scene camera without changing which camera the renderer picks
  flecs::entity piloted_camera = {};

  bool performance_overlay_visible = true;
  bool is_viewport_focused = {};
  bool is_viewport_hovered = {};
  bool is_ui_capturing_mouse = {};
  bool is_menubar_hovered = {};
  bool is_focus_requested = false;

  ViewportPanel();
  ~ViewportPanel();

  auto on_render(this ViewportPanel& self, gir::Module& module) -> void;
  auto on_update(this ViewportPanel& self) -> void;

  auto set_context(this ViewportPanel& self, const std::shared_ptr<EditorScene>& scene) -> void;
  auto get_scene(this const ViewportPanel& self) -> EditorScene* { return self.editor_scene.get(); }

  auto drag_drop(this const ViewportPanel& self) -> void;

  u64 rendered_frames = 0;

  // the PNG lands once the viewport has rendered, copied back without stalling the GPU
  auto capture(this ViewportPanel& self, u32 max_size) -> std::shared_ptr<AsyncResult<ViewCapture>>;

  // yaw and pitch in degrees
  auto camera_pose(this const ViewportPanel& self) -> option<ViewCameraPose>;
  auto set_camera_pose(
    this ViewportPanel& self,
    option<glm::vec3> position,
    option<glm::vec2> yaw_pitch,
    option<glm::vec3> look_at,
    option<f32> fov
  ) -> std::expected<void, std::string>;
  auto focus_camera_on(this ViewportPanel& self, flecs::entity entity) -> std::expected<void, std::string>;
  auto look_through(this ViewportPanel& self, option<flecs::entity> camera) -> std::expected<void, std::string>;

  // uv covers the displayed image, (0, 0) is its top left
  auto request_pick(this ViewportPanel& self, glm::vec2 uv) -> std::shared_ptr<ViewPick>;

  // `visible` only says that the panel is open, its tab can still be behind another one and then it doesn't render
  auto is_on_screen(this const ViewportPanel& self) -> bool;
  // screen positions on the displayed image, nullopt when it isn't on screen or the point is outside of it
  auto uv_to_screen(this const ViewportPanel& self, glm::vec2 uv) -> option<ImVec2>;
  auto world_to_screen(this const ViewportPanel& self, glm::vec3 position) -> option<ImVec2>;

  auto gizmo_state(this const ViewportPanel& self) -> ViewGizmoState;
  auto set_gizmo(
    this ViewportPanel& self,
    option<ViewGizmoMode> mode,
    option<ViewGizmoSpace> space,
    option<bool> use_snap,
    option<f32> snap_amount,
    option<f32> rotate_snap_amount
  ) -> ViewGizmoState;

private:
  // the grid and the outline of the selection, over the scene and under its UI
  auto draw_overlays(this ViewportPanel& self, gir::Module& module, const RenderedView& view, gir::ValueId target)
    -> void;
  // the transforms to outline
  auto highlighted_transforms(this const ViewportPanel& self) -> std::vector<u32>;
  // reads what is under the requested points from `entity_ids`, which is from `RendererInstance::draw_entity_ids`
  auto record_picks(this ViewportPanel& self, gir::Module& module, gir::ValueId entity_ids) -> void;
  auto poll_picks(this ViewportPanel& self) -> void;
  auto fail_picks(this ViewportPanel& self, std::string_view message) -> void;
  // whether the mouse belongs to the gizmo that was drawn last frame
  auto is_mouse_on_gizmo(this const ViewportPanel& self) -> bool;
  // copies `target` back for whoever asked for a capture
  auto record_captures(this ViewportPanel& self, gir::Module& module, gir::ValueId target) -> void;
  auto poll_captures(this ViewportPanel& self) -> void;
  auto place_camera(this ViewportPanel& self, glm::vec3 position, glm::vec2 yaw_pitch) -> void;

  struct PickRequest {
    glm::vec2 uv = {};
    // null for a click, which selects what it finds
    std::shared_ptr<ViewPick> pick = {};
  };

  struct PickReadback {
    std::vector<PickRequest> requests = {};
    // a transform index for each of them
    FrameReadback readback = {};
    std::weak_ptr<Scene> scene = {};
  };

  std::vector<PickRequest> pick_requests = {};
  std::vector<PickReadback> pick_readbacks = {};

  struct CaptureRequest {
    std::shared_ptr<AsyncResult<ViewCapture>> capture = {};
    u32 max_size = 0;
  };

  struct CaptureReadback {
    std::vector<CaptureRequest> requests = {};
    FrameReadback readback = {};
    gir::Format format = gir::Format::Undefined;
    u32 width = 0;
    u32 height = 0;
  };

  std::vector<CaptureRequest> capture_requests = {};
  std::vector<CaptureReadback> capture_readbacks = {};
  // the editor camera before look_through took it over
  option<ViewCameraPose> piloted_return_pose = nullopt;

  std::shared_ptr<EditorScene> editor_scene = nullptr;
  bool draw_scene_stats = false;
  // Play was pressed and is held until a debugger attaches
  bool is_waiting_for_debugger = false;

  enum class AspectRatio : i32 {
    Auto = 0,
    _16x9,
    _16x10,
    _3x2,
    _4x3,
    _21x9,
    _32x9,
    _9x16,
  };
  AspectRatio viewport_aspect_ratio = AspectRatio::Auto;

  ImVec2 render_size = {};
  ImVec2 scaled_render_size = {};
  ImVec2 viewport_bounds_[2] = {};
  ImVec2 viewport_size = {};
  ImVec2 viewport_offset = {};
  ImVec2 viewport_position = {};
  ImVec2 gizmo_position = ImVec2(1.0f, 1.0f);
  // ImGuizmo goes on about the last one after it stopped being drawn
  bool is_gizmo_shown = false;
  i32 gizmo_type = -1;
  i32 gizmo_mode = 0;

  bool use_snap = true;
  f32 snap_amount = 1.f;
  f32 rotate_snap_amount = 45.f;

  VertexSnap vertex_snap = {};

  f32 volume_level = 0.f;

  bool terrain_brush_enabled = false;
  bool terrain_stroke_active = false;
  TerrainBrush terrain_brush = {};

  bool draw_component_gizmos = true;
  f32 gizmo_icon_size = 32.f;
  bool draw_entity_highlighting = true;

  SceneTarget scene_target = {};

  // Camera
  f32 translation_dampening = 0.15f;
  f32 rotation_dampening = 0.08f;
  // Editor camera orientation state; the scene camera derives its basis from the transform rotation.
  glm::vec2 camera_yaw_pitch = glm::vec2(0.0f);
  glm::vec3 camera_position_target = glm::vec3(0.0f);
  glm::vec2 camera_yaw_pitch_target = glm::vec2(0.0f);
  glm::vec2 locked_mouse_position = glm::vec2(0.0f);
  glm::vec3 translation_velocity = glm::vec3(0);
  glm::vec2 rotation_velocity = glm::vec2(0);

  struct SettingsUI;
  ImGuiTextFilter settings_filter = {};
  bool show_advanced_settings = false;

  auto draw_settings_panel(this ViewportPanel& self) -> void;
  auto draw_render_settings(this ViewportPanel& self, SettingsUI& ui) -> void;
  auto draw_device_settings(this ViewportPanel& self, SettingsUI& ui) -> void;
  auto draw_viewport_settings(this ViewportPanel& self, SettingsUI& ui) -> void;
  auto draw_gizmo_settings_panel(this ViewportPanel& self) -> void;
  auto draw_snap_settings_panel(this ViewportPanel& self) -> void;
  auto draw_terrain_brush_settings_panel(this ViewportPanel& self) -> void;
  auto update_terrain_brush(this ViewportPanel& self, glm::vec2 viewport_uv) -> void;
  auto draw_sound_settings_panel(this ViewportPanel& self) -> void;
  auto draw_stats_overlay(this const ViewportPanel& self, bool draw_scene_stats) -> void;
  auto draw_gizmos(this ViewportPanel& self) -> void;
  auto transform_gizmos_button_group(this ViewportPanel& self, ImVec2 start_cursor_pos) -> void;
  auto scene_button_group(this ViewportPanel& self, ImVec2 start_cursor_pos) -> void;
};
} // namespace ox
