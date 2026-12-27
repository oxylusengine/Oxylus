#pragma once

#include <array>
#include <gir/types.hpp>
#include <glm/ext/vector_int2.hpp>
#include <span>
#include <vector>

#include "Asset/Texture.hpp"
#include "Core/Option.hpp"
#include "Render/Fwd.hpp"
#include "Render/GPU/Shared.hpp"

namespace ox {
struct GBuffer;
struct LightValues;
struct SceneLighting;
struct SceneValues;
struct VisBuffer;

// how the shadow of the sun is split into clipmaps, each covering twice the width of the one before
struct SunShadow {
  f32 first_clipmap_width = 10.0f;
  f32 clipmap_selection_bias = -0.5f;

  auto operator==(const SunShadow&) const -> bool = default;
};

// the point or spot light a set of layers belongs to, as it was when they were drawn
struct ShadowSlot {
  // 0 when no light has it
  u64 entity = 0;
  glm::vec3 position = {};
  glm::vec3 direction = {};
  f32 range = 0.0f;
  f32 outer_cone_angle = 0.0f;

  auto operator==(const ShadowSlot&) const -> bool = default;
};

// virtual shadow maps. Every light has far more texels than there is memory for, in pages that only get memory where
// something on screen needs them, and are only drawn again once a caster moved in them.
// passes write all of it, and fog and lighting sample the images last, so every module finds those at `Texture::access`
struct ShadowMaps {
  // a VSMPageMetadata for every page, a layer per clipmap
  Texture sun_pages = {};
  // the same for six faces per point light and then one per spot light, whose mips are pages of a lower resolution
  Texture pointspot_pages = {};
  // the depth in all of them
  Texture physical_pages = {};
  // the page each part of `physical_pages` was given to, ~0 for none
  gir::Buffer page_owners = {};
  // a GPU::VSMMipBias, which every frame leaves for the next one
  gir::Buffer mip_bias = {};

  // what the pages were drawn for
  option<SunShadow> sun = nullopt;
  glm::vec3 sun_direction = {};
  std::array<glm::ivec2, GPU::VSM_MAX_DIRECTIONAL_CLIPMAP_COUNT> clipmap_offsets = {};
  std::array<ShadowSlot, GPU::MAX_SHADOW_POINT_LIGHTS> point_slots = {};
  std::array<ShadowSlot, GPU::MAX_SHADOW_SPOT_LIGHTS> spot_slots = {};
  bool has_pointspot = false;
  // and the frame that did it
  u64 drawn_frame = 0;

  // what changed since then, a bit per slot and the casters that moved or are gone
  u64 moved_point_slots = 0;
  u64 moved_spot_slots = 0;
  std::vector<u32> dirty_mesh_instances = {};
  std::vector<GPU::MeshBounds> removed_mesh_bounds = {};
  // something changed that none of these know about, so no page can be kept
  bool is_stale = true;

  // does nothing when they already exist, false when out of memory
  auto create(this ShadowMaps& self) -> bool;
  auto destroy(this ShadowMaps& self) -> void;

  // gives the most important lights that cast a shadow a slot, and tells them in `GPU::Light::shadow_map_index`
  auto assign_slots(this ShadowMaps& self, SceneLighting& lighting) -> void;
  // once per update of the scene, with what `RendererInstanceUpdateInfo` says
  auto set_changes(
    this ShadowMaps& self, std::span<const u32> dirty_instances, std::span<const GPU::MeshBounds> removed_bounds
  ) -> void;
};

// the shadow maps of this frame, all there to be bound even when nothing casts a shadow
struct ShadowValues {
  gir::ValueId sun_pages = gir::ValueId::Invalid;
  gir::ValueId pointspot_pages = gir::ValueId::Invalid;
  gir::ValueId physical_pages = gir::ValueId::Invalid;
  // a GPU::VirtualClipmap each
  gir::ValueId clipmaps = gir::ValueId::Invalid;
  // a GPU::VSMPointSpotView per layer
  gir::ValueId pointspot_views = gir::ValueId::Invalid;
  GPU::VSMContext sun_context = {};
  bool has_sun = false;
  bool has_pointspot = false;
};

// what lights a scene without shadows
auto create_empty_shadows(gir::Module& module) -> ShadowValues;

// draws the pages that what is on screen needs and `maps` doesn't have yet. `mesh_instances` in `scene` has to be a
// copy of its own, because casters are always drawn at their most detailed LOD. `maps` has to exist, and whatever
// samples the result has to leave the images at `Texture::access`. `transparent_surfaces` are the nearest ones that
// blend or refract. What is behind those makes do with the pages that are there. `froxel_depths` is what
// `find_froxel_depths` returned, or Invalid when no volumetric fog is going to look for the sun
auto draw_shadows(
  gir::Module& module,
  RenderContext& render_context,
  ShadowMaps& maps,
  const SceneLighting& lighting,
  const LightValues& lights,
  const SceneValues& scene,
  const VisBuffer& visbuffer,
  std::span<const VisBuffer> transparent_surfaces,
  const GBuffer& gbuffer,
  gir::ValueId froxel_depths,
  glm::vec3 camera_position
) -> ShadowValues;

// shows the state of the page behind every pixel, for the sun or for a point or spot light that reaches it. The view of
// those is red where a light has no page and leaks, and yellow where it has to do with a coarser one
auto draw_shadow_debug_view(
  gir::Module& module,
  const RenderContext& render_context,
  const ShadowValues& shadows,
  const LightValues& lights,
  gir::ValueId camera_buffer,
  const VisBuffer& visbuffer,
  const GBuffer& gbuffer,
  gir::ValueId target,
  GPU::DebugView view
) -> void;
} // namespace ox
