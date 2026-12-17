#include "ViewportPanel.hpp"

#include <ImGuizmo.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <glm/gtc/color_space.hpp>
#include <glm/gtc/packing.hpp>
#include <glm/gtx/matrix_decompose.hpp>
#include <icons/IconsMaterialDesignIcons.h>
#include <imgui.h>
#include <limits>
#include <type_traits>
#include <vir/Allocator.hpp>
#include <vir/Module.hpp>
#include <vir/RenderGraph.hpp>
#include <vir/Types.hpp>

#include "Actions/EntityActions.hpp"
#include "Actions/SceneActions.hpp"
#include "Asset/AssetImporter.hpp"
#include "Asset/AssetManager.hpp"
#include "Asset/AssetMeta.hpp"
#include "CinematicEditorPanel.hpp"
#include "Core/App.hpp"
#include "Core/Enum.hpp"
#include "Core/Input.hpp"
#include "Core/JobManager.hpp"
#include "Editor.hpp"
#include "Memory/Stack.hpp"
#include "OS/File.hpp"
#include "Physics/Physics.hpp"
#include "Render/Camera.hpp"
#include "Render/DebugRenderer.hpp"
#include "Render/RenderContext.hpp"
#include "Render/RendererInstance.hpp"
#include "Render/Upscaler.hpp"
#include "Render/Utils/PushConstants.hpp"
#include "Render/Utils/Samplers.hpp"
#include "Render/Utils/TextureFormat.hpp"
#include "Scene/ComponentRegistry.hpp"
#include "Scene/Components.hpp"
#include "UI/ImGuiRenderer.hpp"
#include "UI/PayloadData.hpp"
#include "UI/RmlUI.hpp"
#include "UI/UI.hpp"
#include "Utils/EditorGrid.hpp"
#include "Utils/Log.hpp"
#include "Utils/OxMath.hpp"
#include "Utils/Png.hpp"
#include "Utils/ThumbnailManager.hpp"

namespace ox {
static auto capture_bytes_per_pixel(vir::Format format) -> u32 {
  switch (format) {
    case vir::Format::RGBA8Unorm  :
    case vir::Format::RGBA8Srgb   :
    case vir::Format::BGRA8Unorm  :
    case vir::Format::BGRA8Srgb   : return 4;
    case vir::Format::RGBA16Sfloat: return 8;
    default                       : return 0;
  }
}

// RGBA8 with alpha forced opaque, scRGB is read as linear with 1.0 as paper white
static auto convert_capture_pixels(std::span<const u8> source, vir::Format format, u32 width, u32 height) -> RgbaImage {
  const auto count = static_cast<usize>(width) * height;
  auto out = RgbaImage{.pixels = std::vector<u8>(count * 4), .width = width, .height = height};
  const auto is_bgra = format == vir::Format::BGRA8Unorm || format == vir::Format::BGRA8Srgb;
  for (usize index = 0; index < count; index++) {
    auto* texel = &out.pixels[index * 4];
    if (format == vir::Format::RGBA16Sfloat) {
      u16 halves[3] = {};
      std::memcpy(halves, source.data() + index * 4 * sizeof(u16), sizeof(halves));
      const auto linear = glm::clamp(
        glm::vec3(glm::unpackHalf1x16(halves[0]), glm::unpackHalf1x16(halves[1]), glm::unpackHalf1x16(halves[2])),
        0.0f,
        1.0f
      );
      const auto encoded = glm::round(glm::convertLinearToSRGB(linear) * 255.0f);
      texel[0] = static_cast<u8>(encoded.r);
      texel[1] = static_cast<u8>(encoded.g);
      texel[2] = static_cast<u8>(encoded.b);
    } else {
      texel[0] = source[index * 4 + (is_bgra ? 2 : 0)];
      texel[1] = source[index * 4 + 1];
      texel[2] = source[index * 4 + (is_bgra ? 0 : 2)];
    }

    texel[3] = 255;
  }

  return out;
}

// the edges of the unit cube [-0.5, 0.5]^3 under `world`
static auto draw_unit_box(DebugRenderer& debug_renderer, const glm::mat4& world, const glm::vec4& color) -> void {
  auto corners = std::array<glm::vec3, 8>{};
  for (u32 i = 0; i < corners.size(); i++) {
    const auto local = glm::vec3((i & 1) != 0 ? 0.5f : -0.5f, (i & 2) != 0 ? 0.5f : -0.5f, (i & 4) != 0 ? 0.5f : -0.5f);
    corners[i] = glm::vec3(world * glm::vec4(local, 1.0f));
  }

  for (u32 i = 0; i < corners.size(); i++) {
    for (const u32 bit : {1u, 2u, 4u}) {
      if ((i & bit) == 0) {
        debug_renderer.draw_line(corners[i], corners[i | bit], 1.0f, color, false);
      }
    }
  }
}

static auto dump_frame_ir(const RendererInstance& renderer_instance) -> void {
  const auto ir = renderer_instance.dump_program();
  if (ir.empty()) {
    OX_LOG_WARN("no frame program has been compiled yet");
    return;
  }

  const auto path = std::filesystem::absolute("logs/frame_ir.txt");
  auto file = File(path, FileAccess::Write);
  if (file.error != FileError::None) {
    OX_LOG_ERROR("failed to open {}: {}", path.string(), file_error_to_str(file.error));
    return;
  }

  file.write(ir);
  OX_LOG_INFO("wrote frame IR to {}", path.string());
}

struct GizmoInfo {
  f32 icon_size;
  f32 width;
  f32 height;
  f32 xpos;
  f32 ypos;
  glm::mat4 view_proj;
  Frustum frustum;
};
template <typename... Components>
static auto show_component_gizmos(const GizmoInfo& gizmo_info, Scene& scene, Editor& editor) -> void {
  ZoneScoped;

  const auto& component_icons = editor.editor_theme.component_icon_map;
  const auto scaled_icon_size = UI::scale(gizmo_info.icon_size);

  const auto draw_icon = [&](flecs::entity entity, const c8* icon, const c8* name) {
    const glm::vec3 pos = Scene::get_world_transform(entity)[3];

    if (gizmo_info.frustum.is_inside(pos) == (u32)Intersection::Outside)
      return;

    const glm::vec2 screen_pos = math::world_to_screen(
      pos,
      gizmo_info.view_proj,
      gizmo_info.width,
      gizmo_info.height,
      gizmo_info.xpos,
      gizmo_info.ypos
    );
    ImGui::SetCursorPos({screen_pos.x - scaled_icon_size * 0.5f, screen_pos.y - scaled_icon_size * 0.5f});
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.7f, 0.7f, 0.7f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.1f, 0.1f, 0.1f, 0.1f));

    ImGui::PushFont(nullptr, gizmo_info.icon_size);
    ImGui::PushID(static_cast<i32>(entity.id()));
    if (ImGui::Button(icon, {scaled_icon_size, scaled_icon_size})) {
      auto& editor_context = editor.get_context();
      editor_context.reset(EditorContext::Type::Entity, nullopt, entity);
    }
    ImGui::PopID();
    ImGui::PopFont();

    ImGui::PopStyleColor(2);

    UI::tooltip_hover(name);
  };

  const auto draw_component = [&]<typename Component>() {
    const auto icon_entry = component_icons.find(typeid(Component).hash_code());
    if (icon_entry == component_icons.end()) {
      return;
    }

    const auto* name = short_type_name<Component>();
    ImGui::PushID(name);
    scene.world.query_builder<const TransformComponent, const Component>().template without<Hidden>().build().each(
      [&](flecs::entity entity, const TransformComponent&, const Component& component) {
        const auto* icon = icon_entry->second;
        if constexpr (std::is_same_v<Component, LightComponent>) {
          switch (component.type) {
            case LightComponent::Directional: icon = ICON_MDI_WEATHER_SUNNY; break;
            case LightComponent::Spot       : icon = ICON_MDI_SPOTLIGHT; break;
            case LightComponent::Point      : break;
          }
        }
        draw_icon(entity, icon, name);
      }
    );
    ImGui::PopID();
  };

  (draw_component.template operator()<Components>(), ...);
}

// drives the settings popup: each section body runs once to scan (search matches, modified rows),
// optionally once to reset, then once to draw, so the header knows its state before the body is drawn
struct ViewportPanel::SettingsUI {
  enum class Pass : u8 { Scan, Reset, Draw };

  struct Section {
    const c8* name = nullptr;
    const AutoCVar_Int* toggle = nullptr;
    const c8* toggle_tooltip = nullptr;
    // locks the toggle and the body, shown as the toggle's tooltip
    const c8* locked_reason = nullptr;
    // replaces the body with locked_reason
    bool unsupported = false;
    const c8* tag = nullptr;
    const c8* tag_tooltip = nullptr;
  };

  static constexpr f32 WIDGET_WIDTH = 0.5f;
  static constexpr ImVec4 TAG_COLOR = ImVec4(1.0f, 0.4f, 0.3f, 1.0f);
  static constexpr ImGuiTreeNodeFlags SECTION_FLAGS = ImGuiTreeNodeFlags_SpanAvailWidth |
                                                      ImGuiTreeNodeFlags_AllowOverlap | ImGuiTreeNodeFlags_Framed |
                                                      ImGuiTreeNodeFlags_FramePadding |
                                                      ImGuiTreeNodeFlags_NoTreePushOnOpen;

  const ImGuiTextFilter& filter;
  i32 open_action = -1;
  bool show_advanced = false;
  // walk sections resetting them without drawing anything
  bool reset_only = false;
  ImU32 modified_color = 0;
  ImVec4 accent_color = {};

  Pass pass = Pass::Draw;
  bool section_name_matches = false;
  bool in_advanced = false;
  u32 visible_rows = 0;
  u32 modified_rows = 0;
  u32 shown_sections = 0;

  auto visible(this const SettingsUI& self, const c8* label) -> bool {
    if (self.in_advanced && !self.show_advanced && !self.filter.IsActive())
      return false;
    return self.section_name_matches || self.filter.PassFilter(label);
  }

  template <typename T, typename F>
  auto row(this SettingsUI& self, const c8* label, T* value, const T default_value, F&& draw) -> void {
    const auto modified = *value != default_value;
    switch (self.pass) {
      case Pass::Scan:
        self.visible_rows += self.visible(label);
        self.modified_rows += modified;
        return;
      case Pass::Reset: *value = default_value; return;
      case Pass::Draw : break;
    }

    if (!self.visible(label))
      return;

    draw();
    // the widget is the row's last item, so the menu attaches to it
    if (ImGui::BeginPopupContextItem()) {
      if (ImGui::MenuItem("Reset to Default", nullptr, false, modified))
        *value = default_value;
      ImGui::EndPopup();
    }
    if (modified)
      ImGui::TableSetBgColor(ImGuiTableBgTarget_CellBg, self.modified_color, 0);
  }

  auto checkbox(this SettingsUI& self, const c8* label, const AutoCVar_Int& cvar, const c8* tooltip = nullptr) -> void {
    self.row(label, cvar.get_ptr(), cvar.get_default(), [&] { UI::property(label, cvar.get_ptr_bool(), tooltip); });
  }

  auto checkbox(
    this SettingsUI& self, const c8* label, bool* value, const bool default_value, const c8* tooltip = nullptr
  ) -> void {
    self.row(label, value, default_value, [&] { UI::property(label, value, tooltip); });
  }

  auto drag(
    this SettingsUI& self,
    const c8* label,
    const AutoCVar_Int& cvar,
    const i32 min_value,
    const i32 max_value,
    const c8* tooltip = nullptr
  ) -> void {
    self.row(label, cvar.get_ptr(), cvar.get_default(), [&] {
      UI::property(label, cvar.get_ptr(), min_value, max_value, 1.0f, tooltip);
    });
  }

  auto drag(
    this SettingsUI& self,
    const c8* label,
    const AutoCVar_Float& cvar,
    const f32 min_value,
    const f32 max_value,
    const c8* tooltip = nullptr
  ) -> void {
    self.row(label, cvar.get_ptr(), cvar.get_default(), [&] {
      UI::property<f32>(label, cvar.get_ptr(), min_value, max_value, tooltip);
    });
  }

  auto combo(
    this SettingsUI& self,
    const c8* label,
    i32* value,
    const i32 default_value,
    std::span<const c8*> items,
    const c8* tooltip = nullptr
  ) -> void {
    self.row(label, value, default_value, [&] {
      UI::property(label, value, items.data(), static_cast<i32>(items.size()), tooltip);
    });
  }

  auto combo(
    this SettingsUI& self,
    const c8* label,
    const AutoCVar_Int& cvar,
    std::span<const c8*> items,
    const c8* tooltip = nullptr
  ) -> void {
    self.combo(label, cvar.get_ptr(), cvar.get_default(), items, tooltip);
  }

  template <typename E>
    requires std::is_enum_v<E>
  auto combo(
    this SettingsUI& self,
    const c8* label,
    E* value,
    const E default_value,
    std::span<const c8*> items,
    const c8* tooltip = nullptr
  ) -> void {
    self.row(label, value, default_value, [&] {
      auto index = static_cast<i32>(*value);
      if (UI::property(label, &index, items.data(), static_cast<i32>(items.size()), tooltip))
        *value = static_cast<E>(index);
    });
  }

  auto info(this SettingsUI& self, const c8* label, std::string_view value, const c8* tooltip = nullptr) -> void {
    if (self.pass == Pass::Scan)
      self.visible_rows += self.visible(label);
    else if (self.pass == Pass::Draw && self.visible(label))
      UI::text(label, value, tooltip);
  }

  auto begin_disabled(this const SettingsUI& self, const bool disabled) -> void {
    if (self.pass == Pass::Draw)
      ImGui::BeginDisabled(disabled);
  }

  auto end_disabled(this const SettingsUI& self) -> void {
    if (self.pass == Pass::Draw)
      ImGui::EndDisabled();
  }

  auto begin_advanced(this SettingsUI& self) -> void { self.in_advanced = true; }
  auto end_advanced(this SettingsUI& self) -> void { self.in_advanced = false; }

  template <typename F>
  auto section(this SettingsUI& self, const Section& desc, F&& body) -> void {
    self.section_name_matches = self.filter.PassFilter(desc.name);
    self.in_advanced = false;

    const auto reset = [&] {
      self.pass = Pass::Reset;
      body();
      if (desc.toggle)
        desc.toggle->set_default();
    };
    if (self.reset_only) {
      reset();
      return;
    }

    self.pass = Pass::Scan;
    self.visible_rows = 0;
    self.modified_rows = 0;
    body();
    if (desc.toggle && desc.toggle->get() != desc.toggle->get_default())
      ++self.modified_rows;
    if (self.visible_rows == 0 && !(desc.toggle && self.section_name_matches))
      return;
    ++self.shown_sections;

    const auto frame_padding = ImGui::GetStyle().FramePadding;
    const auto spacing = ImGui::GetStyle().ItemInnerSpacing.x;
    const auto header_y = ImGui::GetCursorPosY();
    auto header_x = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - frame_padding.x;

    if (self.filter.IsActive())
      ImGui::SetNextItemOpen(true);
    else if (self.open_action != -1)
      ImGui::SetNextItemOpen(self.open_action != 0);
    const auto open = ImGui::TreeNodeEx(desc.name, SECTION_FLAGS);

    // header widgets are laid out right to left on top of the header frame
    ImGui::PushID(desc.name);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0.0f, 0.0f));
    const auto place = [&](const f32 width) {
      header_x -= width;
      ImGui::SameLine();
      ImGui::SetCursorPos(ImVec2(header_x, header_y + frame_padding.y));
      header_x -= spacing;
    };

    if (desc.toggle) {
      place(ImGui::GetFrameHeight());
      ImGui::BeginDisabled(desc.locked_reason != nullptr);
      ImGui::Checkbox("##toggle", desc.toggle->get_ptr_bool());
      ImGui::EndDisabled();
      UI::tooltip_hover(desc.locked_reason ? desc.locked_reason : desc.toggle_tooltip);
    }

    auto reset_clicked = false;
    if (self.modified_rows > 0) {
      place(ImGui::CalcTextSize(ICON_MDI_RESTORE).x);
      ImGui::PushStyleColor(ImGuiCol_Text, self.accent_color);
      ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
      reset_clicked = ImGui::SmallButton(ICON_MDI_RESTORE "##reset");
      ImGui::PopStyleColor(2);
      UI::tooltip_hover("Reset this section to defaults");
    }

    if (desc.tag) {
      place(ImGui::CalcTextSize(desc.tag).x);
      ImGui::TextColored(TAG_COLOR, "%s", desc.tag);
      UI::tooltip_hover(desc.tag_tooltip);
    }
    ImGui::PopStyleVar();
    ImGui::PopID();

    if (reset_clicked)
      reset();

    if (!open)
      return;

    ImGui::TreePush(desc.name);
    if (desc.unsupported) {
      ImGui::PushTextWrapPos(0.0f);
      ImGui::TextDisabled("%s", desc.locked_reason);
      ImGui::PopTextWrapPos();
    } else if (UI::begin_properties(UI::default_properties_flags, true, WIDGET_WIDTH)) {
      self.pass = Pass::Draw;
      ImGui::BeginDisabled(desc.locked_reason || (desc.toggle && !desc.toggle->as_bool()));
      body();
      ImGui::EndDisabled();
      UI::end_properties();
    }
    ImGui::TreePop();
  }
};

ViewportPanel::ViewportPanel() : EditorPanelState("Viewport", ICON_MDI_TERRAIN, true) {
  ZoneScoped;

  auto& render_context = App::get_rendercontext();
  if (render_context.pipeline("entity_mouse_picking") == vir::PipelineID::Invalid) {
    auto& vfs = App::get_vfs();
    auto shaders_dir = vfs.resolve_physical_dir(VFS::APP_DIR, "Shaders");
    auto shader_file = AssetFile::unpack(shaders_dir / "editor.oxpack");
    if (!shader_file.has_value()) {
      return;
    }

    for (const auto& entry : shader_file->entries) {
      const auto* pipeline_data = std::get_if<ShaderPipelineData>(&entry.data);
      if (!pipeline_data) {
        continue;
      }

      render_context.create_pipeline(*pipeline_data);
    }
  }
}

ViewportPanel::~ViewportPanel() {
  for (const auto& readback : capture_readbacks) {
    App::get_rendercontext().destroy_buffer(readback.buffer);
    for (const auto& request : readback.requests) {
      request.capture->fail("the viewport was closed");
    }
  }

  for (const auto& request : capture_requests) {
    request.capture->fail("the viewport was closed");
  }

  for (const auto& request : pick_requests) {
    request.pick->fail("the viewport was closed");
  }

  for (const auto* pick : {&pending_pick_2d, &pending_pick_3d}) {
    if (pick->buffer != BufferID::Invalid) {
      App::get_rendercontext().destroy_buffer(pick->buffer);
    }
  }

  auto& event_system = App::get_event_system();
  if (editor_scene) {
    std::ignore = event_system.emit<Editor::SceneStopEvent>(Editor::SceneStopEvent(editor_scene->get_id()));
  }
}

auto ViewportPanel::on_render(this ViewportPanel& self, const SwapchainInfo& swapchain_info) -> void {
  ZoneScoped;

  constexpr ImGuiWindowFlags flags = ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_MenuBar;

  auto& editor = App::mod<Editor>();

  self.poll_captures();

  if (self.is_focus_requested) {
    self.is_focus_requested = false;
    ImGui::SetWindowFocus(self.get_id());
  }

  ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.1f, 0.1f, 0.1f, 1.f));
  if (self.on_begin(flags)) {
    if (ImGui::BeginPopupContextItem("viewport context")) {
      if (self.editor_scene && !self.editor_scene->is_playing()) {
        if (ImGui::MenuItem("Unload Scene")) {
          self.editor_scene = nullptr;
          self.set_name("Viewport");
          editor.reset_current_docking_layout();
        }
      }
      ImGui::EndPopup();
    }

    bool viewport_settings_popup = false;
    bool gizmo_settings_popup = false;
    bool snap_settings_popup = false;
    bool terrain_brush_settings_popup = false;
    bool sound_settings_popup = false;
    ImVec2 start_cursor_pos = ImGui::GetCursorPos();

    if (ImGui::BeginMenuBar()) {
      if (self.editor_scene && !self.editor_scene->is_playing()) {
        if (ImGui::MenuItem(ICON_MDI_CONTENT_SAVE)) {
          editor.save_scene();
        }
        UI::tooltip_hover("Save scene");
        if (ImGui::MenuItem(ICON_MDI_CONTENT_SAVE_MOVE)) {
          editor.save_scene_as();
        }
        UI::tooltip_hover("Save scene as");
      }
      if (ImGui::MenuItem(ICON_MDI_COG)) {
        viewport_settings_popup = true;
      }
      if (ImGui::MenuItem(ICON_MDI_INFORMATION, nullptr, self.draw_scene_stats)) {
        self.draw_scene_stats = !self.draw_scene_stats;
      }
      if (ImGui::MenuItem(ICON_MDI_SPHERE, nullptr, gizmo_settings_popup)) {
        gizmo_settings_popup = true;
      }
      if (ImGui::MenuItem(ICON_MDI_MAGNET, nullptr, snap_settings_popup)) {
        snap_settings_popup = true;
      }
      if (ImGui::MenuItem(ICON_MDI_BRUSH, nullptr, self.terrain_brush_enabled)) {
        terrain_brush_settings_popup = true;
      }

      auto& audio_engine = App::mod<AudioEngine>();
      auto sound_muted = audio_engine.get_device_volume() <= 0.f;
      const char* sound_icon = sound_muted ? ICON_MDI_VOLUME_MUTE : ICON_MDI_VOLUME_HIGH;
      if (ImGui::MenuItem(sound_icon, nullptr, sound_settings_popup)) {
        audio_engine.set_device_volume(sound_muted ? 100.f : 0.f);
      }
      UI::tooltip_hover("Left-click to toggle mute, right-click for settings");
      if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
        sound_settings_popup = true;
      }

      ImGui::EndMenuBar();
    }

    ImGuiWindow* imgui_window = ImGui::GetCurrentWindow();
    ImRect menu_bar_rect = imgui_window->MenuBarRect();
    self.is_menubar_hovered = ImGui::IsMouseHoveringRect(menu_bar_rect.Min, menu_bar_rect.Max);

    self.draw_stats_overlay(self.draw_scene_stats);

    if (viewport_settings_popup)
      ImGui::OpenPopup("viewport_settings");

    ImGui::SetNextWindowSize(UI::scale(ImVec2(380.0f, 0.0f)));
    if (ImGui::BeginPopup("viewport_settings")) {
      self.draw_settings_panel();
      ImGui::EndPopup();
    }

    if (gizmo_settings_popup)
      ImGui::OpenPopup("gizmo_settings");

    ImGui::SetNextWindowSize(UI::scale(ImVec2(325.0f, 0.0f)));
    if (ImGui::BeginPopup("gizmo_settings")) {
      self.draw_gizmo_settings_panel();
      ImGui::EndPopup();
    }

    if (snap_settings_popup)
      ImGui::OpenPopup("snap_settings");

    ImGui::SetNextWindowSize(UI::scale(ImVec2(325.0f, 0.0f)));
    if (ImGui::BeginPopup("snap_settings")) {
      self.draw_snap_settings_panel();
      ImGui::EndPopup();
    }

    if (terrain_brush_settings_popup)
      ImGui::OpenPopup("terrain_brush_settings");

    ImGui::SetNextWindowSize(UI::scale(ImVec2(345.0f, 0.0f)));
    if (ImGui::BeginPopup("terrain_brush_settings")) {
      self.draw_terrain_brush_settings_panel();
      ImGui::EndPopup();
    }

    if (sound_settings_popup)
      ImGui::OpenPopup("sound_settings", ImGuiPopupFlags_MouseButtonRight);
    ImGui::SetNextWindowSize(UI::scale(ImVec2(225.0f, 0.0f)));
    if (ImGui::BeginPopup("sound_settings")) {
      self.draw_sound_settings_panel();
      ImGui::EndPopup();
    }

    const ImVec2 viewport_min_region = ImGui::GetWindowContentRegionMin();
    const ImVec2 viewport_max_region = ImGui::GetWindowContentRegionMax();
    self.viewport_position = ImGui::GetWindowPos();

    self.viewport_size = ImGui::GetContentRegionAvail();
    self.render_size = self.viewport_size;
    self.viewport_offset = {};

    // aspect ratio constraints
    if (self.viewport_aspect_ratio != AspectRatio::Auto) {
      float target_aspect = 0.0f;
      switch (self.viewport_aspect_ratio) {
        case AspectRatio::_16x9 : target_aspect = 16.0f / 9.0f; break;
        case AspectRatio::_16x10: target_aspect = 16.0f / 10.0f; break;
        case AspectRatio::_3x2  : target_aspect = 3.0f / 2.0f; break;
        case AspectRatio::_4x3  : target_aspect = 4.0f / 3.0f; break;
        case AspectRatio::_21x9 : target_aspect = 21.0f / 9.0f; break;
        case AspectRatio::_32x9 : target_aspect = 32.0f / 9.0f; break;
        case AspectRatio::_9x16 : target_aspect = 9.0f / 16.0f; break;
        default                 : break;
      }

      const float window_aspect = self.viewport_size.x / self.viewport_size.y;

      if (window_aspect > target_aspect) {
        self.render_size.x = self.viewport_size.y * target_aspect;
        self.viewport_offset.x = (self.viewport_size.x - self.render_size.x) * 0.5f;
      } else {
        self.render_size.y = self.viewport_size.x / target_aspect;
        self.viewport_offset.y = (self.viewport_size.y - self.render_size.y) * 0.5f;
      }
    }

    const auto render_scale = editor.editor_cvar.cvar_scale_viewport_size_with_content_scale.as_bool()
                                ? ImGui::GetIO().DisplayFramebufferScale.x
                                : static_cast<f32>(
                                    1u << static_cast<u32>(editor.editor_cvar.cvar_viewport_scale_amount.get())
                                  ); // 0->1, 1->2, 2->4, 3->8
    self.scaled_render_size = {
      std::round(self.render_size.x * render_scale),
      std::round(self.render_size.y * render_scale),
    };
    self.viewport_bounds_[0] = {
      viewport_min_region.x + self.viewport_position.x + self.viewport_offset.x,
      viewport_min_region.y + self.viewport_position.y + self.viewport_offset.y
    };
    self.viewport_bounds_[1] = {
      self.viewport_bounds_[0].x + self.render_size.x,
      self.viewport_bounds_[0].y + self.render_size.y
    };

    self.is_viewport_focused = ImGui::IsWindowFocused();
    self.is_viewport_hovered = ImGui::IsWindowHovered();

    if (!self.editor_scene) {
      const auto warning_text = "No scene!";
      const auto text_width = ImGui::CalcTextSize(warning_text).x;
      ImGui::SetCursorPosX((self.viewport_size.x - text_width) * 0.5f);
      ImGui::SetCursorPosY(self.viewport_size.y * 0.5f);
      ImGui::Text(warning_text);

      self.on_end();

      return;
    }

    auto renderer_instance = self.editor_scene->get_scene()->get_renderer_instance();
    if (!renderer_instance) {
      const auto warning_text = "No scene render output!";
      const auto text_width = ImGui::CalcTextSize(warning_text).x;
      ImGui::SetCursorPosX((self.viewport_size.x - text_width) * 0.5f);
      ImGui::SetCursorPosY(self.viewport_size.y * 0.5f);
      ImGui::Text(warning_text);
    } else {
      // set per frame since viewports can share a scene, and a play scene is a copy the editor camera isn't in
      const auto is_editor_camera_usable = !self.editor_scene->is_playing() && self.editor_camera.is_alive() &&
                                           self.editor_camera.has<CameraComponent>();
      renderer_instance->camera_override = is_editor_camera_usable ? self.editor_camera.id() : 0;

      constexpr auto get_mouse_texel_coords =
        [](glm::uvec2 render_s, ImVec2 window_pos, ImVec2 content_min, ImVec2 content_max, ImVec2 mouse_pos)
        -> glm::uvec2 {
        ImVec2 rendered_min = {window_pos.x + content_min.x, window_pos.y + content_min.y};
        ImVec2 rendered_max = {window_pos.x + content_max.x, window_pos.y + content_max.y};
        ImVec2 rendered_size = {rendered_max.x - rendered_min.x, rendered_max.y - rendered_min.y};

        if (
          mouse_pos.x < rendered_min.x || mouse_pos.x > rendered_max.x || mouse_pos.y < rendered_min.y ||
          mouse_pos.y > rendered_max.y
        ) {
          return glm::uvec2(~0_u32);
        }

        glm::vec2 mouse_rel = {mouse_pos.x - rendered_min.x, mouse_pos.y - rendered_min.y};

        return glm::uvec2{
          static_cast<u32>((mouse_rel.x / rendered_size.x) * render_s.x),
          static_cast<u32>((mouse_rel.y / rendered_size.y) * render_s.y)
        };
      };

      auto mouse_pos = ImGui::GetMousePos();

      ImVec2 corrected_min_region = {
        viewport_min_region.x + self.viewport_offset.x,
        viewport_min_region.y + self.viewport_offset.y
      };
      ImVec2 corrected_max_region = {
        corrected_min_region.x + self.render_size.x,
        corrected_min_region.y + self.render_size.y
      };

      // picking and the terrain brush index the visbuffer, which sits at render resolution while an
      // upscaler is active, so map into that rather than the displayed size
      const auto picking_render_size = renderer_instance->get_render_size();
      const auto picking_target_size = picking_render_size.x > 0 && picking_render_size.y > 0
                                         ? picking_render_size
                                         : glm::uvec2(self.scaled_render_size.x, self.scaled_render_size.y);

      glm::uvec2 picking_texel = get_mouse_texel_coords(
        {static_cast<f32>(picking_target_size.x), static_cast<f32>(picking_target_size.y)},
        self.viewport_position,
        corrected_min_region,
        corrected_max_region,
        mouse_pos
      );
      auto pick_texel = picking_texel;
      if (!self.pick_requests.empty() && !self.is_view_pick_issued) {
        const auto target_size = glm::vec2(picking_target_size);
        const auto texel = glm::clamp(self.pick_requests.front().uv * target_size, glm::vec2(0.0f), target_size - 1.0f);
        pick_texel = glm::uvec2(texel);
      }

      const auto has_view_pick = !self.pick_requests.empty();
      if ((self.mouse_picking_enabled && !self.terrain_brush_enabled) || has_view_pick) {
        self.mouse_picking_stages(renderer_instance, pick_texel);
      }

      self.update_terrain_brush(
        picking_texel.x == ~0_u32 ? glm::vec2(-1.0f) : glm::vec2(picking_texel) / glm::vec2(picking_target_size)
      );

      if (editor.editor_cvar.cvar_draw_grid.as_bool()) {
        add_editor_grid_stage(*renderer_instance, [] {
          return App::mod<Editor>().editor_cvar.cvar_draw_grid_distance.get();
        });
      }

      const auto& scene_target = self.scene_target.ensure(
        {static_cast<u32>(self.scaled_render_size.x), static_cast<u32>(self.scaled_render_size.y)},
        swapchain_info.format
      );
      const auto rendered = self.editor_scene->get_scene()->render(
        scene_target.attachment_info(),
        glm::ivec2{static_cast<i32>(self.viewport_bounds_[0].x), static_cast<i32>(self.viewport_bounds_[0].y)},
        glm::ivec2{static_cast<i32>(self.render_size.x), static_cast<i32>(self.render_size.y)},
        glm::ivec2{static_cast<i32>(self.scaled_render_size.x), static_cast<i32>(self.scaled_render_size.y)},
        self.is_viewport_focused
      );
      self.pending_pick_2d.submitted(rendered);
      self.pending_pick_3d.submitted(rendered);
      if (!rendered) {
        OX_LOG_ERROR("failed to render the viewport ({})", std::to_underlying(rendered.error()));
      } else {
        self.rendered_frames += 1;
        self.record_captures();
      }

      ImGui::SetCursorPos(
        {ImGui::GetCursorPosX() + self.viewport_offset.x, ImGui::GetCursorPosY() + self.viewport_offset.y}
      );
      UI::image(scene_target.view(), ImVec2{self.render_size.x, self.render_size.y});

      self.drag_drop();
    }

    if (!self.editor_scene->is_playing()) {
      if (self.editor_camera.is_alive() && self.editor_camera.has<CameraComponent>()) {
        self.editor_camera.enable();

        if (!self.terrain_brush_enabled) {
          self.draw_gizmos();
        }
      }
      self.transform_gizmos_button_group(start_cursor_pos);
    }

    self.scene_button_group(start_cursor_pos);

    self.is_ui_capturing_mouse = ImGui::IsAnyItemHovered() || ImGui::IsAnyItemActive() ||
                                 ImGui::IsPopupOpen(
                                   nullptr,
                                   ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel
                                 );
    self.editor_scene->get_scene()->set_rml_accepts_mouse(
      self.is_viewport_hovered && !self.is_ui_capturing_mouse && !self.is_menubar_hovered
    );
  } else {
    self.is_viewport_focused = false;
    self.is_viewport_hovered = false;
  }
  ImGui::PopStyleColor();

  self.on_end();
}

auto ViewportPanel::on_update(this ViewportPanel& self) -> void {
  if (!self.editor_scene || !self.editor_camera.is_alive() || !self.editor_camera.has<CameraComponent>()) {
    return;
  }

  if (
    self.piloted_camera && self.piloted_camera.is_alive() && self.piloted_camera.has<TransformComponent>() &&
    self.piloted_camera != self.editor_camera
  ) {
    const auto& source_transform = self.piloted_camera.get<TransformComponent>();
    auto& transform = self.editor_camera.get_mut<TransformComponent>();
    transform.position = source_transform.position;
    transform.rotation = source_transform.rotation;

    auto& camera = self.editor_camera.get_mut<CameraComponent>();
    if (self.piloted_camera.has<CameraComponent>()) {
      camera.fov = self.piloted_camera.get<CameraComponent>().fov;
    }

    // kept in sync so releasing the pilot resumes from where the shot left off instead of snapping
    const auto euler = glm::eulerAngles(transform.rotation);
    self.camera_yaw_pitch = {euler.y, euler.x};

    self.editor_camera.modified<TransformComponent>();
    return;
  }

  if (!self.is_viewport_hovered || self.editor_scene->get_scene()->is_running()) {
    return;
  }

  auto& editor = App::mod<Editor>();

  const f32 dt = static_cast<f32>(App::get_timestep().get_seconds());

  auto& cam = self.editor_camera.get_mut<CameraComponent>();
  auto& tc = self.editor_camera.get_mut<TransformComponent>();
  glm::vec3 final_position = self.camera_position_target;
  glm::vec2 final_yaw_pitch = self.camera_yaw_pitch_target;

  const auto is_ortho = cam.projection == CameraComponent::Projection::Orthographic;
  if (is_ortho) {
    final_position = {0.0f, 0.0f, 0.0f};
    final_yaw_pitch = {0.0f, 0.0f};
  }

  const auto& window = App::get_window();

  auto& input_sys = App::mod<Input>();
  if (input_sys.get_key_pressed(ScanCode::F)) {
    auto& editor_context = editor.get_context();
    if (editor_context.entity.has_value()) {
      const auto entity_tc = editor_context.entity->get<TransformComponent>();
      auto final_pos = entity_tc.position + cam.forward;
      final_pos += -5.0f * cam.forward;
      final_position = final_pos;
    }
  }

  const auto camera_sens = editor.editor_cvar.cvar_camera_sens.get() * glm::radians(2.0f);
  const auto camera_speed = editor.editor_cvar.cvar_camera_speed.get();

  if ((input_sys.get_mouse_held(MouseCode::Middle) || input_sys.get_mouse_held(MouseCode::Right)) && !is_ortho) {
    const glm::vec2 new_mouse_position = input_sys.get_mouse_position_rel();
    window.set_cursor_override(WindowCursor::Crosshair);

    if (input_sys.get_mouse_moved()) {
      const glm::vec2 change = new_mouse_position * camera_sens;
      final_yaw_pitch.x -= change.x;
      final_yaw_pitch.y = glm::clamp(final_yaw_pitch.y - change.y, glm::radians(-89.9f), glm::radians(89.9f));
    }

    const float max_move_speed = camera_speed * (ImGui::IsKeyDown(ImGuiKey_LeftShift) ? 3.0f : 1.0f) * dt;

    if (input_sys.get_key_held(ScanCode::W))
      final_position += cam.forward * max_move_speed;
    else if (input_sys.get_key_held(ScanCode::S))
      final_position -= cam.forward * max_move_speed;
    if (input_sys.get_key_held(ScanCode::D))
      final_position += cam.right * max_move_speed;
    else if (input_sys.get_key_held(ScanCode::A))
      final_position -= cam.right * max_move_speed;

    if (input_sys.get_key_held(ScanCode::Q)) {
      final_position.y -= max_move_speed;
    } else if (input_sys.get_key_held(ScanCode::E)) {
      final_position.y += max_move_speed;
    }
  }
  // Panning
  else if (ImGui::IsMouseDown(ImGuiMouseButton_Middle)) {
    const glm::vec2 new_mouse_position = input_sys.get_mouse_position_rel();
    window.set_cursor_override(WindowCursor::ResizeAll);

    const glm::vec2 change = new_mouse_position - self.locked_mouse_position;

    if (input_sys.get_mouse_moved()) {
      const f32 pan_speed = camera_speed * (ImGui::IsKeyDown(ImGuiKey_LeftShift) ? 3.0f : 1.0f) * 0.01f;
      final_position += cam.forward * change.y * pan_speed;
      final_position += cam.right * change.x * pan_speed;
    }
  }

  self.camera_position_target = final_position;
  self.camera_yaw_pitch_target = final_yaw_pitch;

  if (editor.editor_cvar.cvar_camera_smooth.as_bool()) {
    tc.position = math::smooth_damp(
      tc.position,
      final_position,
      self.translation_velocity,
      self.translation_dampening,
      1000.0f,
      dt
    );
    self.camera_yaw_pitch = math::smooth_damp(
      self.camera_yaw_pitch,
      final_yaw_pitch,
      self.rotation_velocity,
      self.rotation_dampening,
      1000.0f,
      dt
    );
  } else {
    tc.position = final_position;
    self.camera_yaw_pitch = final_yaw_pitch;
    self.translation_velocity = glm::vec3(0.0f);
    self.rotation_velocity = glm::vec2(0.0f);
  }

  tc.rotation = glm::quat(glm::vec3(self.camera_yaw_pitch.y, self.camera_yaw_pitch.x, 0.0f));
  cam.zoom = static_cast<float>(editor.editor_cvar.cvar_camera_zoom.get());
}

auto ViewportPanel::set_context(this ViewportPanel& self, const std::shared_ptr<EditorScene>& scene) -> void {
  OX_CHECK_NULL(scene);

  self.editor_scene = scene;

  self.set_name(fmt::format("Viewport:{}", scene->get_scene()->scene_name));

  if (!scene->is_playing()) {
    self.editor_camera = self.editor_scene->get_scene()->create_entity("editor_camera", false);
    self.editor_camera.add<CameraComponent>().add<Hidden>();

    self.camera_position_target = glm::vec3(0.0f);
    self.camera_yaw_pitch_target = glm::vec2(0.0f);
    self.camera_yaw_pitch = glm::vec2(0.0f);
    self.translation_velocity = glm::vec3(0.0f);
    self.rotation_velocity = glm::vec2(0.0f);
  }

  auto& event_system = App::get_event_system();
  std::ignore = event_system.emit<Editor::ViewportSceneLoadEvent>(Editor::ViewportSceneLoadEvent{});
}

auto ViewportPanel::drag_drop(this const ViewportPanel& self) -> void {
  if (ImGui::BeginDragDropTarget()) {
    if (const ImGuiPayload* imgui_payload = ImGui::AcceptDragDropPayload(PayloadData::DRAG_DROP_SOURCE)) {
      const auto* payload = PayloadData::from_payload(imgui_payload);
      const auto path = payload->get_path();
      if (path.extension() == ".gltf" || path.extension() == ".glb") {
        auto& job_man = App::get_job_manager();
        job_man.push_job_name("ViewportPanel_ImportModel");
        job_man.submit(Job::create([path, scene = self.editor_scene->get_scene()]() {
          auto asset = import_asset(App::mod<AssetManager>(), path);
          if (!asset) {
            return;
          }

          App::defer_to_next_frame([scene, asset]() { scene->create_model_entity_async(asset); });
        }));
        job_man.pop_job_name();
      } else if (path.extension() == ".oxparticle") {
        if (const auto asset = import_asset(App::mod<AssetManager>(), path)) {
          auto& editor = App::mod<Editor>();
          const auto entity = edit_scene(
            editor,
            *self.editor_scene->get_scene(),
            "create entity",
            [&](EditTransaction& tx) { return create_entity_from_asset(tx, asset, flecs::entity::null()); }
          );
          if (entity) {
            editor.get_context().reset(EditorContext::Type::Entity, nullopt, entity.value());
          }
        }
      }
    }

    ImGui::EndDragDropTarget();
  }
}

auto ViewportPanel::draw_stats_overlay(this const ViewportPanel& self, bool draw) -> void {
  if (!self.performance_overlay_visible || !self.editor_scene)
    return;
  auto work_pos = ImVec2(self.viewport_position.x, self.viewport_position.y);
  auto work_size = ImVec2(self.viewport_size.x, self.viewport_size.y);
  const auto padding = UI::scale(ImVec2(15.0f, 55.0f));

  // a child of the viewport, so it stays below popups and other windows and casts no shadow
  const auto cursor = ImGui::GetCursorPos();
  const auto position = ImVec2(work_pos.x + work_size.x - padding.x, work_pos.y + padding.y);
  ImGui::SetNextWindowPos(position, ImGuiCond_Always, ImVec2(1.0f, 0.0f));
  ImGui::SetNextWindowBgAlpha(0.35f);
  ImGui::PushStyleColor(ImGuiCol_ChildBg, ImGui::GetStyleColorVec4(ImGuiCol_WindowBg));
  ImGui::PushStyleVar(ImGuiStyleVar_ChildRounding, UI::scale(2.0f));
  constexpr auto child_flags = ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_AutoResizeX |
                               ImGuiChildFlags_AutoResizeY;
  constexpr auto window_flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoSavedSettings |
                                ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoMove;
  if (ImGui::BeginChild("##StatsOverlay", {}, child_flags, window_flags)) {
    ImGui::Text("%.1f FPS (%.1f ms)", ImGui::GetIO().Framerate, 1000.0f / ImGui::GetIO().Framerate);
    if (draw) {
      ImGui::Text("Scripts in scene: %zu", self.editor_scene->get_scene()->get_scripts().size());
      const auto transform_entities_count = self.editor_scene->get_scene()->world.count<TransformComponent>();
      ImGui::Text("Entities with transforms: %d", transform_entities_count);
      const auto mesh_entities_count = self.editor_scene->get_scene()->world.count<MeshComponent>();
      ImGui::Text("Entities with mesh: %d", mesh_entities_count);
      const auto light_entities_count = self.editor_scene->get_scene()->world.count<LightComponent>();
      ImGui::Text("Entities with light: %d", light_entities_count);
      const auto sprite_entities_count = self.editor_scene->get_scene()->world.count<SpriteComponent>();
      ImGui::Text("Entities with sprite: %d", sprite_entities_count);
      const auto particle_emitter_count = self.editor_scene->get_scene()->world.count<ParticleSystemComponent>();
      ImGui::Text("Particle emitters: %d", particle_emitter_count);
      const auto rigidbody_entities_count = self.editor_scene->get_scene()->world.count<RigidBodyComponent>();
      ImGui::Text("Entities with rigidbody: %d", rigidbody_entities_count);
      const auto audio_entities_count = self.editor_scene->get_scene()->world.count<AudioSourceComponent>();
      ImGui::Text("Entities with audio: %d", audio_entities_count);

      if (const auto* renderer_instance = self.editor_scene->get_scene()->get_renderer_instance()) {
        const auto& stats = renderer_instance->program_stats;
        ImGui::Text("Frame programs: %u cached", stats.cached_count);
        ImGui::Text("Compiles: %u (last %.1f ms)", stats.compile_count, stats.last_compile_ms);
        if (stats.recompile_count > 0) {
          ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.3f, 1.0f), "Evicted recompiles: %u", stats.recompile_count);
        }

        if (ImGui::SmallButton("Dump frame IR")) {
          dump_frame_ir(*renderer_instance);
        }
      }
    }
  }
  ImGui::EndChild();
  ImGui::PopStyleVar();
  ImGui::PopStyleColor();
  ImGui::SetCursorPos(cursor);
}

auto ViewportPanel::draw_settings_panel(this ViewportPanel& self) -> void {
  ZoneScoped;

  const auto& style = ImGui::GetStyle();
  const auto button_size = ImVec2(ImGui::GetFrameHeight(), ImGui::GetFrameHeight());

  auto& filter = self.settings_filter;
  ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - (button_size.x + style.ItemSpacing.x) * 4.0f);
  if (ImGui::IsWindowAppearing())
    ImGui::SetKeyboardFocusHere();
  if (
    ImGui::InputTextWithHint(
      "###settings_search",
      ICON_MDI_MAGNIFY " Search settings...",
      filter.InputBuf,
      IM_ARRAYSIZE(filter.InputBuf)
    )
  )
    filter.Build();
  const auto searching = filter.IsActive();

  i32 open_action = -1;
  ImGui::SameLine();
  ImGui::BeginDisabled(searching);
  if (UI::button(ICON_MDI_UNFOLD_MORE_HORIZONTAL "###expand_all", button_size, "Expand all sections"))
    open_action = 1;
  ImGui::SameLine();
  if (UI::button(ICON_MDI_UNFOLD_LESS_HORIZONTAL "###collapse_all", button_size, "Collapse all sections"))
    open_action = 0;
  ImGui::EndDisabled();

  ImGui::SameLine();
  if (UI::toggle_button(ICON_MDI_TUNE_VARIANT "###show_advanced", self.show_advanced_settings, button_size))
    self.show_advanced_settings = !self.show_advanced_settings;
  UI::tooltip_hover(self.show_advanced_settings ? "Hide advanced settings" : "Show advanced settings");

  ImGui::SameLine();
  if (UI::button(ICON_MDI_RESTORE "###reset_menu", button_size, "Reset settings to defaults"))
    ImGui::OpenPopup("settings_reset_menu");
  if (ImGui::BeginPopup("settings_reset_menu")) {
    auto reset_ui = SettingsUI{.filter = filter, .reset_only = true};
    ImGui::TextDisabled("Reset to defaults");
    ImGui::Separator();
    const auto reset_render = ImGui::MenuItem("Scene Render Settings", nullptr, false, self.editor_scene->is_valid());
    UI::tooltip_hover("Everything in the Render tab, saved with the scene");
    const auto reset_device = ImGui::MenuItem("Device Settings");
    UI::tooltip_hover("VSync and mesh shaders, saved globally");
    const auto reset_viewport = ImGui::MenuItem("Viewport & Camera");
    UI::tooltip_hover("Editor viewport and camera preferences");
    ImGui::Separator();
    const auto reset_all = ImGui::MenuItem("Everything");
    if (reset_render || reset_all)
      self.draw_render_settings(reset_ui);
    if (reset_device || reset_all)
      self.draw_device_settings(reset_ui);
    if (reset_viewport || reset_all)
      self.draw_viewport_settings(reset_ui);
    ImGui::EndPopup();
  }

  auto modified_color = style.Colors[ImGuiCol_CheckMark];
  modified_color.w = 0.15f;
  auto ui = SettingsUI{
    .filter = filter,
    .open_action = open_action,
    .show_advanced = self.show_advanced_settings,
    .modified_color = ImGui::GetColorU32(modified_color),
    .accent_color = style.Colors[ImGuiCol_CheckMark],
  };

  ImGui::Spacing();

  if (searching) {
    // search results get their own open state so they don't disturb the tabs'
    ImGui::PushID("search");
    self.draw_render_settings(ui);
    self.draw_device_settings(ui);
    self.draw_viewport_settings(ui);
    ImGui::PopID();
    if (ui.shown_sections == 0)
      ImGui::TextDisabled("No settings match \"%s\"", filter.InputBuf);
  } else if (ImGui::BeginTabBar("settings_tabs")) {
    if (ImGui::BeginTabItem("Render")) {
      self.draw_render_settings(ui);
      ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Device")) {
      self.draw_device_settings(ui);
      ImGui::EndTabItem();
    }
    if (ImGui::BeginTabItem("Viewport")) {
      self.draw_viewport_settings(ui);
      ImGui::EndTabItem();
    }
    ImGui::EndTabBar();
  }
}

auto ViewportPanel::draw_render_settings(this ViewportPanel& self, SettingsUI& ui) -> void {
  ZoneScoped;

  memory::ScopedStack stack;

  if (!self.editor_scene->is_valid()) {
    if (!ui.reset_only && !ui.filter.IsActive())
      ImGui::TextDisabled("Open a scene to edit its render settings");
    return;
  }

  auto& render_context = App::get_rendercontext();
  auto& cvar_sys = self.editor_scene->get_scene()->renderer_cvar;

  const auto upscaling_active = cvar_sys.cvar_upscaler_backend.get() != 0;
  const auto rtao_active = render_context.use_ray_tracing() && cvar_sys.cvar_rtao_enable.as_bool();

  const c8* ray_tracing_reason = nullptr;
  if (!render_context.use_ray_tracing())
    ray_tracing_reason = render_context.features & RenderContext::Feature::RayTracing
                           ? "Ray tracing is turned off (rr.ray_tracing)"
                           : "This device does not support ray queries";
  auto* ddgi_reason = ray_tracing_reason;
  if (!ddgi_reason && !render_context.use_ray_tracing_pipeline())
    ddgi_reason = "This device does not support ray tracing pipelines";

  ui.section(
    {.name = "Debug",
     .toggle = &cvar_sys.cvar_enable_debug_renderer,
     .toggle_tooltip = "Draw debug shapes and visualizations"},
    [&] {
      ui.checkbox("Bounding Boxes", cvar_sys.cvar_draw_bounding_boxes);
      ui.checkbox("Camera Frustum", cvar_sys.cvar_draw_camera_frustum);
      const c8* debug_views[] = {
        "None",
        "Triangles",
        "Meshlets",
        "Overdraw",
        "Materials",
        "Mesh Instances",
        "Mesh Lods",
        "Albedo",
        "Normal",
        "Emissive",
        "Metallic",
        "Roughness",
        "Baked Occlusion",
        "GTAO",
        "Geometric Normal",
        "Virtual Shadowmaps",
        "Virtual Shadowmaps (Point/Spot)",
        "DDGI Probes",
        "SSSR Reflection",
        "SSSR Confidence",
        "SSSR Variance",
        "SSSR Sample Count",
        "Transparency Coverage",
        "Refractors",
        "Refractor Depth",
        "Reactive Mask"
      };
      ui.combo("Visualization", cvar_sys.cvar_debug_view, debug_views);
    }
  );

  ui.section(
    {.name = "Physics Debug",
     .toggle = &cvar_sys.cvar_enable_physics_debug_renderer,
     .toggle_tooltip = "Draw Jolt physics debug info, needs the Debug section enabled"},
    [&] {
      auto& physics_debug = App::mod<Physics>().debug_renderer->settings;
      auto& bodies = physics_debug.bodies;
      const auto defaults = PhysicsDebugSettings{};
      const auto& body_defaults = defaults.bodies;

      ui.checkbox(
        "Depth Tested",
        &physics_debug.depth_tested,
        defaults.depth_tested,
        "Hide what is behind scene geometry instead of drawing it dimmed"
      );
      ui.checkbox("Shapes", &bodies.mDrawShape, body_defaults.mDrawShape);
      ui.checkbox("Wireframe", &bodies.mDrawShapeWireframe, body_defaults.mDrawShapeWireframe);
      const c8* shape_colors[] = {"Instance", "Shape Type", "Motion Type", "Sleep State", "Island", "Material"};
      ui.combo("Shape Color", &bodies.mDrawShapeColor, body_defaults.mDrawShapeColor, shape_colors);
      ui.checkbox("Bounding Boxes", &bodies.mDrawBoundingBox, body_defaults.mDrawBoundingBox);
      ui.checkbox("Center Of Mass", &bodies.mDrawCenterOfMassTransform, body_defaults.mDrawCenterOfMassTransform);
      ui.checkbox("World Transform", &bodies.mDrawWorldTransform, body_defaults.mDrawWorldTransform);
      ui.checkbox("Velocity", &bodies.mDrawVelocity, body_defaults.mDrawVelocity);
      ui.checkbox("Mass And Inertia", &bodies.mDrawMassAndInertia, body_defaults.mDrawMassAndInertia);
      ui.checkbox("Sleep Stats", &bodies.mDrawSleepStats, body_defaults.mDrawSleepStats);
      ui.checkbox("Constraints", &physics_debug.constraints, defaults.constraints);
      ui.checkbox("Constraint Limits", &physics_debug.constraint_limits, defaults.constraint_limits);
      ui.checkbox(
        "Constraint Frames",
        &physics_debug.constraint_reference_frames,
        defaults.constraint_reference_frames
      );
      ui.checkbox(
        "Contact Points",
        &physics_debug.contact_points,
        defaults.contact_points,
        "Drawn while the simulation steps"
      );
      ui.checkbox(
        "Contact Manifolds",
        &physics_debug.contact_manifolds,
        defaults.contact_manifolds,
        "Drawn while the simulation steps"
      );
      ui.checkbox(
        "Submerged Volumes",
        &physics_debug.submerged_volumes,
        defaults.submerged_volumes,
        "Buoyancy volumes, drawn while the simulation steps"
      );
      ui.checkbox(
        "Linear Cast CCD",
        &physics_debug.motion_quality_linear_cast,
        defaults.motion_quality_linear_cast,
        "Bodies using the linear cast motion quality, drawn while the simulation steps"
      );

      ui.begin_advanced();
      ui.checkbox(
        "Contact Reduction",
        &physics_debug.contact_point_reduction,
        defaults.contact_point_reduction,
        "Drawn while the simulation steps"
      );
      ui.checkbox(
        "Contact Supporting Faces",
        &physics_debug.supporting_faces,
        defaults.supporting_faces,
        "Drawn while the simulation steps"
      );
      ui.checkbox("Support Function", &bodies.mDrawGetSupportFunction, body_defaults.mDrawGetSupportFunction);
      ui.checkbox("Support Direction", &bodies.mDrawSupportDirection, body_defaults.mDrawSupportDirection);
      ui.checkbox("Supporting Face", &bodies.mDrawGetSupportingFace, body_defaults.mDrawGetSupportingFace);
      ui.checkbox("Mesh Triangle Groups", &physics_debug.mesh_triangle_groups, defaults.mesh_triangle_groups);
      ui.checkbox("Mesh Triangle Outlines", &physics_debug.mesh_triangle_outlines, defaults.mesh_triangle_outlines);
      ui.checkbox(
        "Height Field Outlines",
        &physics_debug.height_field_triangle_outlines,
        defaults.height_field_triangle_outlines
      );
      ui.checkbox("Convex Hull Outlines", &physics_debug.convex_hull_face_outlines, defaults.convex_hull_face_outlines);
      ui.checkbox("Soft Body Vertices", &bodies.mDrawSoftBodyVertices, body_defaults.mDrawSoftBodyVertices);
      ui.checkbox(
        "Soft Body Velocities",
        &bodies.mDrawSoftBodyVertexVelocities,
        body_defaults.mDrawSoftBodyVertexVelocities
      );
      ui.checkbox("Soft Body Edges", &bodies.mDrawSoftBodyEdgeConstraints, body_defaults.mDrawSoftBodyEdgeConstraints);
      ui.checkbox("Soft Body Bends", &bodies.mDrawSoftBodyBendConstraints, body_defaults.mDrawSoftBodyBendConstraints);
      ui.checkbox(
        "Soft Body Volumes",
        &bodies.mDrawSoftBodyVolumeConstraints,
        body_defaults.mDrawSoftBodyVolumeConstraints
      );
      ui.checkbox("Soft Body Skin", &bodies.mDrawSoftBodySkinConstraints, body_defaults.mDrawSoftBodySkinConstraints);
      ui.checkbox("Soft Body LRA", &bodies.mDrawSoftBodyLRAConstraints, body_defaults.mDrawSoftBodyLRAConstraints);
      ui.checkbox("Soft Body Rods", &bodies.mDrawSoftBodyRods, body_defaults.mDrawSoftBodyRods);
      ui.checkbox("Soft Body Rod States", &bodies.mDrawSoftBodyRodStates, body_defaults.mDrawSoftBodyRodStates);
      ui.checkbox(
        "Soft Body Rod Bend Twist",
        &bodies.mDrawSoftBodyRodBendTwistConstraints,
        body_defaults.mDrawSoftBodyRodBendTwistConstraints
      );
      ui.checkbox(
        "Soft Body Predicted Bounds",
        &bodies.mDrawSoftBodyPredictedBounds,
        body_defaults.mDrawSoftBodyPredictedBounds
      );
      const c8* soft_body_colors[] = {"Constraint Type", "Constraint Group", "Constraint Order"};
      ui.combo(
        "Soft Body Constraint Color",
        &bodies.mDrawSoftBodyConstraintColor,
        body_defaults.mDrawSoftBodyConstraintColor,
        soft_body_colors
      );
      ui.end_advanced();
    }
  );

  ui.section({.name = "Culling"}, [&] {
    ui.begin_advanced();
    ui.checkbox("Frustum", cvar_sys.cvar_culling_frustum);
    ui.checkbox("Occlusion", cvar_sys.cvar_culling_occlusion);
    ui.checkbox("Triangle", cvar_sys.cvar_culling_triangle);
    ui.checkbox(
      "Freeze Frustum",
      cvar_sys.cvar_freeze_culling_frustum,
      "Keep culling against the current view so you can move away and inspect the result"
    );
    ui.end_advanced();
  });

  ui.section({.name = "Bloom", .toggle = &cvar_sys.cvar_bloom_enable}, [&] {
    ui.drag("Threshold", cvar_sys.cvar_bloom_threshold, 0.0f, 100.0f);
    ui.drag("Soft Threshold", cvar_sys.cvar_bloom_soft_threshold, 0.0f, 1.0f);
    ui.drag("Radius", cvar_sys.cvar_bloom_radius, 0.0f, 1.0f);
    ui.drag("Intensity", cvar_sys.cvar_bloom_intensity, 0.0f, 1.0f);
    ui.begin_advanced();
    ui.drag("Clamp", cvar_sys.cvar_bloom_clamp, 1.0f, 64.0f);
    ui.end_advanced();
  });

  ui.section({.name = "Upscaling & AA"}, [&] {
    const c8* backends[] = {"None", "FSR 3.1.5"};
    ui.combo("Upscaler", cvar_sys.cvar_upscaler_backend, backends);

    ui.begin_disabled(!upscaling_active);
    const c8* quality_modes[] = {
      "Native AA (1.0x)",
      "Quality (1.5x)",
      "Balanced (1.7x)",
      "Performance (2.0x)",
      "Ultra Performance (3.0x)",
    };
    ui.combo("Quality", cvar_sys.cvar_upscaler_quality, quality_modes);

    const auto display_size = glm::uvec2(
      static_cast<u32>(std::max(self.scaled_render_size.x, 0.0f)),
      static_cast<u32>(std::max(self.scaled_render_size.y, 0.0f))
    );
    const auto quality = static_cast<UpscalerQuality>(
      std::clamp(cvar_sys.cvar_upscaler_quality.get(), 0, static_cast<i32>(UpscalerQuality::Count) - 1)
    );
    const auto render_size = upscaler_render_extent(display_size, quality);
    ui.info(
      "Resolution",
      stack.format_char("{}x{} -> {}x{}", render_size.x, render_size.y, display_size.x, display_size.y),
      "Internal render resolution and the output resolution it is upscaled to"
    );
    ui.drag("Sharpness", cvar_sys.cvar_upscaler_sharpness, 0.0f, 1.0f);
    ui.end_disabled();

    ui.begin_disabled(upscaling_active);
    ui.checkbox(
      "FXAA",
      cvar_sys.cvar_fxaa_enable,
      upscaling_active ? "The upscaler already resolves aliasing, so FXAA is skipped while it is active"
                       : "Post-process anti-aliasing, used when no upscaler is active"
    );
    ui.end_disabled();

    ui.begin_advanced();
    ui.begin_disabled(!upscaling_active);
    const c8* debug_views[] = {
      "Off",
      "Dilated Motion Vectors",
      "Disocclusion",
      "Reactive",
      "Shading Change",
      "Accumulation",
      "Luma Instability",
      "Dilated Depth",
    };
    ui.combo("Debug View", cvar_sys.cvar_upscaler_debug_view, debug_views);
    ui.checkbox("Hold Jitter At Zero", cvar_sys.cvar_upscaler_disable_jitter);
    ui.end_disabled();
    ui.end_advanced();
  });

  ui.section(
    {.name = "GTAO",
     .toggle = &cvar_sys.cvar_vbgtao_enable,
     .toggle_tooltip = "Screen space ambient occlusion",
     .locked_reason = rtao_active ? "RTAO is enabled and replaces GTAO" : nullptr},
    [&] {
      const c8* quality_levels[] = {"Low", "Medium", "High", "Ultra"};
      ui.combo("Quality", cvar_sys.cvar_vbgtao_quality_level, quality_levels);
      ui.drag("Radius", cvar_sys.cvar_vbgtao_radius, 0.1f, 5.0f);
      ui.drag("Thickness", cvar_sys.cvar_vbgtao_thickness, 0.0f, 5.0f);
      ui.drag("Final Power", cvar_sys.cvar_vbgtao_final_power, 0.0f, 10.0f);
    }
  );

  ui.section(
    {.name = "RTAO",
     .toggle = &cvar_sys.cvar_rtao_enable,
     .toggle_tooltip = "Trace occlusion rays against the scene TLAS instead of running GTAO",
     .locked_reason = ray_tracing_reason,
     .unsupported = ray_tracing_reason != nullptr,
     .tag = "Experimental",
     .tag_tooltip = "Testing only, not ready for regular use"},
    [&] {
      ui.drag("Ray Count", cvar_sys.cvar_rtao_ray_count, 1, 32);
      ui.drag("Radius", cvar_sys.cvar_rtao_radius, 0.05f, 20.0f);
      ui.drag("Power", cvar_sys.cvar_rtao_power, 0.0f, 10.0f);
    }
  );

  ui.section(
    {.name = "Stochastic Screen-Space Reflections",
     .toggle = &cvar_sys.cvar_sssr_enable,
     .toggle_tooltip = "Stochastic screen space reflections replace the indirect specular where they hit",
     .tag = "Experimental",
     .tag_tooltip = "Testing only, not ready for regular use"},
    [&] {
      ui.drag(
        "Roughness Threshold",
        cvar_sys.cvar_sssr_roughness_threshold,
        0.0f,
        1.0f,
        "GGX alpha above which pixels get no reflection ray"
      );
      ui.drag(
        "Depth Thickness",
        cvar_sys.cvar_sssr_depth_thickness,
        0.0f,
        1.0f,
        "Depth thickness used to validate hits"
      );
      ui.drag("Max Traversal Intersections", cvar_sys.cvar_sssr_max_traversal_intersections, 1, 512);
      ui.drag("Min Traversal Occupancy", cvar_sys.cvar_sssr_min_traversal_occupancy, 0, 32);
      ui.drag("Most Detailed Mip", cvar_sys.cvar_sssr_most_detailed_mip, 0, 6);
      ui.drag("Samples Per Quad", cvar_sys.cvar_sssr_samples_per_quad, 1, 4, "Valid values are 1, 2 and 4");
      ui.checkbox("Temporal Variance Guided", cvar_sys.cvar_sssr_temporal_variance_guided);
      ui.drag("Variance Threshold", cvar_sys.cvar_sssr_variance_threshold, 0.0f, 1.0f);
      ui.drag("Temporal Stability", cvar_sys.cvar_sssr_temporal_stability, 0.0f, 1.0f);
    }
  );

  ui.section(
    {.name = "DDGI",
     .toggle = &cvar_sys.cvar_ddgi_enable,
     .toggle_tooltip = "Light probe volumes gather indirect diffuse by tracing the scene TLAS",
     .locked_reason = ddgi_reason,
     .unsupported = ddgi_reason != nullptr},
    [&] {
      ui.drag(
        "Rays Per Probe",
        cvar_sys.cvar_ddgi_rays_per_probe,
        8,
        512,
        "More rays converge faster and flicker less, at a linear cost"
      );
      ui.drag(
        "Max Ray Distance",
        cvar_sys.cvar_ddgi_max_ray_distance,
        1.0f,
        500.0f,
        "World space length of a cascade 0 probe ray, doubled per cascade"
      );
      ui.drag(
        "Hysteresis",
        cvar_sys.cvar_ddgi_hysteresis,
        0.0f,
        0.99f,
        "How much of a probe's history survives each update"
      );
      ui.drag("Intensity", cvar_sys.cvar_ddgi_intensity, 0.0f, 10.0f);

      ui.begin_advanced();
      ui.drag(
        "Max Ray Radiance",
        cvar_sys.cvar_ddgi_max_ray_radiance,
        0.1f,
        100.0f,
        "Luminance cap per probe ray. Lower it to stop a bright emitter from making probes flicker"
      );
      ui.drag(
        "Max Update Interval",
        cvar_sys.cvar_ddgi_update_max_interval,
        1,
        64,
        "Most frames a probe may go without being retraced. 1 retraces every probe every frame"
      );
      ui.drag(
        "Full Rate Distance",
        cvar_sys.cvar_ddgi_update_full_rate_distance,
        1.0f,
        200.0f,
        "Probes within this distance of the camera retrace every frame"
      );
      ui.checkbox(
        "Distance Culling",
        cvar_sys.cvar_ddgi_distance_culling,
        "Trace mesh-distant probes only for staggered rechecks and reuse cached probe radiance for far ray hits"
      );
      ui.checkbox(
        "Probe Relocation",
        cvar_sys.cvar_ddgi_probe_relocation,
        "Move probes out of geometry they are buried in, and drop the ones that stay stuck"
      );
      ui.drag(
        "Min Frontface Distance",
        cvar_sys.cvar_ddgi_min_frontface_distance,
        0.0f,
        5.0f,
        "How far relocation keeps a probe off a surface, in world units"
      );
      ui.drag(
        "Shadow Bias",
        cvar_sys.cvar_ddgi_shadow_ray_offset,
        0.0f,
        1.0f,
        "Offsets a probe ray hit for ray-traced and virtual-shadow-map visibility tests, in world units"
      );
      ui.drag(
        "Normal Bias",
        cvar_sys.cvar_ddgi_normal_bias,
        0.0f,
        1.0f,
        "Offsets the probe lookup along the surface normal, in probe spacings"
      );
      ui.drag(
        "View Bias",
        cvar_sys.cvar_ddgi_view_bias,
        0.0f,
        1.0f,
        "Offsets the probe lookup toward the camera, in probe spacings"
      );
      ui.drag(
        "Max Brightness Step",
        cvar_sys.cvar_ddgi_max_brightness_step,
        0.0f,
        2.0f,
        "How far a probe may brighten in one update before the step is quartered, tames emissive flicker"
      );
      ui.drag(
        "Debug Probe Radius",
        cvar_sys.cvar_ddgi_probe_debug_radius,
        0.01f,
        2.0f,
        "Size of the spheres drawn by the DDGI Probes debug view"
      );
      ui.end_advanced();
    }
  );

  ui.section({.name = "Contact Shadows", .toggle = &cvar_sys.cvar_contact_shadows_enabled}, [&] {
    ui.drag(
      "Max steps",
      cvar_sys.cvar_contact_shadows_steps,
      1,
      static_cast<i32>(GPU::CONTACT_SHADOW_MAX_STEPS),
      "Maximum distance in render pixels to search toward each light with Contact Shadows"
    );
    ui.drag(
      "Thickness",
      cvar_sys.cvar_contact_shadows_thickness,
      0.0f,
      5.0f,
      "Assumed depth of a caster in world units"
    );
    ui.drag("Length", cvar_sys.cvar_contact_shadows_length, 0.0f, 5.0f, "Maximum shadow ray length in world units");
  });
}

auto ViewportPanel::draw_device_settings(this ViewportPanel&, SettingsUI& ui) -> void {
  ZoneScoped;

  memory::ScopedStack stack;

  auto& render_context = App::get_rendercontext();
  auto& context_cvar = render_context.context_cvar;
  auto& window = App::get_window();

  ui.section({.name = "Device"}, [&] {
    ui.info("GPU", render_context.device_name, render_context.device_name.c_str());
    ui.info(
      "Swapchain",
      stack.format_char(
        "{}x{}",
        render_context.swapchain_info().extent.width,
        render_context.swapchain_info().extent.height
      )
    );
    ui.info(
      "Window",
      stack.format_char(
        "{}x{} @ {:.0f} Hz",
        window.get_logical_width(),
        window.get_logical_height(),
        window.get_refresh_rate()
      )
    );
    ui.info("DPI Scale", stack.format_char("{:.2f}x", window.get_dpi_scale()));
  });

  ui.section({.name = "Pipeline"}, [&] {
    ui.checkbox("VSync", context_cvar.cvar_vsync);
    const auto has_mesh_shaders = render_context.features & RenderContext::Feature::MeshShaders;
    ui.begin_disabled(!has_mesh_shaders);
    ui.checkbox(
      "Mesh Shaders",
      context_cvar.cvar_mesh_shaders,
      has_mesh_shaders ? "Draw geometry with the mesh shader pipeline instead of the compute one"
                       : "This device does not support VK_EXT_mesh_shader"
    );
    ui.end_disabled();
  });
}

auto ViewportPanel::draw_viewport_settings(this ViewportPanel& self, SettingsUI& ui) -> void {
  ZoneScoped;

  memory::ScopedStack stack;

  auto& editor_cvar = App::mod<Editor>().editor_cvar;

  ui.section({.name = "Viewport"}, [&] {
    ui.info(
      "Resolution",
      stack
        .format_char("{}x{}", static_cast<u32>(self.scaled_render_size.x), static_cast<u32>(self.scaled_render_size.y))
    );
    const auto match_density = editor_cvar.cvar_scale_viewport_size_with_content_scale.as_bool();
    ui.checkbox(
      "Match Pixel Density",
      editor_cvar.cvar_scale_viewport_size_with_content_scale,
      "Scale the render resolution by the display's pixel density"
    );
    const c8* scale_amounts[] = {"1x", "2x", "4x", "8x"};
    ui.begin_disabled(match_density);
    ui.combo(
      "Render Scale",
      editor_cvar.cvar_viewport_scale_amount,
      scale_amounts,
      match_density ? "The pixel density sets the scale while \"Match Pixel Density\" is on"
                    : "Multiplies the viewport size to get the render resolution"
    );
    ui.end_disabled();

    const c8* aspect_ratios[] = {"Auto", "16:9", "16:10", "3:2", "4:3", "21:9", "32:9", "9:16"};
    auto aspect_ratio = static_cast<i32>(self.viewport_aspect_ratio);
    ui.combo("Aspect Ratio", &aspect_ratio, static_cast<i32>(AspectRatio::Auto), aspect_ratios);
    self.viewport_aspect_ratio = static_cast<AspectRatio>(aspect_ratio);
  });

  ui.section({.name = "Camera"}, [&] {
    ui.drag("Sensitivity", editor_cvar.cvar_camera_sens, 0.01f, 20.0f);
    ui.drag("Movement Speed", editor_cvar.cvar_camera_speed, 0.1f, 100.0f);
    ui.checkbox("Smoothing", editor_cvar.cvar_camera_smooth);
    ui.drag("Zoom", editor_cvar.cvar_camera_zoom, 1, 100);
  });
}

auto ViewportPanel::draw_gizmo_settings_panel(this ViewportPanel& self) -> void {
  auto& editor_cvar = App::mod<Editor>().editor_cvar;

  if (UI::begin_properties(UI::default_properties_flags, true, 0.3f)) {
    UI::property("Draw grid", editor_cvar.cvar_draw_grid.get_ptr_bool());
    UI::property<f32>("Grid distance", editor_cvar.cvar_draw_grid_distance.get_ptr(), 10.f, 10000.0f);

    UI::property("Draw Component Gizmos", &self.draw_component_gizmos);
    UI::property("Component Gizmos Size", &self.gizmo_icon_size);
    UI::property("Entity Highlighting", &self.draw_entity_highlighting);
    UI::end_properties();
  }
}

auto ViewportPanel::draw_snap_settings_panel(this ViewportPanel& self) -> void {
  if (UI::begin_properties(UI::default_properties_flags, true, 0.3f)) {
    UI::property("Use Snap", &self.use_snap);
    UI::property<f32>("Snap Step", &self.snap_amount, 0.5f, 100.0f, nullptr, 0.5f, "%.1f");
    UI::property<f32>("Rotate Snap Step", &self.rotate_snap_amount, 45.f, 360.0f, nullptr, 0.5f, "%.1f");
    UI::property<f32>(
      "Vertex Snap Radius",
      &self.vertex_snap.radius,
      1.0f,
      200.0f,
      "Hold V while moving to drag the selection by its vertex nearest the cursor. It snaps onto the nearest mesh "
      "or sprite vertex within this many pixels.",
      1.0f,
      "%.0f px"
    );
    UI::end_properties();
  }
}

auto ViewportPanel::draw_terrain_brush_settings_panel(this ViewportPanel& self) -> void {
  auto& brush = self.terrain_brush;
  auto* scene = self.editor_scene ? self.editor_scene->get_scene().get() : nullptr;
  const auto* terrain = scene ? scene->terrain.get() : nullptr;

  if (UI::begin_properties(UI::default_properties_flags, true, 0.3f)) {
    UI::property("Enabled", &self.terrain_brush_enabled);

    const char* modes[] = {"Raise", "Smooth", "Flatten", "Noise", "Paint Layer"};
    UI::property("Mode", reinterpret_cast<int*>(&brush.mode), modes, 5);

    UI::property<f32>("Radius", &brush.radius_world, 0.5f, 4096.0f, "Brush footprint in world units.", 0.5f, "%.1f m");

    const auto displaces = brush.mode == GPU::TerrainBrushMode::Raise || brush.mode == GPU::TerrainBrushMode::Noise;
    if (displaces) {
      UI::property<f32>(
        "Rate",
        &brush.height_rate,
        0.05f,
        64.0f,
        "How far the surface moves per second of stroke, in world units.",
        0.05f,
        "%.2f m/s"
      );
    } else {
      UI::property<f32>(
        "Rate",
        &brush.blend_rate,
        0.05f,
        16.0f,
        "How fast the stroke converges on its target, per second.",
        0.05f,
        "%.2f /s"
      );
    }

    UI::property<
      f32>("Falloff", &brush.falloff, 1.0f, 8.0f, "Higher values tighten the brush toward its center.", 0.02f, "%.2f");

    if (brush.mode == GPU::TerrainBrushMode::Flatten) {
      const auto min_height = terrain ? terrain->base_height() : 0.0f;
      const auto max_height = terrain ? min_height + terrain->height_scale() : 1.0f;
      UI::property<f32>(
        "Target Height",
        &brush.flatten_height_world,
        min_height,
        max_height,
        "World-space height the stroke flattens toward.",
        0.25f,
        "%.2f m"
      );
    }

    if (brush.mode == GPU::TerrainBrushMode::PaintLayer) {
      const char* layers[] = {"Grass", "Rock", "Drainage", "Snow"};
      UI::property("Layer", reinterpret_cast<int*>(&brush.layer), layers, 4);
    }

    UI::end_properties();
  }

  ImGui::TextWrapped("Left click to paint, hold Shift to invert a Raise stroke.");

  ImGui::BeginDisabled(terrain == nullptr);
  if (ImGui::Button("Reset Sculpt & Paint")) {
    scene->clear_terrain_edits();
  }
  ImGui::EndDisabled();
  UI::tooltip_hover("Discards every brush stroke and rebuilds the terrain from its parameters alone.");
}

auto ViewportPanel::update_terrain_brush(this ViewportPanel& self, glm::vec2 viewport_uv) -> void {
  ZoneScoped;

  auto* scene = self.editor_scene ? self.editor_scene->get_scene().get() : nullptr;
  if (scene == nullptr || scene->terrain == nullptr) {
    return;
  }

  // The tunables live on the panel; only the per-frame cursor state is filled in here.
  auto& brush = scene->terrain->brush;
  brush = self.terrain_brush;
  brush.active = false;
  brush.painting = false;

  if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
    self.terrain_stroke_active = false;
  }

  const auto tool_ready = self.terrain_brush_enabled && !self.editor_scene->is_playing() &&
                          self.editor_camera.is_alive() && self.editor_camera.has<CameraComponent>();
  if (!tool_ready) {
    self.terrain_stroke_active = false;
    return;
  }

  // Dragging on the viewport hands ImGui an active id, which flips `IsWindowHovered` off and
  // `IsAnyItemActive` on for every frame after the click. So the hover gate only decides whether a
  // stroke may *begin*; once begun it runs until the button comes back up.
  const auto can_begin = self.is_viewport_hovered && !self.is_ui_capturing_mouse && !self.is_menubar_hovered &&
                         !ImGuizmo::IsUsing() && !ImGuizmo::IsOver();
  if (can_begin && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
    self.terrain_stroke_active = true;
  }

  // Leaving the rendered area gives us no ray to trace, but the stroke stays latched so coming back
  // resumes it rather than forcing another click.
  if (viewport_uv.x < 0.0f || viewport_uv.x > 1.0f || viewport_uv.y < 0.0f || viewport_uv.y > 1.0f) {
    return;
  }

  const auto& camera = self.editor_camera.get<CameraComponent>();

  // The projection is reversed-Z and already carries the Vulkan Y flip, so the near plane is at
  // ndc z = 1 and ndc y follows the cursor directly.
  const auto ndc = viewport_uv * 2.0f - 1.0f;
  auto near_point = camera.get_inverse_projection_view() * glm::vec4(ndc, 1.0f, 1.0f);
  near_point /= near_point.w;

  brush.ray_origin = camera.position;
  brush.ray_direction = glm::normalize(glm::vec3(near_point) - camera.position);
  brush.active = can_begin || self.terrain_stroke_active;
  brush.painting = self.terrain_stroke_active;
  brush.invert = ImGui::GetIO().KeyShift;
}

auto ViewportPanel::draw_sound_settings_panel(this ViewportPanel& self) -> void {
  ZoneScoped;

  if (UI::begin_properties(UI::default_properties_flags, true, 0.3f)) {
    auto& audio_engine = App::mod<AudioEngine>();
    self.volume_level = audio_engine.get_device_volume();
    if (UI::property<f32>("Volume", &self.volume_level, 0.0f, 100.0f, nullptr, 1.0f, "%.0f")) {
      audio_engine.set_device_volume(self.volume_level);
    }
    UI::end_properties();
  }
}

void ViewportPanel::draw_gizmos(this ViewportPanel& self) {
  ZoneScoped;

  auto& editor = App::mod<Editor>();
  auto& editor_context = editor.get_context();
  auto& undo_redo_system = editor.undo_redo_system;

  const auto& cam = self.editor_camera.get<CameraComponent>();
  auto projection = cam.get_projection_matrix();
  projection[1][1] *= -1;
  glm::mat4 view_proj = projection * cam.get_view_matrix();
  const Frustum& frustum = Camera::get_frustum(cam, cam.position);

  if (self.draw_component_gizmos) {
    const GizmoInfo gizmo_info = {
      self.gizmo_icon_size,
      self.render_size.x,
      self.render_size.y,
      self.viewport_offset.x,
      self.viewport_offset.y,
      view_proj,
      frustum,
    };
    // opt in component types to viewport gizmos
    show_component_gizmos<
      LightComponent,
      AudioSourceComponent,
      AudioListenerComponent,
      CameraComponent,
      ParticleSystemComponent,
      ProbeVolumeComponent,
      DecalComponent>(gizmo_info, *self.editor_scene->get_scene(), editor);
  }

  const flecs::entity selected_entity = editor_context.entity.value_or(flecs::entity::null());

  self.vertex_snap.is_active = false;

  auto& input_sys = App::mod<Input>();
  if (input_sys.get_key_held(ScanCode::LeftControl)) {
    if (input_sys.get_key_pressed(ScanCode::Q)) {
      if (!ImGuizmo::IsUsing())
        self.gizmo_type = -1;
    }
    if (input_sys.get_key_pressed(ScanCode::W)) {
      if (!ImGuizmo::IsUsing())
        self.gizmo_type = ImGuizmo::OPERATION::TRANSLATE;
    }
    if (input_sys.get_key_pressed(ScanCode::E)) {
      if (!ImGuizmo::IsUsing())
        self.gizmo_type = ImGuizmo::OPERATION::ROTATE;
    }
    if (input_sys.get_key_pressed(ScanCode::R)) {
      if (!ImGuizmo::IsUsing())
        self.gizmo_type = ImGuizmo::OPERATION::SCALE;
    }
  }

  if (!self.editor_camera.is_alive() || !self.editor_camera.has<CameraComponent>())
    return;

  if (self.gizmo_type == -1)
    return;

  const auto setup_gizmo_rect = [&self]() {
    ImGuizmo::SetOrthographic(false);
    ImGuizmo::SetDrawlist();
    ImGuizmo::SetRect(
      self.viewport_bounds_[0].x,
      self.viewport_bounds_[0].y,
      self.viewport_bounds_[1].x - self.viewport_bounds_[0].x,
      self.viewport_bounds_[1].y - self.viewport_bounds_[0].y
    );
  };

  // a selected camera waypoint takes the handle: it has no entity of its own to select, so the
  // entity gizmo below would never reach it
  if (auto& cinematic_panel = editor.editor_panel_registry.get<CinematicEditorPanel>(); cinematic_panel.visible) {
    if (auto* waypoint = cinematic_panel.selected_waypoint()) {
      setup_gizmo_rect();

      auto camera_projection = cam.get_projection_matrix();
      camera_projection[1][1] *= -1;

      auto transform = glm::translate(glm::mat4(1.0f), waypoint->position) * glm::toMat4(waypoint->rotation);
      auto delta_mat = glm::mat4(1.0f);
      ImGuizmo::Manipulate(
        value_ptr(cam.get_view_matrix()),
        value_ptr(camera_projection),
        static_cast<ImGuizmo::OPERATION>(self.gizmo_type),
        static_cast<ImGuizmo::MODE>(self.gizmo_mode),
        value_ptr(transform),
        glm::value_ptr(delta_mat)
      );

      if (ImGuizmo::IsUsing()) {
        glm::vec3 delta_translation;
        glm::quat delta_rotation;
        glm::vec3 delta_scale;
        glm::vec3 skew;
        glm::vec4 perspective;

        if (glm::decompose(delta_mat, delta_scale, delta_rotation, delta_translation, skew, perspective)) {
          if (self.gizmo_type == ImGuizmo::TRANSLATE) {
            waypoint->position += delta_translation;
          } else if (self.gizmo_type == ImGuizmo::ROTATE) {
            waypoint->rotation = delta_rotation * waypoint->rotation;
          }

          cinematic_panel.commit();
        }
      }

      return;
    }
  }

  if (selected_entity == flecs::entity::null())
    return;

  const auto is_decal = selected_entity.has<DecalComponent>();
  if (is_decal || selected_entity.has<FogVolumeComponent>()) {
    auto& debug_renderer = self.editor_scene->get_scene()->debug_renderer;
    const glm::mat4 box_world = Scene::get_world_transform(selected_entity);
    const auto box_color = is_decal ? glm::vec4(1.0f, 0.75f, 0.1f, 1.0f) : glm::vec4(0.6f, 0.8f, 1.0f, 1.0f);
    draw_unit_box(debug_renderer, box_world, box_color);

    if (is_decal) {
      const auto center = glm::vec3(box_world[3]);
      const auto direction = glm::normalize(glm::vec3(box_world * glm::vec4(0.0f, 0.0f, -1.0f, 0.0f)));
      const auto depth = glm::length(glm::vec3(box_world[2]));
      debug_renderer.draw_line(center, center + direction * depth, 1.0f, box_color, false);
    }
  }

  const auto is_vertex_snapping = self.vertex_snap.update({
    .scene = self.editor_scene->get_scene().get(),
    .camera = &cam,
    .selected_entity = selected_entity,
    .rect_min = {self.viewport_bounds_[0].x, self.viewport_bounds_[0].y},
    .rect_max = {self.viewport_bounds_[1].x, self.viewport_bounds_[1].y},
    .is_translating = (self.gizmo_type & ImGuizmo::TRANSLATE) != 0,
    .is_gizmo_dragging = ImGuizmo::IsUsing(),
    .is_hovered = self.is_viewport_hovered,
    .can_begin_drag = self.is_viewport_hovered && !self.is_ui_capturing_mouse && !self.is_menubar_hovered,
  });
  if (is_vertex_snapping)
    return;

  if (auto* tc = selected_entity.try_get_mut<TransformComponent>()) {
    setup_gizmo_rect();

    auto camera_projection = cam.get_projection_matrix();
    camera_projection[1][1] *= -1;

    const glm::mat4& camera_view = cam.get_view_matrix();

    glm::mat4 transform = Scene::get_world_transform(selected_entity);

    // Snapping
    const bool snap = input_sys.get_key_held(ScanCode::LeftControl) || self.use_snap;
    float snap_value = self.snap_amount;
    if (self.gizmo_type == ImGuizmo::OPERATION::ROTATE)
      snap_value = self.rotate_snap_amount;

    const float snap_values[3] = {snap_value, snap_value, snap_value};

    const auto is_ortho = cam.projection == CameraComponent::Projection::Orthographic;
    ImGuizmo::SetOrthographic(is_ortho);
    if (self.gizmo_mode == ImGuizmo::OPERATION::TRANSLATE && is_ortho)
      self.gizmo_mode = ImGuizmo::OPERATION::TRANSLATE_X | ImGuizmo::OPERATION::TRANSLATE_Y;

    auto delta_mat = glm::mat4(1.0f);
    ImGuizmo::Manipulate(
      value_ptr(camera_view),
      value_ptr(camera_projection),
      static_cast<ImGuizmo::OPERATION>(self.gizmo_type),
      static_cast<ImGuizmo::MODE>(self.gizmo_mode),
      value_ptr(transform),
      glm::value_ptr(delta_mat),
      snap ? snap_values : nullptr
    );

    if (ImGuizmo::IsUsing()) {
      glm::vec3 delta_translation;
      glm::quat delta_rotation;
      glm::vec3 delta_scale;
      glm::vec3 skew;
      glm::vec4 perspective;

      if (glm::decompose(delta_mat, delta_scale, delta_rotation, delta_translation, skew, perspective)) {
        const flecs::entity parent = selected_entity.parent();
        const glm::mat4 parent_world = parent != flecs::entity::null() //
                                         ? Scene::get_world_transform(parent)
                                         : glm::mat4(1.0f);

        const glm::mat4 inv_parent = glm::inverse(parent_world);
        const auto old_tc = *tc;
        if (self.gizmo_type == ImGuizmo::TRANSLATE) {
          tc->position += glm::vec3(inv_parent * glm::vec4(delta_translation, 0.0f));
        } else if (self.gizmo_type == ImGuizmo::ROTATE) {
          tc->rotation = glm::quat_cast(inv_parent) * delta_rotation * tc->rotation;
        } else if (self.gizmo_type == ImGuizmo::SCALE) {
          tc->scale *= delta_scale;
        }

        undo_redo_system->execute_command<ComponentChangeCommand<TransformComponent>>(
          selected_entity,
          old_tc,
          *tc,
          "gizmo transform"
        );

        selected_entity.modified<TransformComponent>();
      }
    }
  }
}

// The visbuffer stores terrain as a single reserved instance id with no meshlet behind it, so the
// transform of the entity owning the terrain has to be supplied to the shaders separately.
static auto get_terrain_transform_index(const Scene* scene) -> u32 {
  if (scene == nullptr || !scene->terrain_entity) {
    return ~0_u32;
  }

  auto transform_id = scene->get_entity_transform_id(scene->terrain_entity);
  if (!transform_id.has_value()) {
    return ~0_u32;
  }

  return SlotMap_decode_id(*transform_id).index;
}

static auto pick_entity(EditorScene* s, u32 transform_index) -> void {
  ZoneScoped;

  auto& editor = App::mod<Editor>();
  if (transform_index != ~0_u32) {
    if (s->get_scene()->transform_index_entities_map.contains(transform_index)) {
      auto& editor_context = editor.get_context();

      // first pick the parent if parent is already picked then pick the actual entity
      auto entity = s->get_scene()->transform_index_entities_map.at(transform_index);
      auto top_parent = entity;
      while (top_parent.parent() != flecs::entity::null()) {
        top_parent = top_parent.parent();
      }
      if (editor_context.entity.has_value()) {
        if (editor_context.entity.value() == top_parent) {
          top_parent = entity;
        }
      }

      editor_context.reset(EditorContext::Type::Entity, nullopt, top_parent);
    }
  } else {
    auto& editor_context = editor.get_context();
    editor_context.reset();
  }
}

// the frame's refractor visbuffer and the meshlet list it indexes, or stand-ins holding no refractor when the
// shape has none, so the stages record the same passes either way
static auto refractor_stage_resources(RenderStageContext& ctx) -> std::pair<vir::ValueID, vir::ValueID> {
  if (ctx.image_resources.contains("refractor_visbuffer_attachment")) {
    return {
      ctx.get_image_resource("refractor_visbuffer_attachment"),
      ctx.get_buffer_resource("transparent_meshlet_instances_buffer")
    };
  }

  auto& module = ctx.module;
  auto refractor_visbuffer = module.transient_image(
    {.extent = {1, 1, 1}, .format = vir::Format::R32Uint, .name = "no refractor visbuffer"}
  );
  refractor_visbuffer = module.clear(refractor_visbuffer, vir::ClearValue::rgba_u32(~0_u32, ~0_u32, ~0_u32, ~0_u32));
  const auto transparent_meshlet_instances = module.transient_buffer({
    .size = sizeof(GPU::MeshletInstance),
    .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
    .location = vir::MemoryLocation::GpuOnly,
    .name = "no transparent meshlet instances",
  });

  return {refractor_visbuffer, transparent_meshlet_instances};
}

static auto store_refractor_stage_resources(
  RenderStageContext& ctx, vir::ValueID refractor_visbuffer, vir::ValueID transparent_meshlet_instances
) -> void {
  if (!ctx.image_resources.contains("refractor_visbuffer_attachment")) {
    return;
  }

  ctx.set_image_resource("refractor_visbuffer_attachment", refractor_visbuffer)
    .set_buffer_resource("transparent_meshlet_instances_buffer", transparent_meshlet_instances);
}

using HighlightMaskPush = PushConstants<u32, u32>;
using PickPush2D = PushConstants<glm::uvec2, u64>;
using PickPush3D = PushConstants<glm::uvec2, u64, u32>;

// the stages are recorded into the scene's program once and kept, so everything that changes per
// frame reaches them through the variables they declare and bind
static auto highlight_mask_stage(RenderStageContext& ctx) -> void {
  ZoneScoped;

  auto& module = ctx.module;
  auto& render_context = ctx.render_context;
  auto visbuffer_attachment = ctx.get_image_resource("visbuffer_attachment");
  auto meshlet_instances_buffer = ctx.get_buffer_resource("meshlet_instances_buffer");
  auto mesh_instances_buffer = ctx.get_buffer_resource("mesh_instances_buffer");
  auto [refractor_visbuffer, transparent_meshlet_instances] = refractor_stage_resources(ctx);
  auto transform_indices = module.declare_buffer_var("highlight transform indices", vir::Access::None);
  const auto push = module.declare_bytes_var("highlight mask push", sizeof(HighlightMaskPush));
  const auto highlight_condition = module.declare_bool_var("is highlighting", false);
  ctx.variables["highlight transform indices"] = transform_indices;
  ctx.variables["highlight mask push"] = push;
  ctx.variables["is highlighting"] = highlight_condition;

  const auto extent = module.image_extent(visbuffer_attachment).value_or(vir::Extent3D{1, 1, 1});
  auto silhouette_mask = module.transient_image(
    {.extent = extent, .format = vir::Format::R8Unorm, .name = "selection silhouette mask"}
  );

  std::tie(
    silhouette_mask,
    visbuffer_attachment,
    meshlet_instances_buffer,
    mesh_instances_buffer,
    std::ignore,
    refractor_visbuffer,
    transparent_meshlet_instances
  ) =
    std::tuple_cat(module.set_condition(
      highlight_condition,
      [&](vir::Module& arm) {
        const auto cleared_mask = arm.clear(silhouette_mask, vir::ClearValue::rgba_f32(0.0f, 0.0f, 0.0f, 1.0f));
        return arm
          .begin_compute(
            {{cleared_mask, vir::Access::ComputeWrite},
             {visbuffer_attachment, vir::Access::ComputeSampled},
             {meshlet_instances_buffer, vir::Access::ComputeRead},
             {mesh_instances_buffer, vir::Access::ComputeRead},
             {transform_indices, vir::Access::ComputeRead},
             {refractor_visbuffer, vir::Access::ComputeSampled},
             {transparent_meshlet_instances, vir::Access::ComputeRead}}
          )
          .with_name("highlight mask")
          .bind_compute_pipeline(render_context.pipeline("highlight_mask_generate"))
          .bind_buffer(0, 0, meshlet_instances_buffer)
          .bind_buffer(0, 1, mesh_instances_buffer)
          .bind_image(0, 2, visbuffer_attachment)
          .bind_image(0, 3, cleared_mask)
          .bind_buffer(0, 4, transform_indices)
          .bind_image(0, 5, refractor_visbuffer)
          .bind_buffer(0, 6, transparent_meshlet_instances)
          .push_constants_from(push)
          .dispatch_invocations_per_pixel(cleared_mask)
          .end_compute();
      },
      [&](vir::Module&) {
        return std::array{
          silhouette_mask,
          visbuffer_attachment,
          meshlet_instances_buffer,
          mesh_instances_buffer,
          transform_indices,
          refractor_visbuffer,
          transparent_meshlet_instances
        };
      }
    ));

  store_refractor_stage_resources(ctx, refractor_visbuffer, transparent_meshlet_instances);
  ctx.set_shared_image_resource("silhouette_mask", silhouette_mask)
    .set_image_resource("visbuffer_attachment", visbuffer_attachment)
    .set_buffer_resource("meshlet_instances_buffer", meshlet_instances_buffer)
    .set_buffer_resource("mesh_instances_buffer", mesh_instances_buffer);
}

static auto highlight_mask_bind(vir::Program& program, const StageVariables& variables, ViewportPanel& panel) -> void {
  program.set(variables.at("is highlighting"), !panel.highlight_indices.empty());
  program.set(variables.at("highlight transform indices"), panel.highlight_indices_buffer);
  program.set_bytes(
    variables.at("highlight mask push"),
    HighlightMaskPush(static_cast<u32>(panel.highlight_indices.size()), panel.highlight_terrain_index)
  );
}

static auto highlight_composite_stage(RenderStageContext& ctx) -> void {
  ZoneScoped;

  auto silhouette_mask = ctx.get_shared_image_resource("silhouette_mask");
  if (!silhouette_mask.has_value()) {
    return;
  }

  auto& module = ctx.module;
  auto& render_context = ctx.render_context;
  auto result_attachment = ctx.get_image_resource("result_attachment");
  auto depth_attachment = ctx.get_image_resource("depth_attachment");
  const auto highlight_condition = module.declare_bool_var("is highlighting composite", false);
  ctx.variables["is highlighting composite"] = highlight_condition;

  const auto mask_extent = module.image_extent(*silhouette_mask).value_or(vir::Extent3D{1, 1, 1});
  const auto result_extent = module.image_extent(result_attachment)
                               .value_or(vir::Extent3D{ctx.display_size.x, ctx.display_size.y, 1});
  const auto result_format = module.image_format(result_attachment)
                               .value_or(std::pair{vir::Format::RGBA8Unorm, vir::Samples::e1})
                               .first;

  // the dilation runs entirely in mask space; the composite maps display fragments into it
  const auto temp_mask = module.transient_image({
    .extent = mask_extent,
    .format = vir::Format::R8Unorm,
    .name = "temp horizontal dilated mask",
  });
  struct DilatePush {
    glm::uvec2 resolution = {};
    i32 radius = 8;
  };

  // NOTE: HideBehindWalls is here for future use. Currently we render the silhoutte using main visbuffer which
  // geometry alread passes the depth test.
  // DimBehindWalls will also make the outlines slightly transparent.
  enum OccludeMode {
    HideBehindWalls = 0,
    DimmBehindWalls = 1,
    AlwaysVisible = 2,
  };
  struct CompositePush {
    glm::vec4 outline_color = glm::vec4(1.0f, 0.53f, 0.0f, 1.0f); // Pure Gold
    glm::uvec2 resolution = {};
    glm::uvec2 mask_resolution = {};
    i32 outline_width = 5;
    i32 occluded_mode = OccludeMode::AlwaysVisible;
  };
  const auto outline_composite = module.transient_image(
    {.extent = result_extent, .format = result_format, .name = "outlined composite"}
  );

  // copied back into the result so both arms end on the same image. A phi resolves to its first arm
  std::tie(result_attachment, depth_attachment) = std::tuple_cat(module.set_condition(
    highlight_condition,
    [&](vir::Module& arm) {
      const auto [mask, dilated] =
        arm.begin_compute({{*silhouette_mask, vir::Access::ComputeSampled}, {temp_mask, vir::Access::ComputeWrite}})
          .with_name("horizontal dilate")
          .bind_compute_pipeline(render_context.pipeline("highlight_dilate_horizontal"))
          .bind_image(0, 0, *silhouette_mask)
          .bind_image(0, 1, temp_mask)
          .push_constants(PushConstants(DilatePush{.resolution = {mask_extent.width, mask_extent.height}}))
          .dispatch_invocations_per_pixel(temp_mask)
          .end_compute();

      const auto cleared_composite = arm.clear(outline_composite, vir::ClearValue::rgba_f32(0.0f, 0.0f, 0.0f, 1.0f));
      const auto composited = //
        arm
          .begin_rendering(
            {{cleared_composite, vir::Access::ColorRW},
             {mask, vir::Access::FragmentSampled},
             {dilated, vir::Access::FragmentSampled},
             {depth_attachment, vir::Access::FragmentSampled},
             {result_attachment, vir::Access::FragmentSampled}}
          )
          .with_name("outline composite")
          .bind_graphics_pipeline(render_context.pipeline("highlight_composite"))
          .broadcast_color_blend(vir::BlendPreset::AlphaBlend)
          .set_viewport(0, vir::Rect2D::framebuffer())
          .set_scissor(0, vir::Rect2D::framebuffer())
          .bind_image(0, 0, mask)
          .bind_image(0, 1, dilated)
          .bind_image(0, 2, depth_attachment)
          .bind_image(0, 3, result_attachment)
          .bind_sampler(0, 4, render_context.cached_sampler_handle(LinearSamplerClamped))
          .push_constants(PushConstants(
            CompositePush{
              .resolution = {result_extent.width, result_extent.height},
              .mask_resolution = {mask_extent.width, mask_extent.height},
            }
          ))
          .draw(3, 1)
          .end_rendering();
      return std::array{arm.copy_image(composited[0], composited[4]), composited[3]};
    },
    [&](vir::Module&) { return std::array{result_attachment, depth_attachment}; }
  ));

  ctx.set_image_resource("depth_attachment", depth_attachment)
    .set_image_resource("result_attachment", result_attachment);
}

auto ViewportPanel::resolve_pending_pick(this ViewportPanel& self, PendingPick& pick) -> bool {
  ZoneScoped;

  auto& render_context = App::get_rendercontext();
  if (pick.buffer == BufferID::Invalid || !pick.is_ready(render_context)) {
    return false;
  }

  const auto buffer = render_context.buffer(pick.buffer);
  if (const auto invalidated = render_context.persistent->invalidate_buffer(buffer); !invalidated) {
    OX_LOG_ERROR("failed to invalidate pick readback ({})", std::to_underlying(invalidated.error()));
    pick.pending = false;
    return false;
  }

  pick.pending = false;

  if (!self.editor_scene || self.pending_pick_scene.lock() != self.editor_scene->get_scene()) {
    return false;
  }

  std::memcpy(&pick.texel, buffer.mapped, sizeof(u32));
  pick.is_resolved = true;

  return true;
}

auto ViewportPanel::finish_view_pick(this ViewportPanel& self) -> void {
  ZoneScoped;

  const auto pick = self.pick_requests.front().pick;
  self.pick_requests.erase(self.pick_requests.begin());
  self.is_view_pick_issued = false;

  if (!self.pending_pick_3d.is_resolved && !self.pending_pick_2d.is_resolved) {
    return pick->fail("the pick was dropped, the scene changed or the frame failed to render");
  }

  const auto texel = self.pending_pick_2d.texel != ~0_u32 ? self.pending_pick_2d.texel : self.pending_pick_3d.texel;
  const auto& entities = self.editor_scene->get_scene()->transform_index_entities_map;
  if (texel != ~0_u32 && entities.contains(texel)) {
    return pick->finish(entities.at(texel).id());
  }

  pick->finish(nullopt);
}

auto ViewportPanel::mouse_picking_stages(
  this ViewportPanel& self, RendererInstance* renderer_instance, glm::uvec2 picking_texel
) -> void {
  ZoneScoped;

  const auto is_3d_resolved = self.resolve_pending_pick(self.pending_pick_3d);
  const auto is_2d_resolved = self.resolve_pending_pick(self.pending_pick_2d);

  const auto is_pick_in_flight = self.pending_pick_2d.pending || self.pending_pick_3d.pending;
  if (self.is_view_pick_issued) {
    if (!is_pick_in_flight) {
      self.finish_view_pick();
    }
  } else {
    if (is_3d_resolved) {
      pick_entity(self.editor_scene.get(), self.pending_pick_3d.texel);
    }

    // a 2d miss must not clobber the entity picked by the 3d pass
    if (is_2d_resolved && self.pending_pick_2d.texel != ~0_u32) {
      pick_entity(self.editor_scene.get(), self.pending_pick_2d.texel);
    }
  }

  if (!self.is_view_pick_issued) {
    std::erase_if(self.pick_requests, [](const PickRequest& request) { return request.pick.use_count() == 1; });
  }

  auto& render_context = App::get_rendercontext();
  const auto using_gizmo = ImGuizmo::IsOver() || ImGuizmo::IsUsing() || self.vertex_snap.is_active;
  const auto is_view_pick_requested = !self.pick_requests.empty() && !self.is_view_pick_issued && !is_pick_in_flight;
  const bool is_click_pick = !using_gizmo && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && self.is_viewport_hovered &&
                             !self.is_ui_capturing_mouse && !self.is_menubar_hovered && !is_pick_in_flight;
  const bool should_pick = is_click_pick || is_view_pick_requested;

  self.picking_texel = picking_texel;
  self.picking_terrain_index = get_terrain_transform_index(
    self.editor_scene ? self.editor_scene->get_scene().get() : nullptr
  );
  auto is_pick_ready = true;
  for (auto* pick : {&self.pending_pick_2d, &self.pending_pick_3d}) {
    if (pick->buffer != BufferID::Invalid) {
      continue;
    }

    auto buffer = render_context.allocate_buffer({
      .size = sizeof(u32),
      .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
      .location = vir::MemoryLocation::GpuToCpu,
      .name = "pick readback",
    });
    if (!buffer) {
      is_pick_ready = false;
      break;
    }

    pick->buffer = *buffer;
  }

  // the stages are registered every frame and only dispatch on a click, so clicking keeps the frame shape
  if (is_pick_ready) {
    self.is_picking = should_pick;
    if (should_pick) {
      self.pending_pick_2d.request();
      self.pending_pick_3d.request();
      self.pending_pick_scene = self.editor_scene->get_scene();
      self.is_view_pick_issued = is_view_pick_requested;
    }

    renderer_instance->add_stage_after(
      RenderStage::Forward2D,
      "mouse_picking_2d",
      [](RenderStageContext& ctx) {
        auto& module = ctx.module;
        auto visbuffer = ctx.get_image_resource("visbuffer_attachment_2d");
        auto readback = module.declare_buffer_var("pick readback 2d", vir::Access::HostRead);
        const auto push = module.declare_bytes_var("pick 2d push", sizeof(PickPush2D));
        const auto pick_condition = module.declare_bool_var("is picking 2d", false);
        ctx.variables["pick readback 2d"] = readback;
        ctx.variables["pick 2d push"] = push;
        ctx.variables["is picking 2d"] = pick_condition;
        std::tie(readback, visbuffer) = std::tuple_cat(module.set_condition(
          pick_condition,
          [&](vir::Module& arm) {
            return arm.begin_compute({{readback, vir::Access::ComputeWrite}, {visbuffer, vir::Access::ComputeSampled}})
              .with_name("mouse picking 2d")
              .bind_compute_pipeline(ctx.render_context.pipeline("entity_mouse_picking_2d"))
              .bind_image(0, 0, visbuffer)
              .push_constants_from(push)
              .dispatch(1, 1, 1)
              .end_compute();
          },
          [&](vir::Module&) { return std::array{readback, visbuffer}; }
        ));
        module.export_to(readback, vir::Access::HostRead);
        ctx.set_image_resource("visbuffer_attachment_2d", visbuffer);
      },
      [&self](vir::Program& program, const StageVariables& variables) {
        auto& context = App::get_rendercontext();
        program.set(variables.at("is picking 2d"), self.is_picking);
        program.set(variables.at("pick readback 2d"), context.buffer(self.pending_pick_2d.buffer));
        program.set_bytes(
          variables.at("pick 2d push"),
          PickPush2D(self.picking_texel, context.buffer(self.pending_pick_2d.buffer).device_address)
        );
      }
    );

    renderer_instance->add_stage_after(
      RenderStage::VisBufferEncode,
      "mouse_picking",
      [](RenderStageContext& ctx) {
        auto& module = ctx.module;
        auto visbuffer = ctx.get_image_resource("visbuffer_attachment");
        auto meshlet_instances = ctx.get_buffer_resource("meshlet_instances_buffer");
        auto mesh_instances = ctx.get_buffer_resource("mesh_instances_buffer");
        auto [refractor_visbuffer, transparent_meshlet_instances] = refractor_stage_resources(ctx);
        auto readback = module.declare_buffer_var("pick readback", vir::Access::HostRead);
        const auto push = module.declare_bytes_var("pick push", sizeof(PickPush3D));
        const auto pick_condition = module.declare_bool_var("is picking", false);
        ctx.variables["pick readback"] = readback;
        ctx.variables["pick push"] = push;
        ctx.variables["is picking"] = pick_condition;
        std::tie(
          readback,
          visbuffer,
          meshlet_instances,
          mesh_instances,
          refractor_visbuffer,
          transparent_meshlet_instances
        ) = std::tuple_cat( //
          module.set_condition(
            pick_condition,
            [&](vir::Module& arm) {
              return arm
                .begin_compute(
                  {{readback, vir::Access::ComputeWrite},
                   {visbuffer, vir::Access::ComputeSampled},
                   {meshlet_instances, vir::Access::ComputeRead},
                   {mesh_instances, vir::Access::ComputeRead},
                   {refractor_visbuffer, vir::Access::ComputeSampled},
                   {transparent_meshlet_instances, vir::Access::ComputeRead}}
                )
                .with_name("mouse picking")
                .bind_compute_pipeline(ctx.render_context.pipeline("entity_mouse_picking"))
                .bind_buffer(0, 0, meshlet_instances)
                .bind_buffer(0, 1, mesh_instances)
                .bind_image(0, 2, visbuffer)
                .bind_image(0, 3, refractor_visbuffer)
                .bind_buffer(0, 4, transparent_meshlet_instances)
                .push_constants_from(push)
                .dispatch(1, 1, 1)
                .end_compute();
            },
            [&](vir::Module&) {
              return std::array{
                readback,
                visbuffer,
                meshlet_instances,
                mesh_instances,
                refractor_visbuffer,
                transparent_meshlet_instances
              };
            }
          )
        );
        module.export_to(readback, vir::Access::HostRead);
        store_refractor_stage_resources(ctx, refractor_visbuffer, transparent_meshlet_instances);
        ctx.set_image_resource("visbuffer_attachment", visbuffer)
          .set_buffer_resource("meshlet_instances_buffer", meshlet_instances)
          .set_buffer_resource("mesh_instances_buffer", mesh_instances);
      },
      [&self](vir::Program& program, const StageVariables& variables) {
        auto& context = App::get_rendercontext();
        program.set(variables.at("is picking"), self.is_picking);
        program.set(variables.at("pick readback"), context.buffer(self.pending_pick_3d.buffer));
        program.set_bytes(
          variables.at("pick push"),
          PickPush3D(
            self.picking_texel,
            context.buffer(self.pending_pick_3d.buffer).device_address,
            self.picking_terrain_index
          )
        );
      }
    );
  }

  if (!self.draw_entity_highlighting) {
    return;
  }

  auto* s = self.editor_scene.get();
  std::vector<u32> transform_indices = {};
  {
    auto& editor_context = App::mod<Editor>().get_context();

    if (editor_context.entity.has_value()) {
      if (!editor_context.entity->has<MeshComponent>()) {
        auto traverse_hierarchy = [&](this auto&& f, flecs::entity entity) -> void {
          entity.children([s, &transform_indices, &f](flecs::entity child) {
            if (child.has<MeshComponent>()) {
              auto transform_id = s->get_scene()->get_mesh_transform_id(child);
              if (transform_id.has_value()) {
                auto transform_index = SlotMap_decode_id(*transform_id).index;
                transform_indices.emplace_back(transform_index);
              }
            }

            f(child);
          });
        };

        // Terrain carries no MeshComponent and no mesh children, so the hierarchy walk finds
        // nothing; its own transform is what the mask has to match against.
        if (editor_context.entity->has<TerrainComponent>()) {
          auto transform_id = s->get_scene()->get_entity_transform_id(*editor_context.entity);
          if (transform_id.has_value()) {
            transform_indices.emplace_back(SlotMap_decode_id(*transform_id).index);
          }
        }

        traverse_hierarchy(*editor_context.entity);
      } else {
        auto transform_id = s->get_scene()->get_mesh_transform_id(*editor_context.entity);
        if (transform_id.has_value()) {
          auto transform_index = SlotMap_decode_id(*transform_id).index;
          transform_indices.emplace_back(transform_index);
        }
      }
    }

    // every skinned mesh under one animator resolves to that animator's transform, and the mask
    // walks this list per pixel, so a rigged model with a dozen parts would pay for the same index
    // a dozen times
    std::ranges::sort(transform_indices);
    transform_indices.erase(std::ranges::unique(transform_indices).begin(), transform_indices.end());
  }

  self.highlight_indices = std::move(transform_indices);
  self.highlight_terrain_index = get_terrain_transform_index(s->get_scene().get());
  // registered with nothing selected too, so selecting only flips the stages' condition
  const auto staged = render_context.upload_frame_buffer(
    std::span(reinterpret_cast<const u8*>(self.highlight_indices.data()), ox::size_bytes(self.highlight_indices)),
    "highlight transform indices"
  );
  if (!staged) {
    return;
  }

  self.highlight_indices_buffer = *staged;
  renderer_instance->add_stage_after(
    RenderStage::VisBufferEncode,
    "entity_highlighting",
    [](RenderStageContext& ctx) { highlight_mask_stage(ctx); },
    [&self](vir::Program& program, const StageVariables& variables) { highlight_mask_bind(program, variables, self); }
  );
  renderer_instance->add_stage_after(
    RenderStage::PostProcessing,
    "entity_highlighting_composite",
    [](RenderStageContext& ctx) { highlight_composite_stage(ctx); },
    [&self](vir::Program& program, const StageVariables& variables) {
      program.set(variables.at("is highlighting composite"), !self.highlight_indices.empty());
    }
  );
}

void ViewportPanel::transform_gizmos_button_group(this ViewportPanel& self, ImVec2 start_cursor_pos) {
  const float frame_height = 1.3f * ImGui::GetFrameHeight();
  const ImVec2 frame_padding = ImGui::GetStyle().FramePadding;
  const ImVec2 button_size = {frame_height, frame_height};
  constexpr float button_count = 9.0f;
  const ImVec2 window_pos = ImGui::GetWindowPos();
  const ImVec2 content_min = ImGui::GetWindowContentRegionMin();
  const ImVec2 panel_top_left = {window_pos.x + content_min.x, window_pos.y + content_min.y};

  const auto scaled_gizmo_position = UI::scale(self.gizmo_position);
  const ImVec2 gizmo_pos = {
    panel_top_left.x + scaled_gizmo_position.x,
    panel_top_left.y + scaled_gizmo_position.y,
  };
  const ImRect bb(
    gizmo_pos.x,
    gizmo_pos.y,
    gizmo_pos.x + button_size.x + UI::scale(8.0f),
    gizmo_pos.y + (button_size.y + UI::scale(2.0f)) * (button_count + 0.5f)
  );
  ImVec4 frame_color = ImGui::GetStyleColorVec4(ImGuiCol_Tab);
  frame_color.w = 0.5f;
  ImGui::RenderFrame(bb.Min, bb.Max, ImGui::GetColorU32(frame_color), false, ImGui::GetStyle().FrameRounding);

  ImGui::SetCursorPos({
    start_cursor_pos.x + scaled_gizmo_position.x + frame_padding.x,
    start_cursor_pos.y + scaled_gizmo_position.y,
  });
  ImGui::BeginGroup();
  {
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, UI::scale(ImVec2(1.0f, 1.0f)));

    const ImVec2 dragger_cursor_pos = ImGui::GetCursorPos();
    ImGui::SetCursorPosX(dragger_cursor_pos.x + frame_padding.x);
    ImGui::TextUnformatted(ICON_MDI_DOTS_HORIZONTAL);
    ImVec2 dragger_size = ImGui::CalcTextSize(ICON_MDI_DOTS_HORIZONTAL);
    dragger_size.x *= 2.0f;
    ImGui::SetCursorPos(dragger_cursor_pos);
    ImGui::InvisibleButton("GizmoDragger", dragger_size);
    static ImVec2 last_mouse_position = ImGui::GetMousePos();
    const ImVec2 mouse_pos = ImGui::GetMousePos();
    if (ImGui::IsItemActive()) {
      self.gizmo_position.x += (mouse_pos.x - last_mouse_position.x) / App::get_ui_scale();
      self.gizmo_position.y += (mouse_pos.y - last_mouse_position.y) / App::get_ui_scale();
    }
    last_mouse_position = mouse_pos;

    constexpr float alpha = 0.6f;
    if (UI::toggle_button(ICON_MDI_AXIS_ARROW, self.gizmo_type == ImGuizmo::TRANSLATE, button_size, alpha, alpha))
      self.gizmo_type = ImGuizmo::TRANSLATE;
    if (UI::toggle_button(ICON_MDI_ROTATE_3D, self.gizmo_type == ImGuizmo::ROTATE, button_size, alpha, alpha))
      self.gizmo_type = ImGuizmo::ROTATE;
    if (UI::toggle_button(ICON_MDI_ARROW_EXPAND, self.gizmo_type == ImGuizmo::SCALE, button_size, alpha, alpha))
      self.gizmo_type = ImGuizmo::SCALE;
    if (UI::toggle_button(ICON_MDI_VECTOR_SQUARE, self.gizmo_type == ImGuizmo::BOUNDS, button_size, alpha, alpha))
      self.gizmo_type = ImGuizmo::BOUNDS;
    if (UI::toggle_button(ICON_MDI_ARROW_EXPAND_ALL, self.gizmo_type == ImGuizmo::UNIVERSAL, button_size, alpha, alpha))
      self.gizmo_type = ImGuizmo::UNIVERSAL;
    if (
      UI::toggle_button(
        self.gizmo_mode == ImGuizmo::WORLD ? ICON_MDI_EARTH : ICON_MDI_EARTH_OFF,
        self.gizmo_mode == ImGuizmo::WORLD,
        button_size,
        alpha,
        alpha
      )
    )
      self.gizmo_mode = self.gizmo_mode == ImGuizmo::LOCAL ? ImGuizmo::WORLD : ImGuizmo::LOCAL;
    if (
      UI::toggle_button(ICON_MDI_GRID, App::mod<Editor>().editor_cvar.cvar_draw_grid.get(), button_size, alpha, alpha)
    )
      App::mod<Editor>().editor_cvar.cvar_draw_grid.toggle();

    if (UI::toggle_button(ICON_MDI_BRUSH, self.terrain_brush_enabled, button_size, alpha, alpha))
      self.terrain_brush_enabled = !self.terrain_brush_enabled;

    if (self.editor_camera.is_alive() && self.editor_camera.has<CameraComponent>()) {
      auto& cam = self.editor_camera.get_mut<CameraComponent>();
      UI::push_id();
      if (
        UI::toggle_button(
          ICON_MDI_CAMERA,
          cam.projection == CameraComponent::Projection::Orthographic,
          button_size,
          alpha,
          alpha
        )
      )
        cam.projection = cam.projection == CameraComponent::Projection::Orthographic
                           ? CameraComponent::Projection::Perspective
                           : CameraComponent::Projection::Orthographic;
    }
    UI::pop_id();

    ImGui::PopStyleVar(2);
  }
  ImGui::EndGroup();
}

#ifdef OX_DOTNET
// true on the frame Play should go ahead
static auto draw_debugger_wait_popup(bool& is_waiting) -> bool {
  constexpr auto POPUP_NAME = "Waiting for a C# Debugger";

  if (!is_waiting) {
    return false;
  }

  if (!ImGui::IsPopupOpen(POPUP_NAME)) {
    ImGui::OpenPopup(POPUP_NAME);
  }

  UI::center_next_window(ImGuiCond_Appearing);
  if (!ImGui::BeginPopupModal(POPUP_NAME, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
    return false;
  }

  auto& scripts = App::mod<Editor>().csharp_scripts;
  auto should_play = scripts.is_debugger_attached();
  ImGui::TextUnformatted("Play starts once a debugger attaches, so breakpoints in OnAdd and OnStart are hit.");
  ImGui::BeginDisabled(!scripts.can_attach_debugger());
  if (ImGui::Button("Attach Debugger...")) {
    scripts.attach_debugger();
  }
  ImGui::EndDisabled();

  ImGui::SameLine();
  if (ImGui::Button("Play Without Debugger")) {
    should_play = true;
  }

  ImGui::SameLine();
  const auto is_cancelled = ImGui::Button("Cancel");
  if (should_play || is_cancelled) {
    is_waiting = false;
    ImGui::CloseCurrentPopup();
  }

  ImGui::EndPopup();

  return should_play;
}
#endif

void ViewportPanel::scene_button_group(this ViewportPanel& self, ImVec2 start_cursor_pos) {
  constexpr float button_count = 2.0f;
  const float y_pad = UI::scale(3.0f);
  const ImVec2 button_size = UI::scale(ImVec2(35.0f, 25.0f));
  const ImVec2 group_size = {button_size.x * button_count, button_size.y + y_pad};

  ImGui::SetCursorPos({self.viewport_size.x * 0.5f - (group_size.x * 0.5f), start_cursor_pos.y + y_pad});
  ImGui::BeginGroup();
  {
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, UI::scale(ImVec2(1.0f, 1.0f)));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, UI::scale(1.0f));

    auto is_scene_playing = self.editor_scene->is_playing();

    ImGui::BeginDisabled(is_scene_playing);
    if (ImGui::Button(ICON_MDI_PLAY, button_size)) {
      const auto started = play_scene(App::mod<Editor>(), *self.editor_scene, true);
      if (!started) {
        OX_LOG_ERROR("{}", started.error());
      }

      self.is_waiting_for_debugger = started == PlayStart::WaitingForDebugger;
    }
    ImGui::EndDisabled();

    ImGui::SameLine();

    ImGui::BeginDisabled(!is_scene_playing);
    if (ImGui::Button(ICON_MDI_STOP, button_size)) {
      std::ignore = stop_scene(App::mod<Editor>(), *self.editor_scene);
    }
    ImGui::EndDisabled();

    ImGui::PopStyleVar(3);

#ifdef OX_DOTNET
    if (draw_debugger_wait_popup(self.is_waiting_for_debugger)) {
      if (const auto started = play_scene(App::mod<Editor>(), *self.editor_scene, false); !started) {
        OX_LOG_ERROR("{}", started.error());
      }
    }
#endif
  }
  ImGui::EndGroup();
}

auto ViewportPanel::capture(this ViewportPanel& self, u32 max_size) -> std::shared_ptr<AsyncResult<ViewCapture>> {
  ZoneScoped;

  auto capture = std::make_shared<AsyncResult<ViewCapture>>();
  self.capture_requests.push_back({.capture = capture, .max_size = max_size});

  return capture;
}

auto ViewportPanel::record_captures(this ViewportPanel& self) -> void {
  ZoneScoped;

  std::erase_if(self.capture_requests, [](const CaptureRequest& request) { return request.capture.use_count() == 1; });
  if (self.capture_requests.empty() || !self.scene_target.texture) {
    return;
  }

  const auto fail_all = [&self](const std::string& message) {
    for (const auto& request : self.capture_requests) {
      request.capture->fail(message);
    }

    self.capture_requests.clear();
  };

  const auto format = self.scene_target.texture.get_format();
  const auto extent = self.scene_target.texture.get_extent();
  const auto bytes_per_pixel = capture_bytes_per_pixel(format);
  if (bytes_per_pixel == 0) {
    return fail_all(fmt::format("the viewport target format {} cannot be captured", format_name(format)));
  }

  auto& render_context = App::get_rendercontext();
  const auto buffer = render_context.allocate_buffer({
    .size = static_cast<u64>(extent.width) * extent.height * bytes_per_pixel,
    .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    .location = vir::MemoryLocation::GpuToCpu,
    .name = "viewport capture readback",
  });
  if (!buffer) {
    return fail_all("failed to allocate the capture readback buffer");
  }

  auto module = vir::Module{};
  const auto source = self.scene_target.texture.import(module, vir::Access::FragmentSampled);
  const auto copied = module.copy_image_to_buffer(
    source,
    module.import_buffer(render_context.buffer(*buffer), vir::Access::None)
  );
  module.export_to(copied, vir::Access::HostRead);
  module.export_to(source, vir::Access::FragmentSampled);

  const auto program = render_context.compile(std::move(module));
  if (!program) {
    render_context.destroy_buffer(*buffer);
    return fail_all(fmt::format("failed to compile the capture copy ({})", std::to_underlying(program.error())));
  }

  const auto ticket = render_context.execute(*program);
  if (!ticket) {
    render_context.destroy_buffer(*buffer);
    return fail_all(fmt::format("failed to submit the capture copy ({})", std::to_underlying(ticket.error())));
  }

  self.capture_readbacks.push_back({
    .requests = std::move(self.capture_requests),
    .buffer = *buffer,
    .ticket = *ticket,
    .format = format,
    .width = extent.width,
    .height = extent.height,
  });
  self.capture_requests.clear();
}

auto ViewportPanel::poll_captures(this ViewportPanel& self) -> void {
  ZoneScoped;

  if (self.capture_readbacks.empty()) {
    return;
  }

  auto& render_context = App::get_rendercontext();
  std::erase_if(self.capture_readbacks, [&render_context](CaptureReadback& readback) {
    if (!render_context.is_retired(readback.ticket)) {
      return false;
    }

    const auto buffer = render_context.buffer(readback.buffer);
    const auto invalidated = render_context.persistent->invalidate_buffer(buffer);
    auto pixels = std::make_shared<std::vector<u8>>();
    if (invalidated) {
      const auto size = static_cast<usize>(readback.width) * readback.height * capture_bytes_per_pixel(readback.format);
      pixels->resize(size);
      std::memcpy(pixels->data(), buffer.mapped, size);
    }

    render_context.destroy_buffer(readback.buffer);

    for (const auto& request : readback.requests) {
      if (!invalidated) {
        request.capture->fail("failed to read the capture back from the GPU");
        continue;
      }

      auto& job_manager = App::get_job_manager();
      job_manager.push_job_name("ViewportCapture");
      job_manager.submit(
        Job::create([capture = request.capture,
                     max_size = request.max_size,
                     pixels,
                     format = readback.format,
                     width = readback.width,
                     height = readback.height]() {
          ZoneScopedN("encode viewport capture");

          const auto image = downscale_rgba(convert_capture_pixels(*pixels, format, width, height), max_size);
          auto png = encode_png(image.pixels, image.width, image.height);
          if (png.empty()) {
            return capture->fail("the PNG could not be encoded");
          }

          capture->finish({.png = std::move(png), .width = image.width, .height = image.height});
        })
      );
      job_manager.pop_job_name();
    }

    return true;
  });
}

auto ViewportPanel::camera_pose(this const ViewportPanel& self) -> option<ViewCameraPose> {
  if (!self.editor_camera.is_alive() || !self.editor_camera.has<CameraComponent>()) {
    return nullopt;
  }

  const auto& camera = self.editor_camera.get<CameraComponent>();
  return ViewCameraPose{
    .position = self.editor_camera.get<TransformComponent>().position,
    .yaw_pitch = glm::degrees(self.camera_yaw_pitch),
    .fov = camera.fov,
    .near_clip = camera.near_clip,
    .far_clip = camera.far_clip,
    .viewport_size = {self.scaled_render_size.x, self.scaled_render_size.y},
  };
}

auto ViewportPanel::is_on_screen(this const ViewportPanel& self) -> bool {
  const auto* window = ImGui::FindWindowByName(self.id.c_str());

  return window != nullptr && window->Active && !window->Hidden;
}

auto ViewportPanel::uv_to_screen(this const ViewportPanel& self, const glm::vec2 uv) -> option<ImVec2> {
  if (!self.is_on_screen() || uv.x < 0.0f || uv.x > 1.0f || uv.y < 0.0f || uv.y > 1.0f) {
    return nullopt;
  }

  return ImLerp(self.viewport_bounds_[0], self.viewport_bounds_[1], ImVec2(uv.x, uv.y));
}

auto ViewportPanel::world_to_screen(this const ViewportPanel& self, const glm::vec3 position) -> option<ImVec2> {
  if (!self.editor_camera.is_alive() || !self.editor_camera.has<CameraComponent>()) {
    return nullopt;
  }

  const auto& camera = self.editor_camera.get<CameraComponent>();
  auto projection = camera.get_projection_matrix();
  projection[1][1] *= -1;
  const auto view_projection = projection * camera.get_view_matrix();
  const auto is_behind = (view_projection * glm::vec4(position, 1.0f)).w <= 0.0f;
  if (is_behind) {
    return nullopt;
  }

  return self.uv_to_screen(math::world_to_screen(position, view_projection, 1.0f, 1.0f, 0.0f, 0.0f));
}

auto ViewportPanel::place_camera(this ViewportPanel& self, glm::vec3 position, glm::vec2 new_yaw_pitch) -> void {
  auto& transform = self.editor_camera.get_mut<TransformComponent>();
  transform.position = position;
  transform.rotation = glm::quat(glm::vec3(new_yaw_pitch.y, new_yaw_pitch.x, 0.0f));

  self.camera_position_target = position;
  self.camera_yaw_pitch = new_yaw_pitch;
  self.camera_yaw_pitch_target = new_yaw_pitch;
  self.translation_velocity = glm::vec3(0.0f);
  self.rotation_velocity = glm::vec2(0.0f);

  self.editor_camera.modified<TransformComponent>();
}

auto ViewportPanel::set_camera_pose(
  this ViewportPanel& self,
  option<glm::vec3> position,
  option<glm::vec2> yaw_pitch,
  option<glm::vec3> look_at,
  option<f32> fov
) -> std::expected<void, std::string> {
  ZoneScoped;

  if (!self.editor_camera.is_alive() || !self.editor_camera.has<CameraComponent>()) {
    return std::unexpected("this viewport has no editor camera");
  }

  const auto new_position = position.value_or(self.editor_camera.get<TransformComponent>().position);
  auto new_yaw_pitch = self.camera_yaw_pitch;
  if (look_at.has_value()) {
    const auto offset = *look_at - new_position;
    if (glm::length(offset) < 1e-4f) {
      return std::unexpected("look_at is at the camera position");
    }

    const auto direction = glm::normalize(offset);
    new_yaw_pitch = {std::atan2(-direction.x, -direction.z), std::asin(glm::clamp(direction.y, -1.0f, 1.0f))};
  } else if (yaw_pitch.has_value()) {
    new_yaw_pitch = glm::radians(*yaw_pitch);
  }

  constexpr auto max_pitch = glm::radians(89.9f);
  new_yaw_pitch.y = glm::clamp(new_yaw_pitch.y, -max_pitch, max_pitch);

  if (self.piloted_camera) {
    std::ignore = self.look_through(nullopt);
  }

  self.place_camera(new_position, new_yaw_pitch);

  if (fov.has_value()) {
    self.editor_camera.get_mut<CameraComponent>().fov = *fov;
    self.editor_camera.modified<CameraComponent>();
  }

  return {};
}

auto ViewportPanel::focus_camera_on(this ViewportPanel& self, flecs::entity entity)
  -> std::expected<void, std::string> {
  ZoneScoped;

  if (!entity.is_alive() || !entity.has<TransformComponent>()) {
    return std::unexpected("the entity has no transform to focus on");
  }

  if (!self.editor_camera.is_alive() || !self.editor_camera.has<CameraComponent>()) {
    return std::unexpected("this viewport has no editor camera");
  }

  // same offset as the F shortcut
  const auto& forward = self.editor_camera.get<CameraComponent>().forward;
  return self.set_camera_pose(entity.get<TransformComponent>().position - 4.0f * forward, nullopt, nullopt, nullopt);
}

auto ViewportPanel::look_through(this ViewportPanel& self, option<flecs::entity> camera)
  -> std::expected<void, std::string> {
  ZoneScoped;

  if (!self.editor_camera.is_alive() || !self.editor_camera.has<CameraComponent>()) {
    return std::unexpected("this viewport has no editor camera");
  }

  if (camera.has_value()) {
    if (!camera->is_alive() || !camera->has<CameraComponent>() || !camera->has<TransformComponent>()) {
      return std::unexpected("the entity is not a camera");
    }

    if (*camera == self.editor_camera) {
      return std::unexpected("the editor camera cannot look through itself");
    }

    if (!self.piloted_camera) {
      self.piloted_return_pose = self.camera_pose();
    }

    self.piloted_camera = *camera;
    return {};
  }

  self.piloted_camera = {};
  const auto pose = self.piloted_return_pose.value_or(*self.camera_pose());
  self.piloted_return_pose = nullopt;
  self.place_camera(pose.position, glm::radians(pose.yaw_pitch));
  self.editor_camera.get_mut<CameraComponent>().fov = pose.fov;
  self.editor_camera.modified<CameraComponent>();

  return {};
}

auto ViewportPanel::request_pick(this ViewportPanel& self, glm::vec2 uv) -> std::shared_ptr<ViewPick> {
  ZoneScoped;

  auto pick = std::make_shared<ViewPick>();
  self.pick_requests.push_back({.pick = pick, .uv = glm::clamp(uv, glm::vec2(0.0f), glm::vec2(1.0f))});

  return pick;
}

auto ViewportPanel::gizmo_state(this const ViewportPanel& self) -> ViewGizmoState {
  auto mode = ViewGizmoMode::None;
  switch (self.gizmo_type) {
    case ImGuizmo::TRANSLATE: mode = ViewGizmoMode::Translate; break;
    case ImGuizmo::ROTATE   : mode = ViewGizmoMode::Rotate; break;
    case ImGuizmo::SCALE    : mode = ViewGizmoMode::Scale; break;
    case ImGuizmo::UNIVERSAL: mode = ViewGizmoMode::Universal; break;
    case ImGuizmo::BOUNDS   : mode = ViewGizmoMode::Bounds; break;
    default                 : break;
  }

  return {
    .mode = mode,
    .space = self.gizmo_mode == ImGuizmo::WORLD ? ViewGizmoSpace::World : ViewGizmoSpace::Local,
    .use_snap = self.use_snap,
    .snap_amount = self.snap_amount,
    .rotate_snap_amount = self.rotate_snap_amount,
  };
}

auto ViewportPanel::set_gizmo(
  this ViewportPanel& self,
  option<ViewGizmoMode> mode,
  option<ViewGizmoSpace> space,
  option<bool> use_snap,
  option<f32> snap_amount,
  option<f32> rotate_snap_amount
) -> ViewGizmoState {
  ZoneScoped;

  if (mode.has_value()) {
    switch (*mode) {
      case ViewGizmoMode::None     : self.gizmo_type = -1; break;
      case ViewGizmoMode::Translate: self.gizmo_type = ImGuizmo::TRANSLATE; break;
      case ViewGizmoMode::Rotate   : self.gizmo_type = ImGuizmo::ROTATE; break;
      case ViewGizmoMode::Scale    : self.gizmo_type = ImGuizmo::SCALE; break;
      case ViewGizmoMode::Universal: self.gizmo_type = ImGuizmo::UNIVERSAL; break;
      case ViewGizmoMode::Bounds   : self.gizmo_type = ImGuizmo::BOUNDS; break;
    }
  }

  if (space.has_value()) {
    self.gizmo_mode = *space == ViewGizmoSpace::World ? ImGuizmo::WORLD : ImGuizmo::LOCAL;
  }

  self.use_snap = use_snap.value_or(self.use_snap);
  self.snap_amount = snap_amount.value_or(self.snap_amount);
  self.rotate_snap_amount = rotate_snap_amount.value_or(self.rotate_snap_amount);

  return self.gizmo_state();
}

} // namespace ox
