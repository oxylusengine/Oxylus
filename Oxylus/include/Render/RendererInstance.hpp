#pragma once

#include <cstdint>
#include <glm/ext/vector_int2.hpp>
#include <glm/ext/vector_uint2.hpp>
#include <span>

#include "Animation/Fwd.hpp"
#include "Asset/Model.hpp"
#include "Core/Option.hpp"
#include "Render/Fwd.hpp"
#include "Render/Passes/DebugShapes.hpp"
#include "Render/Passes/Fog.hpp"
#include "Render/Passes/Lighting.hpp"
#include "Render/Passes/Particles.hpp"
#include "Render/Passes/PostProcess.hpp"
#include "Render/Passes/Shadows.hpp"
#include "Render/Passes/Skinning.hpp"
#include "Render/Passes/Sprites.hpp"
#include "Scene/SceneGPU.hpp"

// repeating the alias avoids dragging flecs.h into every consumer of this header
namespace flecs {
using entity_t = std::uint64_t;
}

namespace ox {
class Scene;
struct RendererCVar;
struct VisBuffer;

// what changed in the scene since the last frame it rendered. The spans are only good during `update`
struct RendererInstanceUpdateInfo {
  u32 mesh_instance_count = 0;
  u32 max_meshlet_instance_count = 0;

  // the mesh and instance arrays are only rebuilt when the instance set changes. The bounds of skinned instances
  // change with their pose, which uploads their entries on their own
  bool meshes_dirty = false;

  std::span<GPU::TransformID> dirty_transform_ids = {};
  std::span<GPU::Transforms> gpu_transforms = {};

  std::span<GPU::Mesh> gpu_meshes = {};
  std::span<GPU::MeshInstance> gpu_mesh_instances = {};
  std::span<u32> dirty_mesh_instance_indices = {};
  // entries appended or moved without a rebuild, uploaded on their own
  std::span<const u32> changed_mesh_instance_indices = {};
  bool is_gpu_meshes_changed = false;

  std::span<const SkinnedMeshInstance> skinned_mesh_instances = {};
  std::span<GPU::SkinningTransform> skinning_transforms = {};
  u32 skinned_vertex_total = 0;

  std::span<GPU::MeshBounds> removed_mesh_bounds = {};
};

// draws one scene. Whatever has to survive a frame lives here, the rest is a transient of the frame's module
class RendererInstance {
public:
  // renders through this entity's camera instead of the scene's own
  flecs::entity_t camera_override = 0;
  // the part of the target the last frame drew into, which the scene's cameras take their aspect from
  glm::uvec2 viewport_size = {};

  explicit RendererInstance(Scene& owner_scene);
  ~RendererInstance();
  RendererInstance(const RendererInstance&) = delete;
  auto operator=(const RendererInstance&) -> RendererInstance& = delete;

  // takes over what the scene changed, once before each `render`
  auto update(this RendererInstance& self, const RendererInstanceUpdateInfo& info, const RendererCVar& cvar) -> void;
  auto render(
    this RendererInstance& self,
    gir::Module& module,
    gir::ValueId target,
    glm::ivec2 viewport_origin,
    glm::ivec2 viewport_size
  ) -> void;

private:
  Scene& scene;

  // the scene as the GPU sees it, only written by the uploads `update` queues
  gir::Buffer meshes_buffer = {};
  gir::Buffer mesh_instances_buffer = {};
  gir::Buffer transforms_buffer = {};
  gir::Buffer previous_transforms_buffer = {};
  u32 mesh_instance_count = 0;
  u32 max_meshlet_instance_count = 0;
  // false until every buffer holds the whole scene, and again once an upload couldn't be made
  bool is_uploaded = false;
  // whether there is anything of that to draw
  bool has_geometry = false;
  // whether any of it may blend with or refract what is behind it
  bool has_blend_materials = false;
  bool has_refractor_materials = false;

  Skinning skinning = {};
  bool has_warned_skinning_memory = false;

  // empty when the scene has no camera to look through
  option<GPU::Camera> camera = nullopt;
  flecs::entity_t camera_entity = 0;
  // whether the camera shows another place than it did last frame, instead of having moved
  bool is_camera_cut = false;
  // what culling looks through, left behind by the camera while the culling frustum is frozen
  GPU::CullCamera cull_camera = {};
  GPU::DebugView debug_view = GPU::DebugView::None;

  // whether what is hidden behind something else is left out
  bool is_culling_occlusion = false;
  // a bit for every meshlet that was visible in the last frame which did
  gir::Buffer meshlet_visibility_buffer = {};
  bool is_meshlet_visibility_cleared = false;

  SceneLighting lighting = {};
  AtmosphereImages atmosphere_images = {};
  bool has_warned_light_limit = false;

  // drawn while `GPU::HeightFog::volumetric_distance` of the camera isn't 0
  VolumetricFog volumetric_fog = {};
  FogHistory fog_history = {};
  bool has_warned_fog_volume_limit = false;

  // made once something in the scene casts a shadow
  ShadowMaps shadow_maps = {};
  bool has_shadows = false;
  bool has_warned_shadow_memory = false;

  // empty while nothing is occluded
  option<GPU::VBGTAOSettings> ambient_occlusion = nullopt;

  Sprites sprites = {};
  // without emitters in a frame that doesn't draw them, and then they stand still
  Particles particles = {};
  bool has_warned_particle_memory = false;

  PostProcess post_process = {};
  // made once a scene has color grading
  ColorGradingLut color_grading_lut = {};
  // empty while the exposure is fixed
  option<GPU::EyeAdaptationSettings> eye_adaptation = nullopt;
  // what `adapt_exposure` keeps, made once a scene asks for it
  gir::Buffer exposure_buffer = {};

  DebugShapes debug_shapes = {};

  auto update_camera(this RendererInstance& self, const RendererCVar& cvar) -> void;
  auto update_lighting(this RendererInstance& self, const RendererCVar& cvar) -> void;
  auto update_fog(this RendererInstance& self) -> void;
  auto update_ambient_occlusion(this RendererInstance& self, const RendererCVar& cvar) -> void;
  auto update_post_process(this RendererInstance& self, const RendererCVar& cvar) -> void;
  auto update_lens_effects(this RendererInstance& self) -> void;
  // has to be ahead of `upload_scene`, as it points the skinned mesh instances of `info` at their vertices
  auto update_skinning(this RendererInstance& self, const RendererInstanceUpdateInfo& info) -> void;
  auto upload_scene(this RendererInstance& self, const RendererInstanceUpdateInfo& info) -> bool;
  auto update_occlusion_culling(this RendererInstance& self, const RendererCVar& cvar) -> void;
  auto update_contact_shadows(this RendererInstance& self, const RendererCVar& cvar) -> void;
  auto update_shadows(this RendererInstance& self, const RendererInstanceUpdateInfo& info, const RendererCVar& cvar)
    -> void;
  auto update_sprites(this RendererInstance& self) -> void;
  auto update_particles(this RendererInstance& self, const RendererCVar& cvar) -> void;
  auto update_debug_shapes(this RendererInstance& self, const RendererCVar& cvar) -> void;
  // the scene itself or the debug view of it, without anything over it. Leaves the depth of what is opaque in
  // `visbuffer`
  auto draw_scene(
    this RendererInstance& self,
    gir::Module& module,
    const GPU::Camera& camera,
    gir::ValueId camera_buffer,
    VisBuffer visbuffer,
    gir::ValueId target
  ) -> void;
};
} // namespace ox
