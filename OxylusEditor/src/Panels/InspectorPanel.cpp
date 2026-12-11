#include "InspectorPanel.hpp"

#include <algorithm>
#include <ankerl/svector.h>
#include <array>
#include <basisu/encoder/basisu_enc.h>
#include <cfloat>
#include <filesystem>
#include <icons/IconsMaterialDesignIcons.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <misc/cpp/imgui_stdlib.h>
#include <string_view>
#include <utility>

#include "AnimationEditorPanel.hpp"
#include "Asset/AssetFile.hpp"
#include "Asset/AssetHandle.hpp"
#include "Asset/AssetImporter.hpp"
#include "Asset/AssetManager.hpp"
#include "Asset/AssetMeta.hpp"
#include "Audio/AudioEngine.hpp"
#include "CinematicEditorPanel.hpp"
#include "Core/App.hpp"
#include "Core/EventSystem.hpp"
#include "Core/VFS.hpp"
#include "Editor.hpp"
#include "Memory/Stack.hpp"
#include "ParticleEditorPanel.hpp"
#include "Scene/Components.hpp"
#include "Scene/EntitySerializer.hpp"
#ifdef OX_DOTNET
  #include "Scripting/DotNetScripting.hpp"
#endif
#include "UI/ImGuiRenderer.hpp"
#include "UI/PayloadData.hpp"
#include "UI/UI.hpp"
#include "Utils/AnimationAssets.hpp"
#include "Utils/EditorTheme.hpp"

namespace ox {
static UUID pending_save_material_uuid = {};

enum class ComponentCategory : u8 {
  General,
  Rendering,
  Lighting,
  Environment,
  PostProcessing,
  Animation,
  Physics,
  Audio,
  Scripting,
  Other,
};

struct ComponentCategoryInfo {
  const c8* name;
  const c8* icon;
};

static constexpr auto COMPONENT_CATEGORIES = std::to_array<ComponentCategoryInfo>({
  {"General", ICON_MDI_AXIS_ARROW},
  {"Rendering", ICON_MDI_CUBE_OUTLINE},
  {"Lighting", ICON_MDI_LIGHTBULB_OUTLINE},
  {"Environment", ICON_MDI_TERRAIN},
  {"Post Processing", ICON_MDI_TUNE_VARIANT},
  {"Animation", ICON_MDI_ANIMATION_PLAY},
  {"Physics", ICON_MDI_ATOM},
  {"Audio", ICON_MDI_VOLUME_HIGH},
  {"Scripting", ICON_MDI_SCRIPT_TEXT_OUTLINE},
  {"Other", ICON_MDI_DOTS_HORIZONTAL},
});

struct ComponentCategoryEntry {
  std::string_view component_name;
  ComponentCategory category;
};

// engine components missing here still show up, under Other
static constexpr auto COMPONENT_CATEGORY_ENTRIES = std::to_array<ComponentCategoryEntry>({
  {"TransformComponent", ComponentCategory::General},
  {"LayerComponent", ComponentCategory::General},
  {"MeshComponent", ComponentCategory::Rendering},
  {"SkinnedMeshComponent", ComponentCategory::Rendering},
  {"SpriteComponent", ComponentCategory::Rendering},
  {"CameraComponent", ComponentCategory::Rendering},
  {"DecalComponent", ComponentCategory::Rendering},
  {"ParticleSystemComponent", ComponentCategory::Rendering},
  {"LightComponent", ComponentCategory::Lighting},
  {"ContactShadows", ComponentCategory::Lighting},
  {"LensFlareSource", ComponentCategory::Lighting},
  {"ProbeVolumeComponent", ComponentCategory::Lighting},
  {"SkyComponent", ComponentCategory::Environment},
  {"AtmosphereComponent", ComponentCategory::Environment},
  {"TerrainComponent", ComponentCategory::Environment},
  {"AutoExposureComponent", ComponentCategory::PostProcessing},
  {"TonemappingComponent", ComponentCategory::PostProcessing},
  {"ColorGradingComponent", ComponentCategory::PostProcessing},
  {"VignetteComponent", ComponentCategory::PostProcessing},
  {"ChromaticAberrationComponent", ComponentCategory::PostProcessing},
  {"FilmGrainComponent", ComponentCategory::PostProcessing},
  {"LensFlareComponent", ComponentCategory::PostProcessing},
  {"LensDirtComponent", ComponentCategory::PostProcessing},
  {"LensDistortionComponent", ComponentCategory::PostProcessing},
  {"LetterboxComponent", ComponentCategory::PostProcessing},
  {"ScreenFadeComponent", ComponentCategory::PostProcessing},
  {"AnimatorComponent", ComponentCategory::Animation},
  {"SpriteAnimationComponent", ComponentCategory::Animation},
  {"CinematicPlayerComponent", ComponentCategory::Animation},
  {"RigidBodyComponent", ComponentCategory::Physics},
  {"BoxColliderComponent", ComponentCategory::Physics},
  {"SphereColliderComponent", ComponentCategory::Physics},
  {"CapsuleColliderComponent", ComponentCategory::Physics},
  {"TaperedCapsuleColliderComponent", ComponentCategory::Physics},
  {"CylinderColliderComponent", ComponentCategory::Physics},
  {"MeshColliderComponent", ComponentCategory::Physics},
  {"CharacterControllerComponent", ComponentCategory::Physics},
  {"VehicleComponent", ComponentCategory::Physics},
  {"VehicleWheelComponent", ComponentCategory::Physics},
  {"AudioSourceComponent", ComponentCategory::Audio},
  {"AudioListenerComponent", ComponentCategory::Audio},
  {"ScriptComponent", ComponentCategory::Scripting},
});

struct AddComponentEntry {
  flecs::id component = {};
  const c8* display_name = nullptr;
  const c8* type_name = nullptr;
  ComponentCategory category = ComponentCategory::Other;
  bool is_present = false;
};

// module children also include enums and the namespace entities of scoped type names
static auto is_addable_component(flecs::entity component) -> bool {
  return component.has<flecs::Component>() && !component.has<flecs::Enum>() && !component.has<flecs::Bitmask>();
}

// a component a script defined lives outside every imported module
static auto component_category(const ComponentDB& component_db, flecs::entity component) -> ComponentCategory {
  const auto parent = component.parent();
  const auto is_module_component = std::ranges::find(component_db.imported_modules, parent) !=
                                   component_db.imported_modules.end();
  if (!is_module_component) {
    return ComponentCategory::Scripting;
  }

  const auto name = std::string_view(component.name().c_str());
  const auto entry = std::ranges::find(COMPONENT_CATEGORY_ENTRIES, name, &ComponentCategoryEntry::component_name);
  return entry != COMPONENT_CATEGORY_ENTRIES.end() ? entry->category : ComponentCategory::Other;
}

// "TaperedCapsuleColliderComponent" -> "Tapered Capsule Collider"
static auto component_display_name(std::string_view name, memory::ScopedStack& stack) -> const c8* {
  constexpr auto suffix = std::string_view("Component");
  if (name.size() > suffix.size() && name.ends_with(suffix)) {
    name.remove_suffix(suffix.size());
  }

  const auto is_upper = [](c8 c) {
    return c >= 'A' && c <= 'Z';
  };
  const auto is_lower = [](c8 c) {
    return c >= 'a' && c <= 'z';
  };

  auto buffer = stack.alloc<c8>(name.size() * 2 + 1);
  usize length = 0;
  for (usize i = 0; i < name.size(); i++) {
    const auto c = name[i];
    if (i > 0 && is_upper(c)) {
      const auto previous = name[i - 1];
      const auto is_acronym_end = is_upper(previous) && i + 1 < name.size() && is_lower(name[i + 1]);
      if (is_lower(previous) || is_acronym_end) {
        buffer[length++] = ' ';
      }
    }

    buffer[length++] = c == '_' ? ' ' : c;
  }

  buffer[length] = '\0';
  return buffer.data();
}

static auto add_component_filter_callback(ImGuiInputTextCallbackData* data) -> i32 {
  if (data->EventFlag == ImGuiInputTextFlags_CallbackHistory) {
    *static_cast<i32*>(data->UserData) += data->EventKey == ImGuiKey_UpArrow ? -1 : 1;
  }

  return 0;
}

static auto draw_add_component_popup(ComponentDB& component_db, flecs::entity entity) -> void {
  ZoneScoped;

  static ImGuiTextFilter filter = {};
  static i32 highlighted = 0;
  static bool is_refocus_pending = false;

  memory::ScopedStack stack;

  if (ImGui::IsWindowAppearing()) {
    filter.Clear();
    highlighted = 0;
    is_refocus_pending = true;
  }

  if (is_refocus_pending) {
    ImGui::SetKeyboardFocusHere();
    is_refocus_pending = false;
  }

  i32 highlight_step = 0;
  ImGui::SetNextItemWidth(-FLT_MIN);
  const auto is_submitted = ImGui::InputTextWithHint(
    "##add_component_filter",
    ICON_MDI_MAGNIFY " Search components...",
    filter.InputBuf,
    IM_ARRAYSIZE(filter.InputBuf),
    ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackHistory,
    add_component_filter_callback,
    &highlight_step
  );
  if (ImGui::IsItemEdited()) {
    filter.Build();
    highlighted = 0;
  }

  const auto components = component_db.get_components();
  auto entries = stack.alloc<AddComponentEntry>(components.size());
  usize entry_count = 0;
  for (const auto component : components) {
    const auto component_entity = component.entity();
    const auto category = component_category(component_db, component_entity);
    // a script component without fields is a plain tag
    if (category != ComponentCategory::Scripting && !is_addable_component(component_entity)) {
      continue;
    }

    const auto* type_name = component_entity.name().c_str();
    entries[entry_count++] = {
      .component = component,
      .display_name = component_display_name(type_name, stack),
      .type_name = type_name,
      .category = category,
      .is_present = entity.has(component),
    };
  }

  auto sorted = entries.first(entry_count);
  std::ranges::sort(sorted, [](const AddComponentEntry& a, const AddComponentEntry& b) {
    if (a.category != b.category) {
      return a.category < b.category;
    }

    return ImStricmp(a.display_name, b.display_name) < 0;
  });

  const auto add_component = [&entity](const AddComponentEntry& entry) {
    App::mod<Editor>().undo_redo_system->execute_command<ComponentAddCommand>(
      entity,
      entry.component,
      fmt::format("Add {}", entry.display_name)
    );
    ImGui::CloseCurrentPopup();
  };

  ImGui::Separator();

  if (!filter.IsActive()) {
    for (usize begin = 0; begin < sorted.size();) {
      const auto category = sorted[begin].category;
      auto end = begin;
      while (end < sorted.size() && sorted[end].category == category) {
        end++;
      }

      const auto& info = COMPONENT_CATEGORIES[std::to_underlying(category)];
      if (ImGui::BeginMenu(stack.format_char("{} {}", info.icon, info.name))) {
        for (const auto& entry : sorted.subspan(begin, end - begin)) {
          ImGui::PushID(entry.type_name);
          if (ImGui::MenuItem(entry.display_name, nullptr, entry.is_present, !entry.is_present)) {
            add_component(entry);
          }

          ImGui::SetItemTooltip("%s", entry.type_name);
          ImGui::PopID();
        }

        ImGui::EndMenu();
      }

      begin = end;
    }

    return;
  }

  auto matches = stack.alloc<const AddComponentEntry*>(sorted.size());
  usize match_count = 0;
  i32 addable_count = 0;
  for (const auto& entry : sorted) {
    const auto* category_name = COMPONENT_CATEGORIES[std::to_underlying(entry.category)].name;
    if (
      filter.PassFilter(entry.display_name) || filter.PassFilter(entry.type_name) || filter.PassFilter(category_name)
    ) {
      matches[match_count++] = &entry;
      addable_count += entry.is_present ? 0 : 1;
    }
  }

  if (addable_count > 0) {
    highlighted = ((highlighted + highlight_step) % addable_count + addable_count) % addable_count;
  }

  ImGui::SetNextWindowSizeConstraints({0.0f, 0.0f}, {FLT_MAX, UI::scale(360.0f)});
  if (ImGui::BeginChild("##add_component_results", {0.0f, 0.0f}, ImGuiChildFlags_AutoResizeY)) {
    if (match_count == 0) {
      ImGui::TextDisabled("No components match");
    }

    const AddComponentEntry* previous_entry = nullptr;
    i32 addable_index = 0;
    for (const auto* entry : matches.first(match_count)) {
      if (!previous_entry || previous_entry->category != entry->category) {
        const auto& info = COMPONENT_CATEGORIES[std::to_underlying(entry->category)];
        ImGui::SeparatorText(stack.format_char("{} {}", info.icon, info.name));
      }

      previous_entry = entry;

      ImGui::PushID(entry->type_name);
      if (entry->is_present) {
        ImGui::Selectable(
          stack.format_char("{} " ICON_MDI_CHECK, entry->display_name),
          false,
          ImGuiSelectableFlags_Disabled
        );
      } else {
        const auto is_highlighted = addable_index == highlighted;
        if (ImGui::Selectable(entry->display_name, is_highlighted) || (is_highlighted && is_submitted)) {
          add_component(*entry);
        }

        if (is_highlighted && highlight_step != 0) {
          ImGui::SetScrollHereY();
        }

        addable_index++;
      }

      ImGui::SetItemTooltip("%s", entry->type_name);
      ImGui::PopID();
    }
  }

  ImGui::EndChild();

  if (is_submitted && addable_count == 0) {
    is_refocus_pending = true;
  }
}

// two rows of eight, layer 0 first
static auto draw_layer_mask(const c8* label, u16* mask) -> bool {
  UI::begin_property_grid(label, "One checkbox per layer, layer 0 is the default one");

  auto is_changed = false;
  for (u32 bit = 0; bit < 16; bit++) {
    if (bit % 8 != 0) {
      ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
    }

    ImGui::PushID(static_cast<i32>(bit));
    auto is_set = ((*mask >> bit) & 1u) != 0;
    if (ImGui::Checkbox("##layer", &is_set)) {
      *mask = static_cast<u16>(*mask ^ (1u << bit));
      is_changed = true;
    }

    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
      ImGui::SetTooltip("Layer %u", bit);
    }

    ImGui::PopID();
  }

  UI::end_property_grid();
  return is_changed;
}

static auto collect_layered_descendants(flecs::entity entity, ankerl::svector<flecs::entity, 32>& descendants) -> void {
  entity.children([&descendants](flecs::entity child) {
    if (child.has<LayerComponent>()) {
      descendants.push_back(child);
    }

    collect_layered_descendants(child, descendants);
  });
}

// Components only carry a UUID, and nothing in the reflection says which kind of asset a field
// points at, so an empty field is matched by the name the component gave it. A field that already
// holds something uses the type of what it holds instead.
static auto expected_asset_type(const std::string_view field_name) -> AssetType {
  const auto has = [field_name](const std::string_view needle) {
    return field_name.find(needle) != std::string_view::npos;
  };

  if (has("skeleton"))
    return AssetType::Skeleton;
  if (has("clip") || has("animation"))
    return AssetType::Animation;
  if (has("cinematic"))
    return AssetType::Cinematic;
  if (has("model"))
    return AssetType::Model;
  if (has("material"))
    return AssetType::Material;
  if (has("texture") || has("layer_") || has("lut"))
    return AssetType::Texture;
  if (has("audio") || has("sound"))
    return AssetType::Audio;
  if (has("particle"))
    return AssetType::ParticleSystem;
  if (has("terrain"))
    return AssetType::Terrain;
  if (has("scene") || has("prefab"))
    return AssetType::Scene;

  return AssetType::None;
}

// strip layout the importer and the grading bake share, the entry for (r, g, b) at pixel (b * N + r, g)
static auto save_neutral_lut() -> void {
  ZoneScoped;
  memory::ScopedStack stack;

  constexpr auto LUT_SIZE = 32_u32;
  const auto to_unorm8 = [](u32 v) {
    return static_cast<i32>((v * 255_u32 + (LUT_SIZE - 1) / 2) / (LUT_SIZE - 1));
  };

  auto image = basisu::image(LUT_SIZE * LUT_SIZE, LUT_SIZE);
  for (auto g = 0_u32; g < LUT_SIZE; g++) {
    for (auto b = 0_u32; b < LUT_SIZE; b++) {
      for (auto r = 0_u32; r < LUT_SIZE; r++) {
        image(b * LUT_SIZE + r, g) = basisu::color_rgba(to_unorm8(r), to_unorm8(g), to_unorm8(b), 255);
      }
    }
  }

  auto& vfs = App::get_vfs();
  if (!vfs.is_mounted_dir(VFS::ASSETS_DIR)) {
    OX_LOG_ERROR("No project is open, so there is no assets directory to save the neutral LUT into.");
    return;
  }

  const auto assets_dir = std::filesystem::path(VFS::ASSETS_DIR);
  auto path = vfs.to_physical(assets_dir / "neutral_lut_32.png");
  for (auto i = 1_u32; std::filesystem::exists(path); i++) {
    path = vfs.to_physical(assets_dir / stack.format("neutral_lut_32_{}.png", i));
  }

  if (!basisu::save_png(path.string().c_str(), image)) {
    OX_LOG_ERROR("Failed to write the neutral LUT to {}", path.string());
    return;
  }

  OX_LOG_INFO("Saved a neutral LUT to {}", path.string());
}

static auto format_timestamp(memory::ScopedStack& stack, const f32 seconds) -> const c8* {
  const auto total = static_cast<i32>(seconds);

  return stack.format_char("{}:{:02}", total / 60, total % 60);
}

// no undo here, the observer only fires through `set`, which a property command writing through a pointer skips
static auto draw_script_component(flecs::entity entity) -> void {
  const auto current = entity.get<ScriptComponent>().type_name;

  auto behaviours = std::vector<std::string>{};
  auto is_loaded = false;
#ifdef OX_DOTNET
  if (App::has_mod<DotNetScripting>()) {
    auto& dotnet = App::mod<DotNetScripting>();
    is_loaded = dotnet.is_loaded();
    for (const auto& script_type : dotnet.script_types) {
      if (script_type.kind == OxScriptKind::EntityBehaviour) {
        behaviours.push_back(script_type.name);
      }
    }
  }
#endif

  const auto is_missing = !current.empty() && is_loaded && std::ranges::find(behaviours, current) == behaviours.end();
  const auto warning_color = ImVec4{1.0f, 0.75f, 0.2f, 1.0f};

  UI::begin_property_grid("Type", nullptr);
  if (is_loaded) {
    const auto preview = current.empty() ? std::string("None") : is_missing ? current + " (missing)" : current;
    if (is_missing) {
      ImGui::PushStyleColor(ImGuiCol_Text, warning_color);
    }

    const auto is_open = ImGui::BeginCombo("##script_type", preview.c_str());
    if (is_missing) {
      ImGui::PopStyleColor();
    }

    if (is_open) {
      if (is_missing) {
        ImGui::PushStyleColor(ImGuiCol_Text, warning_color);
        ImGui::Selectable((current + " (missing)").c_str(), true);
        ImGui::PopStyleColor();
      }

      for (const auto& name : behaviours) {
        const auto is_current = name == current;
        if (ImGui::Selectable(name.c_str(), is_current) && !is_current) {
          entity.set<ScriptComponent>({.type_name = name});
        }
      }

      ImGui::EndCombo();
    }
  } else {
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(current.empty() ? "None" : current.c_str());
    ImGui::SameLine();
    ImGui::TextDisabled("(scripts aren't built yet)");
  }

  UI::end_property_grid();

  static std::string typed_name = {};
  UI::begin_property_grid("Name", "type a behaviour's full name, like Game.Spinner");
  if (ImGui::GetActiveID() != ImGui::GetID("##script_type_name")) {
    typed_name = current;
  }

  ImGui::InputText("##script_type_name", &typed_name);
  if (ImGui::IsItemDeactivatedAfterEdit() && typed_name != current) {
    entity.set<ScriptComponent>({.type_name = typed_name});
  }

  UI::end_property_grid();
}

static auto draw_script_field(void* user_data, std::string_view name, std::string_view value) -> void {
  memory::ScopedStack stack;

  ++*static_cast<u32*>(user_data);
  UI::begin_property_grid(stack.null_terminate_cstr(name), nullptr);
  ImGui::AlignTextToFramePadding();
  ImGui::TextUnformatted(value.data(), value.data() + value.size());
  UI::end_property_grid();
}

static auto draw_scene_script(const Scene& scene, const std::string& type_name) -> void {
  memory::ScopedStack stack;

  ImGui::TextUnformatted(stack.format_char("{} {}", ICON_MDI_SCRIPT, type_name));

  const auto& scripts = scene.get_scripts();
  const auto it = scripts.find(ScriptKey{.type_name = type_name});
  if (it == scripts.end()) {
    return;
  }

  auto field_count = 0_u32;
  if (UI::begin_properties(ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_BordersInnerV)) {
    it->second->visit_fields(draw_script_field, &field_count);
    UI::end_properties();
  }

  if (field_count != 0) {
    return;
  }

  auto is_loaded = false;
#ifdef OX_DOTNET
  is_loaded = App::has_mod<DotNetScripting>() && App::mod<DotNetScripting>().is_loaded();
#endif

  ImGui::TextDisabled(is_loaded ? "No fields" : "Scripts aren't built yet");
}

struct EntityInspector : IEntitySerializer {
  UndoRedoSystem& undo_redo_system;
  InspectorPanel& inspector_panel;
  flecs::entity inspected_entity;
  flecs::id_t component_id;
  const u8* component_base;
  bool modified;

  EntityInspector(
    flecs::world& world_,
    UndoRedoSystem& undo_redo_system_,
    InspectorPanel& inspector_panel_,
    flecs::entity entity_,
    flecs::id_t component_id_,
    const void* component_base_
  )
      : IEntitySerializer(world_),
        undo_redo_system(undo_redo_system_),
        inspector_panel(inspector_panel_),
        inspected_entity(entity_),
        component_id(component_id_),
        component_base(static_cast<const u8*>(component_base_)),
        modified(false) {}

  template <typename T>
  auto record_change(this EntityInspector& self, std::string_view name, const T* field, const T& old_value) -> void {
    const auto offset = static_cast<usize>(reinterpret_cast<const u8*>(field) - self.component_base);
    self.undo_redo_system.execute_command<ComponentFieldChangeCommand<T>>(
      self.inspected_entity,
      self.component_id,
      offset,
      old_value,
      *field,
      std::string(name)
    );
    self.modified = true;
  }

  auto on_primitive(std::string_view name, Primitive primitive) -> void override {
    std::visit(
      ox::match{
        [](const auto&) {},
        [&](bool* v) {
          auto old_v = *v;
          if (UI::property(name.data(), v)) {
            undo_redo_system.set_merge_enabled(false);
            record_change(name, v, old_v);
            undo_redo_system.set_merge_enabled(true);
          }
        },
        [&](c8* v) {
          auto old_v = *v;
          if (UI::property(name.data(), v)) {
            record_change(name, v, old_v);
          }
        },
        [&](i8* v) {
          auto old_v = *v;
          if (UI::property(name.data(), v)) {
            record_change(name, v, old_v);
          }
        },
        [&](u8* v) {
          auto old_v = *v;
          if (UI::property(name.data(), v)) {
            record_change(name, v, old_v);
          }
        },
        [&](i16* v) {
          auto old_v = *v;
          if (UI::property(name.data(), v)) {
            record_change(name, v, old_v);
          }
        },
        [&](u16* v) {
          auto old_v = *v;
          // DecalComponent::layer_mask and LayerComponent::layer, the two layer bitmasks
          const auto is_layer_mask = name == "layer_mask" || name == "layer";
          if (is_layer_mask ? draw_layer_mask(name.data(), v) : UI::property(name.data(), v)) {
            record_change(name, v, old_v);
          }
        },
        [&](i32* v) {
          auto old_v = *v;
          if (UI::property(name.data(), v)) {
            record_change(name, v, old_v);
          }
        },
        [&](u32* v) {
          auto old_v = *v;
          if (UI::property(name.data(), v)) {
            record_change(name, v, old_v);
          }
        },
        [&](i64* v) {
          auto old_v = *v;
          if (UI::property(name.data(), v)) {
            record_change(name, v, old_v);
          }
        },
        [&](u64* v) {
          auto old_v = *v;
          if (UI::property(name.data(), v)) {
            record_change(name, v, old_v);
          }
        },
        [&](f32* v) {
          auto old_v = *v;
          if (UI::property(name.data(), v)) {
            record_change(name, v, old_v);
          }
        },
        [&](f64* v) {
          auto old_v = *v;
          if (UI::property(name.data(), v)) {
            record_change(name, v, old_v);
          }
        },
      },
      primitive
    );
  }

  auto on_string(std::string_view name, const c8** str) -> void override {}

  auto on_enum(std::string_view name, ecs_meta_op_kind_t underlying_kind, flecs::entity_t type, void* ptr)
    -> void override {
    UI::begin_property_grid(name.data(), nullptr);

    auto field_names = std::vector<const char*>{};
    world.entity(type).children([&](flecs::entity e) { field_names.push_back(e.name()); });
    auto current = static_cast<i32*>(ptr);
    ImGui::Combo("##enum_field", current, field_names.data(), static_cast<int>(field_names.size()));
    UI::end_property_grid();
  }

  auto on_entity(std::string_view name, flecs::entity* entity) -> void override {}

  auto on_component(std::string_view name, flecs::id_t* component) -> void override {}

  auto on_struct(std::string_view name, flecs::meta::op_t* ops, i32 op_count, void* base) -> void override {
    if (!name.empty()) {
      if (ops->type == world.entity<glm::vec2>()) {
        auto* v = static_cast<glm::vec2*>(base);
        auto old_v = *v;
        if (UI::draw_vec2_control(name.data(), *v)) {
          record_change(name, v, old_v);
        }
      } else if (ops->type == world.entity<glm::vec3>()) {
        auto* v = static_cast<glm::vec3*>(base);
        auto old_v = *v;
        if (UI::draw_vec3_control(name.data(), *v)) {
          record_change(name, v, old_v);
        }
      } else if (ops->type == world.entity<glm::vec4>()) {
        auto* v = static_cast<glm::vec4*>(base);
        auto old_v = *v;
        if (UI::property_vector(name.data(), *v)) {
          record_change(name, v, old_v);
        }
      } else if (ops->type == world.entity<glm::quat>()) {
        auto* v = static_cast<glm::quat*>(base);

        if (!inspector_panel.euler_cache.has_value()) {
          inspector_panel.euler_cache = glm::degrees(glm::eulerAngles(*v));
        }

        auto old_v = *v;
        if (UI::draw_vec3_control(name.data(), *inspector_panel.euler_cache)) {
          auto old_v_cmd = *v;
          *v = glm::quat(glm::radians(inspector_panel.euler_cache.value()));
          record_change(name, v, old_v_cmd);
        }
      } else {
        UI::text(name, "");
        ImGui::PushID(name.data());
        serialize_ops(ops + 1, op_count - 1, base);
        ImGui::PopID();
      }
    } else {
      // root level serialization
      serialize_ops(ops + 1, op_count - 1, base);
    }
  }

  auto on_opaque_value(
    std::string_view name, flecs::entity_t field_type, void* field_ptr, flecs::entity_t opaque_type, const void* value
  ) -> void override {
    if (flecs::entity(world, field_type).has<AssetRefTag>()) {
      // every handle type is an AssetRef underneath
      auto* ref = static_cast<AssetRef*>(field_ptr);
      auto uuid = ref->uuid();

      UI::end_properties();

      // the helpers count only what they pick. The ref gives back its own reference, because a ref
      // keeps its uuid without holding one when the load failed
      auto is_changed = inspector_panel.draw_asset_field(name, uuid, ref, false);
      is_changed |= inspector_panel.draw_animation_clip_selector(uuid, is_changed);
      if (is_changed) {
        *ref = AssetRef();
        ref->take_over(uuid);
        modified = true;
      }

      inspector_panel.draw_asset_contents(uuid);

      UI::begin_properties();
      return;
    }

    if (field_type != world.entity<UUID>()) {
      return;
    }

    auto* uuid = static_cast<UUID*>(field_ptr);

    // The asset field and whatever editor its asset brings with it are both too tall for a property
    // row, so they go between two property tables rather than inside one.
    UI::end_properties();

    modified |= inspector_panel.draw_asset_field(name, *uuid);
    modified |= inspector_panel.draw_animation_clip_selector(*uuid);
    inspector_panel.draw_asset_contents(*uuid);

    UI::begin_properties();
  }
};

InspectorPanel::InspectorPanel() : EditorPanelState("Inspector", ICON_MDI_INFORMATION, true), scene_(nullptr) {
  auto& event_system = App::get_event_system();
  auto& asset_man = App::mod<AssetManager>();

  auto r = event_system.subscribe<DialogSaveEvent>([&asset_man](const DialogSaveEvent& e) {
    if (!export_asset(asset_man, e.asset_uuid, e.path)) {
      OX_LOG_ERROR("Couldn't save asset {} to {}!", e.asset_uuid.str(), e.path);
      return;
    }

    App::mod<Editor>().thumbnail_manager.invalidate_material(e.asset_uuid);
  });
}

void InspectorPanel::on_render(this InspectorPanel& self, const SwapchainInfo& swapchain_info) {
  auto& editor = App::mod<Editor>();
  self.scene_ = editor.get_selected_scene();

  self.on_begin();

  self.handle_editor_context();

  self.on_end();
}

auto InspectorPanel::handle_editor_context(this InspectorPanel& self) -> void {
  ZoneScoped;

  auto& editor = App::mod<Editor>();
  auto& editor_context = editor.get_context();

  if (editor_context.entity) {
    auto e = editor_context.entity.value();

    if (e != self.last_edited_entity) {
      self.euler_cache.reset();
      // The open picker is identified by the address of a field on the entity that was inspected,
      // which means nothing once a different one is.
      self.asset_picker_field = nullptr;
      self.last_edited_entity = e;
    }

    self.draw_components(e);
  } else if (editor_context.type == EditorContext::Type::Script) {
    if (self.scene_ && editor_context.str.has_value()) {
      draw_scene_script(*self.scene_, editor_context.str.value());
    }
  } else if (editor_context.type == EditorContext::Type::File) {
    if (!editor_context.str.has_value()) {
      return;
    }

    auto& asset_man = App::mod<AssetManager>();

    // Selecting a file is a request to look at the asset inside it, and only the registry can say
    // what that is. Importing registers the file (writing its meta the first time) and hands back
    // the uuid everything else is keyed on; for a file that has been imported already it just
    // resolves. Files of a type the manager does not handle yield nothing, as before.
    auto path = std::filesystem::path(editor_context.str.value());

    // a sidecar is not the asset itself: `foo.png.oxasset` describes `foo.png`, and that is what
    // the inspector should be showing. Assets that own their meta file have nothing to strip.
    if (path.extension() == ".oxasset") {
      auto stripped = path;
      stripped.replace_extension();
      if (std::filesystem::exists(stripped)) {
        path = std::move(stripped);
      }
    }

    if (path != self.resolved_asset_path) {
      self.resolved_asset_path = std::move(path);
      self.resolved_asset_uuid = import_asset(asset_man, self.resolved_asset_path);
      self.asset_picker_field = nullptr;
    }

    if (auto asset = asset_man.get_asset(self.resolved_asset_uuid)) {
      self.draw_asset_info(std::move(asset), self.resolved_asset_path);
    }
  }
}

auto InspectorPanel::draw_material_properties(
  Material* material, const UUID& material_uuid, const std::filesystem::path& default_path
) -> bool {
  if (material_uuid) {
    const auto& window = App::get_window();

    auto uuid_str = fmt::format("UUID: {}", material_uuid.str());
    ImGui::TextUnformatted(uuid_str.c_str());

    const float x = ImGui::GetContentRegionAvail().x / 2;
    const float y = ImGui::GetFrameHeight();

    const auto has_own_file = owns_meta_file(default_path);

    const auto open_save_as_dialog = [&window, &material_uuid, &default_path] {
      pending_save_material_uuid = material_uuid;

      FileDialogFilter dialog_filters[] = {{.name = "Asset (.oxasset)", .pattern = "oxasset"}};
      window.show_dialog({
        .kind = DialogKind::SaveFile,
        .user_data = nullptr,
        .callback =
          [](void*, const c8* const* files, i32) {
            if (!files || !*files || !pending_save_material_uuid) {
              return;
            }

            const auto first_path_cstr = *files;
            const auto first_path_len = std::strlen(first_path_cstr);
            auto path = std::string(first_path_cstr, first_path_len);

            auto& event_system = App::get_event_system();
            auto r = event_system.emit(DialogSaveEvent{pending_save_material_uuid, path});
            if (!r.has_value()) {
              OX_LOG_ERROR("{}", r.error().message());
            }
          },
        .title = "Save material asset file...",
        .default_path = default_path,
        .filters = dialog_filters,
        .multi_select = false,
      });
    };

    auto save_str = fmt::format("{} Save", ICON_MDI_CONTENT_SAVE);
    if (UI::button(save_str.c_str(), {x, y})) {
      if (has_own_file) {
        auto& event_system = App::get_event_system();
        auto r = event_system.emit(DialogSaveEvent{material_uuid, default_path});
        if (!r.has_value()) {
          OX_LOG_ERROR("{}", r.error().message());
        }
      } else {
        open_save_as_dialog();
      }
    }

    if (ImGui::BeginDragDropSource()) {
      std::string path_str = default_path.empty() ? "new_material" : default_path.filename().string();
      auto payload = PayloadData(path_str, material_uuid);
      ImGui::SetDragDropPayload(PayloadData::DRAG_DROP_TARGET, &payload, payload.size());
      ImGui::TextUnformatted(path_str.c_str());
      ImGui::EndDragDropSource();
    }

    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayNormal | ImGuiHoveredFlags_NoSharedDelay)) {
      ImGui::BeginTooltip();
      if (has_own_file) {
        ImGui::Text("Writes the material back to its own asset file.");
      } else {
        ImGui::Text("This material lives inside another asset and asks where to write a copy.");
      }
      ImGui::Text("You can drag&drop this into content window to save a copy.");
      ImGui::EndTooltip();
    }

    ImGui::SameLine();

    auto save_as_str = fmt::format("{} Save As", ICON_MDI_CONTENT_SAVE_EDIT);
    if (UI::button(save_as_str.c_str(), {x, y})) {
      open_save_as_dialog();
    }
  }

  bool dirty = false;

  const auto preset_width = ImGui::GetContentRegionAvail().x / 2.0f;
  if (UI::button("Glass preset", {preset_width, 0.0f})) {
    material->alpha_mode = AlphaMode::Opaque;
    material->shading_model = ShadingModel::Standard;
    material->transmission_factor = 1.0f;
    material->ior = 1.5f;
    material->roughness_factor = 0.05f;
    material->metallic_factor = 0.0f;
    material->thickness_factor = 0.0f;
    material->attenuation_color = {1.0f, 1.0f, 1.0f};
    material->attenuation_distance = 0.0f;
    material->double_sided = true;
    dirty = true;
  }

  ImGui::SameLine();

  if (UI::button("Water preset", {preset_width, 0.0f})) {
    const auto defaults = Material{};
    material->shading_model = ShadingModel::Water;
    material->transmission_factor = 1.0f;
    material->ior = 1.33f;
    material->roughness_factor = 0.02f;
    material->metallic_factor = 0.0f;
    material->attenuation_color = {0.45f, 0.85f, 0.80f};
    material->attenuation_distance = 4.0f;
    material->water_scatter_color = defaults.water_scatter_color;
    material->water_flow = defaults.water_flow;
    material->water_detail_scale = defaults.water_detail_scale;
    material->water_shore_fade = defaults.water_shore_fade;
    dirty = true;
  }

  UI::begin_properties(UI::default_properties_flags);

  const char* alpha_modes[] = {"Opaque", "Mask", "Blend"};
  dirty |= UI::property("Alpha mode", reinterpret_cast<int*>(&material->alpha_mode), alpha_modes, 3);
  if (material->alpha_mode == AlphaMode::Mask) {
    dirty |= UI::property("Alpha cutoff", &material->alpha_cutoff, 0.0f, 1.0f);
  }

  dirty |= UI::property("Two-sided", &material->double_sided);

  const char* samplers[] = {
    "LinearRepeated",
    "LinearClamped",
    "NearestRepeated",
    "NearestClamped",
    "LinearRepeatedAnisotropy",
  };
  dirty |= UI::property("Sampler", reinterpret_cast<int*>(&material->sampling_mode), samplers, 5);

  dirty |= UI::property_vector<glm::vec2>("UV Size", material->uv_size, false, false, nullptr, 0.1f, 0.1f, 10.f);
  dirty |= UI::property_vector<glm::vec2>("UV Offset", material->uv_offset, false, false, nullptr, 0.1f, -10.f, 10.f);

  dirty |= UI::property_vector("Color", material->albedo_color, true, true);

  // draw_material_properties is static (the material browser reaches it without a panel), so the
  // texture picker keeps its own viewer rather than borrowing the inspector's.
  const auto load_callback = [](bool is_srgb) {
    return [is_srgb](const char* label, const UUID& uuid, bool& active) -> UUID {
      memory::ScopedStack stack;

      static auto texture_picker = AssetBrowser{};
      const auto picked = texture_picker.render_picker(
        stack.format_char("Pick {} texture###TexturePicker", label),
        &active,
        AssetType::Texture,
        uuid
      );

      if (!picked || picked->uuid == uuid) {
        return UUID(nullptr);
      }

      // loaded without a reference: the material takes its own when the edit is committed with
      // set_material, which also gives back the old texture's
      if (!App::mod<AssetManager>().load_asset(picked->uuid, TextureLoadInfo{.is_srgb = is_srgb}, false)) {
        return UUID(nullptr);
      }

      return picked->uuid;
    };
  };

  const auto import_callback = [](const std::filesystem::path& path) -> UUID {
    return import_asset(App::mod<AssetManager>(), path);
  };

  const auto texture_slot = [&](const char* label, UUID& uuid, bool is_srgb) -> bool {
    return UI::texture_property(label, uuid, is_srgb, load_callback(is_srgb), import_callback);
  };

  dirty |= texture_slot("Albedo", material->albedo_texture, true);
  dirty |= texture_slot("Normal", material->normal_texture, false);
  dirty |= UI::property("Normal Scale", &material->normal_scale, 0.0f, 4.0f);
  dirty |= UI::property("Flip Normal Y", &material->flip_normal_y, "Enable for DirectX-convention normal maps.");
  dirty |= texture_slot("Emissive", material->emissive_texture, true);
  dirty |= UI::property_vector("Emissive Color", material->emissive_color, true, false);
  dirty |= texture_slot("Metallic Roughness", material->metallic_roughness_texture, false);
  dirty |= UI::property("Roughness Factor", &material->roughness_factor, 0.0f, 1.0f);
  dirty |= UI::property("Metallic Factor", &material->metallic_factor, 0.0f, 1.0f);
  dirty |= texture_slot("Occlusion", material->occlusion_texture, false);
  dirty |= UI::property("Occlusion Strength", &material->occlusion_strength, 0.0f, 1.0f);

  ImGui::SeparatorText("Transmission");
  dirty |= UI::property("Transmission Factor", &material->transmission_factor, 0.0f, 1.0f);
  dirty |= texture_slot("Transmission", material->transmission_texture, false);
  dirty |= UI::property("IOR", &material->ior, 1.0f, 3.0f);
  dirty |= UI::property("Thickness Factor", &material->thickness_factor, 0.0f, 1000.0f);
  dirty |= texture_slot("Thickness", material->thickness_texture, false);
  dirty |= UI::property_vector("Attenuation Color", material->attenuation_color, true, false);
  dirty |= UI::property(
    "Attenuation Distance",
    &material->attenuation_distance,
    0.0f,
    1000.0f,
    "0 means no attenuation"
  );

  const char* shading_models[] = {"Standard", "Water"};
  dirty |= UI::property("Shading model", reinterpret_cast<int*>(&material->shading_model), shading_models, 2);
  if (material->shading_model == ShadingModel::Water) {
    dirty |= UI::property_vector("Water Scatter Color", material->water_scatter_color, true, false);
    dirty |=
      UI::property_vector<glm::vec2>("Water Flow", material->water_flow, false, false, nullptr, 0.01f, -10.0f, 10.0f);
    dirty |= UI::property("Water Detail Scale", &material->water_detail_scale, 0.0f, 100.0f);
    dirty |= UI::property("Water Shore Fade", &material->water_shore_fade, 0.0f, 100.0f);
  }

  UI::end_properties();

  return dirty;
}

void InspectorPanel::draw_component_context_menu(bool& remove_component, flecs::entity entity, flecs::id fid) {
  ZoneScoped;

  memory::ScopedStack stack;
  auto remove_component_txt = stack.format("{} Remove Component", ICON_MDI_MINUS);
  auto reset_component_txt = stack.format("{} Reset Component", ICON_MDI_RELOAD);
  auto copy_component_txt = stack.format("{} Copy Component", ICON_MDI_CONTENT_COPY);
  auto paste_component_txt = stack.format("{} Paste Component", ICON_MDI_CONTENT_PASTE);

  if (fid.is_entity() && scene_ && scene_->component_db.is_component_known(fid)) {
    if (ImGui::MenuItem("Find Entities With This Component")) {
      App::mod<Editor>().editor_panel_registry.get<SceneHierarchyPanel>().find_component(fid.entity());
    }
    ImGui::Separator();
  }

  if (ImGui::MenuItem(remove_component_txt.data())) {
    remove_component = true;
  }
  if (ImGui::MenuItem(reset_component_txt.data())) {
    entity.remove(fid).add(fid);
  }
  if (ImGui::MenuItem(copy_component_txt.data())) {
    component_clipboard.source_entity = entity;
    component_clipboard.component_id = fid;
  }
  if (ImGui::MenuItem(paste_component_txt.data())) {
    if (component_clipboard.is_valid() && component_clipboard.source_entity != entity) {
      auto& editor = App::mod<Editor>();
      auto& undo_redo_system = editor.undo_redo_system;
      undo_redo_system->execute_command<ComponentCopyCommand>(
        component_clipboard.source_entity,
        entity,
        component_clipboard.component_id,
        "Paste Component"
      );
    }
  }
}

void InspectorPanel::draw_components(this InspectorPanel& self, flecs::entity entity) {
  ZoneScoped;

  if (!entity || !self.scene_)
    return;

  auto& editor = App::mod<Editor>();
  auto& undo_redo_system = editor.undo_redo_system;

  const auto add_component_label = ICON_MDI_PLUS " Add";

  ImGui::PushItemWidth(
    ImGui::GetContentRegionAvail().x - (ImGui::CalcTextSize(add_component_label).x + UI::scale(20.0f))
  );
  std::string new_name = entity.name().c_str();
  if (self.rename_entity_)
    ImGui::SetKeyboardFocusHere();
  UI::push_frame_style();
  if (ImGui::InputText("##Tag", &new_name, ImGuiInputTextFlags_EnterReturnsTrue)) {
    entity.set_name(new_name.c_str());
  }
  UI::pop_frame_style();
  ImGui::PopItemWidth();
  ImGui::SameLine();

  if (UI::button(add_component_label)) {
    ImGui::OpenPopup("add_component");
  }

  ImGui::SetNextWindowSizeConstraints({UI::scale(260.0f), 0.0f}, {FLT_MAX, FLT_MAX});
  if (ImGui::BeginPopup("add_component")) {
    draw_add_component_popup(self.scene_->component_db, entity);
    ImGui::EndPopup();
  }

  entity.each([&](flecs::id fid) {
    memory::ScopedStack stack;
    static constexpr ImGuiTreeNodeFlags TREE_FLAGS = ImGuiTreeNodeFlags_DefaultOpen |
                                                     ImGuiTreeNodeFlags_SpanAvailWidth |
                                                     ImGuiTreeNodeFlags_AllowOverlap | ImGuiTreeNodeFlags_Framed |
                                                     ImGuiTreeNodeFlags_FramePadding;
    const float line_height = ImGui::GetFontSize() + GImGui->Style.FramePadding.y * 2.0f;

    auto ty = fid.type_id();
    if (!ty) {
      return;
    }

    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + line_height * 0.25f);

    bool remove_component = false;

    auto component_name = ty.name();
    auto name_cstr = stack.format_char("{} {}:{}", ICON_MDI_VIEW_GRID, component_name.c_str(), fid.raw_id());
    const bool open = ImGui::TreeNodeEx(name_cstr, TREE_FLAGS, "%s", name_cstr);
    if (ImGui::BeginPopupContextItem()) {
      self.draw_component_context_menu(remove_component, entity, fid);
      ImGui::EndPopup();
    }

    ImGui::PushID(name_cstr);
    const float frame_height = ImGui::GetFrameHeight();
    ImGui::SameLine(ImGui::GetContentRegionMax().x - frame_height * 1.2f);
    if (UI::button(ICON_MDI_COG, ImVec2{frame_height * 1.2f, frame_height})) {
      ImGui::OpenPopup("ComponentSettings");
    }

    if (ImGui::BeginPopup("ComponentSettings")) {
      self.draw_component_context_menu(remove_component, entity, fid);
      ImGui::EndPopup();
    }
    ImGui::PopID();

    if (open && fid == entity.world().id<ScriptComponent>()) {
      UI::begin_properties(ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_BordersInnerV);
      draw_script_component(entity);
      UI::end_properties();
      ImGui::TreePop();
    } else if (open && ty.has<flecs::TypeSerializer>()) {
      ImGuiTableFlags properties_flags = ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_BordersInnerV;

      UI::begin_properties(properties_flags);

      auto world = entity.world();
      auto* component = entity.get_mut(fid);
      auto inspector = EntityInspector(world, *undo_redo_system.get(), self, entity, fid, component);
      inspector.serialize(ty, component);
      if (inspector.modified) {
        entity.modified(fid);
      }

      UI::end_properties();

      if (fid == world.id<LayerComponent>()) {
        auto is_parent = false;
        entity.children([&is_parent](flecs::entity) { is_parent = true; });
        static constexpr auto APPLY_LAYER_TOOLTIP = "Copies this layer onto every descendant with a LayerComponent.\n"
                                                    "An imported model keeps each mesh on its own child entity.";
        if (
          is_parent &&
          UI::button(stack.format_char("{} Apply to children", ICON_MDI_FILE_TREE), {}, APPLY_LAYER_TOOLTIP)
        ) {
          auto descendants = ankerl::svector<flecs::entity, 32>{};
          collect_layered_descendants(entity, descendants);

          const auto layer = entity.get<LayerComponent>().layer;
          auto group = undo_redo_system->begin_group("apply layer to children");
          for (const auto child : descendants) {
            const auto old_layer = child.get<LayerComponent>().layer;
            if (old_layer == layer) {
              continue;
            }

            // by value rather than through a pointer into flecs storage, which moves when archetypes change
            group->add_command<LambdaCommand>(
              [child, layer] {
                if (child.is_alive()) {
                  child.set<LayerComponent>({.layer = layer});
                }
              },
              [child, old_layer] {
                if (child.is_alive()) {
                  child.set<LayerComponent>({.layer = old_layer});
                }
              },
              "apply layer"
            );
          }

          undo_redo_system->execute_group(std::move(group));
        }
      }

      if (fid == world.id<ColorGradingComponent>()) {
        static constexpr auto
          NEUTRAL_LUT_TOOLTIP = "Saves a neutral 1024x32 LUT strip into the project's assets.\n"
                                "Paste it into a screenshot of the viewport, grade both together in an image editor,\n"
                                "then crop the strip back out, save it as a PNG and assign it to lut.";
        if (UI::button(stack.format_char("{} Save neutral LUT", ICON_MDI_CONTENT_SAVE), {}, NEUTRAL_LUT_TOOLTIP)) {
          save_neutral_lut();
        }
      }

      ImGui::TreePop();
    }

    if (remove_component) {
      if (fid == entity.world().component<TransformComponent>().type_id()) {
        OX_LOG_ERROR("Can't remove TransformComponent!");
      } else if (fid.is_entity()) {
        undo_redo_system->execute_command<ComponentRemoveCommand>(
          self.scene_,
          entity,
          fid.entity(),
          fmt::format("Remove {}", component_name.c_str())
        );
      } else {
        entity.remove(fid);
      }
    }
  });
}

auto InspectorPanel::draw_asset_field(
  this InspectorPanel& self,
  const std::string_view label,
  UUID& uuid,
  const void* field_id,
  const bool is_previous_counted
) -> bool {
  ZoneScoped;
  memory::ScopedStack stack;

  auto& asset_man = App::mod<AssetManager>();
  auto& editor = App::mod<Editor>();

  auto type = AssetType::None;
  auto registry_path = std::filesystem::path{};
  if (auto asset = asset_man.get_asset(uuid)) {
    type = asset->type;
    registry_path = asset->path;
  }
  const auto picker_type = type != AssetType::None ? type : expected_asset_type(label);
  // The same resolution the browser rows get, so a field and the picker it opens call an asset by
  // the same name instead of the field showing the cache pack.
  const auto path = asset_display_path(uuid, registry_path);
  const auto name = uuid ? asset_display_name(uuid, registry_path) : std::string("None");

  // Putting a model in a scene has to go through Scene::create_model_entity, which builds the
  // entity hierarchy the mesh instances need; pointing a bare uuid field at one would skip that.
  const auto pickable = picker_type != AssetType::Model;
  const auto browse_tooltip = pickable ? "Click to browse, or drop an asset file here"
                                       : "Models are added to the scene from the content browser, not assigned here";

  auto changed = false;
  // whatever this call picks is counted, so a second change in the same call gives that one back
  auto is_counted = is_previous_counted;
  const auto* const field = field_id != nullptr ? field_id : &uuid;

  ImGui::PushID(field);
  ImGui::SeparatorText(stack.format_char("{} {}", asset_type_icon(picker_type), label));

  // Any file dropped here is imported first, so dragging straight from the content browser works
  // even for a file the registry has never seen.
  const auto accept_drop = [&asset_man, &uuid, &changed, &is_counted, pickable] {
    if (!pickable || !ImGui::BeginDragDropTarget()) {
      return;
    }

    if (const ImGuiPayload* imgui_payload = ImGui::AcceptDragDropPayload(PayloadData::DRAG_DROP_SOURCE)) {
      const auto* payload = PayloadData::from_payload(imgui_payload);
      if (
        const auto imported = import_asset(asset_man, payload->get_path()); imported && asset_man.load_asset(imported)
      ) {
        // Must not hold a registry read guard while unloading: unload_asset() takes the registry
        // write lock. unload_asset() no-ops on missing/unloaded assets.
        if (uuid && is_counted) {
          asset_man.unload_asset(uuid);
        }
        uuid = imported;
        changed = true;
        is_counted = true;
      }
    }
    ImGui::EndDragDropTarget();
  };

  const auto preview_size = ImGui::GetFrameHeight() * 2.0f + ImGui::GetStyle().ItemSpacing.y;
  const auto thumbnail = uuid ? editor.thumbnail_manager.get_thumbnail(type, registry_path, uuid) : TextureView{};
  auto browse = false;

  ImGui::BeginDisabled(!pickable);
  if (thumbnail) {
    browse |= UI::image_button("##asset_preview", thumbnail, {preview_size, preview_size});
  } else {
    browse |= UI::button(
      stack.format_char("{}##asset_preview", asset_type_icon(picker_type)),
      {preview_size, preview_size}
    );
  }
  ImGui::EndDisabled();
  UI::tooltip_hover(browse_tooltip);
  accept_drop();

  ImGui::SameLine();

  ImGui::BeginGroup();
  ImGui::TextUnformatted(name.c_str());
  if (uuid) {
    UI::tooltip_hover(stack.format_char("{}\n{}", path.string(), uuid.str()));
  }

  ImGui::BeginDisabled(!pickable);
  browse |= UI::button(stack.format_char("{} Browse", ICON_MDI_MAGNIFY));
  ImGui::EndDisabled();
  UI::tooltip_hover(browse_tooltip);
  accept_drop();

  ImGui::SameLine();

  ImGui::BeginDisabled(!uuid || !pickable);
  if (UI::button(stack.format_char("{} Clear", ICON_MDI_CLOSE))) {
    // The field owns one reference, the same way picking and dropping do, so clearing gives it back.
    if (is_counted) {
      asset_man.unload_asset(uuid);
    }
    uuid = UUID(nullptr);
    changed = true;
  }
  ImGui::EndDisabled();
  ImGui::EndGroup();

  if (browse) {
    self.asset_picker_field = field;
  }

  if (self.asset_picker_field == field) {
    auto open = true;
    const auto picked = self.asset_browser
                          .render_picker(stack.format_char("Pick {}###AssetPicker", label), &open, picker_type, uuid);

    if (picked && picked->uuid != uuid && asset_man.load_asset(picked->uuid)) {
      if (uuid && is_counted) {
        asset_man.unload_asset(uuid);
      }
      uuid = picked->uuid;
      changed = true;
      is_counted = true;
    }

    if (!open) {
      self.asset_picker_field = nullptr;
    }
  }

  ImGui::PopID();

  return changed;
}

auto InspectorPanel::draw_animation_clip_selector(this InspectorPanel& self, UUID& uuid, const bool is_previous_counted)
  -> bool {
  ZoneScoped;
  memory::ScopedStack stack;

  auto& asset_man = App::mod<AssetManager>();

  if (auto asset = asset_man.get_asset(uuid); !asset || asset->type != AssetType::Animation) {
    return false;
  }

  // the picker shows every clip of a model under the same file name, so offer the
  // sibling clips by name instead
  auto siblings = ankerl::svector<std::pair<const c8*, UUID>, 8>();

  // the model's own list is authoritative and in import order, with the registry as a
  // fallback for when the model itself is not loaded
  auto model_animations = model_animation_clips(find_source_model(uuid));
  if (model_animations.empty()) {
    model_animations = sibling_animation_clips(uuid);
  }

  for (const auto& sibling_uuid : model_animations) {
    // the name has to be copied onto the stack while the guard still holds the lock
    const c8* label = nullptr;
    if (auto sibling = asset_man.get_animation(sibling_uuid)) {
      label = stack.null_terminate_cstr(sibling->name);
    }

    if (label == nullptr) {
      continue;
    }

    siblings.emplace_back(label, sibling_uuid);
  }

  if (siblings.size() <= 1) {
    return false;
  }

  // ImGui wants the labels contiguous
  auto sibling_names = ankerl::svector<const c8*, 8>();
  auto selected_clip = 0;
  for (const auto& [label, sibling_uuid] : siblings) {
    if (sibling_uuid == uuid) {
      selected_clip = static_cast<i32>(sibling_names.size());
    }

    sibling_names.emplace_back(label);
  }

  auto chosen = UUID(nullptr);
  UI::begin_properties();
  if (
    UI::property("Clip", &selected_clip, sibling_names.data(), static_cast<i32>(sibling_names.size())) &&
    selected_clip >= 0 && selected_clip < static_cast<i32>(siblings.size())
  ) {
    chosen = siblings[static_cast<usize>(selected_clip)].second;
  }
  UI::end_properties();

  // after every guard is gone, because load and unload take the registry write lock
  if (!chosen || chosen == uuid || !asset_man.load_asset(chosen)) {
    return false;
  }

  if (uuid && is_previous_counted) {
    asset_man.unload_asset(uuid);
  }

  uuid = chosen;
  return true;
}

auto InspectorPanel::draw_asset_contents(this InspectorPanel& self, const UUID& uuid) -> void {
  ZoneScoped;

  auto& asset_man = App::mod<AssetManager>();
  auto& editor = App::mod<Editor>();

  auto asset = asset_man.get_asset(uuid);
  if (!asset) {
    return;
  }

  const auto type = asset->type;
  const auto path = App::get_vfs().to_physical(asset->path);
  const auto material_id = type == AssetType::Material ? asset->material_id : MaterialID::Invalid;
  const auto audio_id = type == AssetType::Audio ? asset->audio_id : AudioID::Invalid;
  const auto skeleton_id = type == AssetType::Skeleton ? asset->skeleton_id : SkeletonID::Invalid;
  const auto animation_id = type == AssetType::Animation ? asset->animation_id : AnimationID::Invalid;
  const auto cinematic_id = type == AssetType::Cinematic ? asset->cinematic_id : CinematicID::Invalid;
  asset.reset();

  switch (type) {
    case AssetType::None   :
    case AssetType::Script : // retired with Lua scripting
    case AssetType::Shader : // TODO: Shaders
    case AssetType::Texture: // TODO: Textures
    case AssetType::Font   : // TODO: Fonts
    case AssetType::Scene  : // TODO: Scenes
    case AssetType::Model  : // nothing to edit on a model itself yet
    case AssetType::Terrain: // TODO: Terrain edits
    case AssetType::UI     : // edited as text
      break;
    case AssetType::Skeleton: {
      if (auto skeleton = asset_man.get_skeleton(skeleton_id)) {
        UI::begin_properties();
        UI::text("Bones", std::to_string(skeleton->bone_count()));
        UI::end_properties();
      }
      break;
    }
    case AssetType::Animation: {
      memory::ScopedStack stack;

      auto duration = 0.0f;
      auto frame_count = 0_u32;
      const c8* clip_name = "";
      if (auto clip = asset_man.get_animation(animation_id)) {
        clip_name = stack.null_terminate_cstr(clip->name);
        duration = clip->duration;
        frame_count = clip->frame_count;
      }

      UI::begin_properties();
      UI::text("Name", clip_name);
      UI::text("Duration", stack.format("{:.2f}s", duration));
      UI::text("Frames", stack.format("{}", frame_count));
      UI::end_properties();

      if (UI::button(ICON_MDI_ANIMATION_PLAY " Preview")) {
        editor.editor_panel_registry.get<AnimationEditorPanel>().open_asset(uuid);
      }
      break;
    }
    case AssetType::Cinematic: {
      memory::ScopedStack stack;

      if (auto cinematic = asset_man.get_cinematic(cinematic_id)) {
        UI::begin_properties();
        UI::text("Name", cinematic->name);
        UI::text("Duration", stack.format("{:.2f}s", cinematic->duration));
        UI::text("Camera tracks", stack.format("{}", cinematic->camera_tracks.size()));
        UI::text("Property tracks", stack.format("{}", cinematic->property_tracks.size()));
        UI::end_properties();
      }

      if (UI::button(ICON_MDI_MOVIE_OPEN " Edit")) {
        editor.editor_panel_registry.get<CinematicEditorPanel>().open_asset(uuid);
      }
      break;
    }
    case AssetType::ParticleSystem: {
      memory::ScopedStack stack;
      if (UI::button(stack.format_char("{} Open Particle Editor", asset_type_icon(type)))) {
        editor.editor_panel_registry.get<ParticleEditorPanel>().open_asset(uuid);
      }
      break;
    }
    case AssetType::Material: {
      ImGui::SeparatorText("Material");
      auto material = asset_man.get_material(material_id);
      if (!material) {
        ImGui::TextUnformatted("Couldn't load material.");
        break;
      }

      // the payload is immutable, so the edit goes into a copy that replaces it, which also marks it
      // dirty and moves the material's texture references over
      auto edited = material.copy();
      material.reset();
      if (draw_material_properties(&edited, uuid, path)) {
        asset_man.set_material(uuid, edited);
        editor.thumbnail_manager.invalidate_material(uuid);
      }
      break;
    }
    case AssetType::Audio: {
      ImGui::SeparatorText("Audio");
      self.draw_audio_asset(path, asset_man.get_audio(audio_id));
      break;
    }
  }
}

auto InspectorPanel::draw_asset_info(
  this InspectorPanel& self, ReadGuard<Asset> asset, const std::filesystem::path& source_path
) -> void {
  ZoneScoped;
  memory::ScopedStack stack;

  auto& editor = App::mod<Editor>();
  auto& asset_man = App::mod<AssetManager>();

  const auto asset_type = asset->type;
  const auto asset_uuid = asset->uuid;
  const auto asset_path = App::get_vfs().to_physical(asset->path);
  asset.reset();

  auto type_str = AssetManager::to_asset_type_sv(asset_type);
  auto uuid_str = asset_uuid.str();
  auto name = source_path.filename().string();
  auto path_str = source_path.string();

  ImGui::SeparatorText(stack.format_char("{} Asset", asset_type_icon(asset_type)));
  ImGui::Indent();

  const auto thumbnail = editor.thumbnail_manager.get_thumbnail(asset_type, asset_path, asset_uuid);
  const auto content_width = ImGui::GetContentRegionAvail().x - ImGui::GetStyle().IndentSpacing;
  if (thumbnail) {
    UI::image(thumbnail, {content_width, content_width});
  } else {
    ImGui::PushFont(nullptr, 32.f);
    ImGui::BeginDisabled();
    ImGui::TextUnformatted(stack.format_char("{} No preview", asset_type_icon(asset_type)));
    ImGui::EndDisabled();
    ImGui::PopFont();
  }

  UI::begin_properties(ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingFixedFit);
  UI::text("Type", type_str);
  UI::input_text("UUID", &uuid_str, ImGuiInputTextFlags_ReadOnly);
  UI::input_text("File", &name, ImGuiInputTextFlags_ReadOnly);
  UI::input_text("Path", &path_str, ImGuiInputTextFlags_ReadOnly);
  UI::end_properties();

  ImGui::Unindent();

  // Selecting a file in the content browser is a request to look at it, so anything it can preview
  // gets loaded here rather than showing an empty editor.
  if (!asset_man.is_loaded(asset_uuid)) {
    asset_man.load_asset(asset_uuid);
  }

  self.draw_asset_contents(asset_uuid);
}

auto InspectorPanel::draw_audio_asset(
  this InspectorPanel& self, const std::filesystem::path& path, AssetView<AudioSource> audio
) -> void {
  ZoneScoped;
  memory::ScopedStack stack;

  if (!audio) {
    ImGui::TextUnformatted("Couldn't load audio.");
    return;
  }

  auto& editor = App::mod<Editor>();
  auto& audio_engine = App::mod<AudioEngine>();
  auto* source = audio->get_source();
  if (source == nullptr) {
    ImGui::TextUnformatted("Couldn't load audio.");
    return;
  }

  const auto length = audio_engine.get_source_length(source);
  auto cursor = audio_engine.get_source_cursor(source);
  const auto playing = audio_engine.is_source_playing(source);

  // The waveform doubles as the seek bar: the whole strip is one item, drawn over by hand so the
  // playhead can sit on top of it.
  const auto width = ImGui::GetContentRegionAvail().x;
  const auto height = UI::scale(64.0f);
  ImGui::InvisibleButton("##waveform", {width, height});
  const auto strip_min = ImGui::GetItemRectMin();
  const auto strip_max = ImGui::GetItemRectMax();

  auto* draw_list = ImGui::GetWindowDrawList();
  if (const auto waveform = editor.thumbnail_manager.get_thumbnail_audio(path)) {
    draw_list->AddImage(App::mod<ImGuiRenderer>().add_image(waveform), strip_min, strip_max);
  } else {
    draw_list->AddRectFilled(strip_min, strip_max, ImGui::GetColorU32(ImGuiCol_FrameBg));
    draw_list->AddText(
      {strip_min.x + ImGui::GetStyle().FramePadding.x, (strip_min.y + strip_max.y) * 0.5f},
      ImGui::GetColorU32(ImGuiCol_TextDisabled),
      editor.thumbnail_manager.thumbnail_unavailable(path) ? "No waveform for this file" : "Generating waveform..."
    );
  }

  if (length > 0.0f && ImGui::IsItemActive()) {
    const auto ratio = std::clamp((ImGui::GetIO().MousePos.x - strip_min.x) / width, 0.0f, 1.0f);
    cursor = ratio * length;
    audio_engine.seek_source(source, cursor);
  }

  if (length > 0.0f) {
    const auto playhead_x = strip_min.x + width * std::clamp(cursor / length, 0.0f, 1.0f);
    draw_list->AddLine(
      {playhead_x, strip_min.y},
      {playhead_x, strip_max.y},
      ImGui::GetColorU32(ImGuiCol_SliderGrabActive),
      UI::scale(2.0f)
    );
  }
  draw_list->AddRect(strip_min, strip_max, ImGui::GetColorU32(ImGuiCol_Border));

  const auto button_size = ImVec2(ImGui::GetFrameHeight() * 1.6f, ImGui::GetFrameHeight());

  if (UI::button(stack.format_char("{}##rewind", ICON_MDI_SKIP_PREVIOUS), button_size, "Back to the start")) {
    audio_engine.seek_source(source, 0.0f);
  }

  ImGui::SameLine();
  if (playing) {
    if (UI::button(stack.format_char("{}##pause", ICON_MDI_PAUSE), button_size, "Pause")) {
      audio_engine.pause_source(source);
    }
  } else {
    // play_source() always rewinds, so resuming a paused sound goes through unpause instead; a
    // finished one still has to be rewound by hand or it resumes at its own end.
    if (UI::button(stack.format_char("{}##play", ICON_MDI_PLAY), button_size, "Play")) {
      if (audio_engine.is_source_at_end(source)) {
        audio_engine.seek_source(source, 0.0f);
      }
      audio_engine.unpause_source(source);
    }
  }

  ImGui::SameLine();
  if (UI::button(stack.format_char("{}##stop", ICON_MDI_STOP), button_size, "Stop")) {
    audio_engine.stop_source(source);
  }

  ImGui::SameLine();
  const auto looping = audio_engine.is_source_looping(source);
  if (
    UI::toggle_button(
      stack.format_char("{}##loop", looping ? ICON_MDI_REPEAT : ICON_MDI_REPEAT_OFF),
      looping,
      button_size
    )
  ) {
    audio_engine.set_source_looping(source, !looping);
  }
  UI::tooltip_hover("Loop the preview");

  ImGui::SameLine();
  ImGui::TextUnformatted(
    stack.format_char("{} / {}", format_timestamp(stack, cursor), format_timestamp(stack, length))
  );

  auto volume = audio_engine.get_source_volume(source);
  ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
  if (ImGui::SliderFloat("##preview_volume", &volume, 0.0f, 1.0f, "Volume %.2f")) {
    audio_engine.set_source_volume(source, volume);
  }
}
} // namespace ox
