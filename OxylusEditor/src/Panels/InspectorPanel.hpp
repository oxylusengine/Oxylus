#pragma once

#include "Asset/AssetManager.hpp"
#include "AssetManagerPanel.hpp"
#include "Core/UUID.hpp"
#include "EditorPanelState.hpp"

namespace ox {
struct Material;
class Scene;
class InspectorPanel : public EditorPanelState {
public:
  struct DialogSaveEvent {
    UUID asset_uuid = {};
    std::filesystem::path path = {};
  };

  AssetBrowser asset_browser = {};
  option<glm::vec3> euler_cache = nullopt;
  flecs::entity last_edited_entity = flecs::entity::null();

  InspectorPanel();

  auto on_update(this InspectorPanel& self) -> void {}
  auto on_render(this InspectorPanel& self, const SwapchainInfo& swapchain_info) -> void;

  auto handle_editor_context(this InspectorPanel& self) -> void;

  // edits `material`, a copy of the payload the caller commits with AssetManager::set_material
  static auto draw_material_properties(
    Material* material, const UUID& material_uuid, const std::filesystem::path& default_path
  ) -> bool;

  auto draw_components(this InspectorPanel& self, flecs::entity entity) -> void;
  // `source_path` is the file in the project directory, not `Asset::path` -- for anything the
  // importer cooks that one names the `.oxpack` in the editor's cache.
  auto draw_asset_info(this InspectorPanel& self, ReadGuard<Asset> asset, const std::filesystem::path& source_path)
    -> void;

  // One component field holding an asset UUID: preview, name, picker, clear, and drop target.
  // Returns true when it pointed the field somewhere else.
  // `field_id` names the field for the picker when `uuid` is a copy, the field's own address otherwise
  // `expected_type` is what the field holds, None takes any type but a model
  // A new pick takes one reference, and the old one is given back only when `is_previous_counted`
  auto draw_asset_field(
    this InspectorPanel& self,
    std::string_view label,
    UUID& uuid,
    AssetType expected_type,
    const void* field_id = nullptr,
    bool is_previous_counted = true
  ) -> bool;

  // switches an animation field between the clips imported from the same model
  auto draw_animation_clip_selector(this InspectorPanel& self, UUID& uuid, bool is_previous_counted = true) -> bool;

  // Type specific editor for whatever `uuid` names, shown under an asset field and under a file
  // selected in the content browser.
  auto draw_asset_contents(this InspectorPanel& self, const UUID& uuid) -> void;

  auto draw_audio_asset(this InspectorPanel& self, const std::filesystem::path& path, AssetView<AudioSource> audio)
    -> void;

private:
  struct ComponentClipboard {
    flecs::entity source_entity;
    flecs::id_t component_id = 0;

    auto is_valid() const -> bool { return source_entity.is_alive() && component_id != 0; }
  };

  ComponentClipboard component_clipboard = {};

  // Which field's picker is up. One browser is shared by every field, so only one can be open.
  const void* asset_picker_field = nullptr;

  // Resolving a selected file to its asset reads (and the first time writes) a meta file, so the
  // answer is kept until the selection moves off it rather than redone every frame.
  std::filesystem::path resolved_asset_path = {};
  UUID resolved_asset_uuid = UUID(nullptr);

  auto draw_component_context_menu(bool& is_remove_requested, flecs::entity entity, flecs::id id) -> void;

  Scene* scene_;
  bool rename_entity_ = false;
};
} // namespace ox
