#pragma once

#include <atomic>
#include <filesystem>
#include <gir/types.hpp>
#include <glm/gtx/quaternion.hpp>
#include <memory>

#include "Animation/Fwd.hpp"
#include "Core/UUID.hpp"
#include "Render/AccelerationStructure.hpp"
#include "Render/Fwd.hpp"
#include "Scene/SceneGPU.hpp"

// repeating the alias avoids dragging flecs.h into every consumer of this header
namespace flecs {
using entity_t = std::uint64_t;
}

namespace ox {
struct ModelData;

enum class ModelID : u64 { Invalid = std::numeric_limits<u64>::max() };

struct Model {
  using Index = u32;

  struct MeshGroup {
    std::string name = {};
    std::vector<usize> child_indices = {};
    std::vector<usize> mesh_indices = {};
    std::vector<usize> light_indices = {};
    glm::vec3 translation = {0.f, 0.f, 0.f};
    glm::quat rotation = glm::quat::wxyz(1.f, 0.f, 0.f, 0.f);
    glm::vec3 scale = {1.f, 1.f, 1.f};
  };

  // LOD0 triangles kept CPU side, so physics can build a shape. The GPU blob cannot give these back: positions there
  // are quantized, reordered into meshlets, and the buffer is device local. See `collision_mesh`
  struct CollisionMesh {
    std::vector<glm::vec3> positions = {};
    std::vector<u32> indices = {};
  };

  // where the collision triangles of every mesh come from, and the ones decoded so far. Defined in Model.cpp, and
  // shared between copies of a model, so a model that moves keeps its cache
  struct CollisionCache;

  struct IndexRange {
    u64 device_address = 0;
    u32 count = 0;
  };

  enum class LightType { Directional, Spot, Point };

  struct Light {
    std::string name;
    LightType type;
    glm::vec3 color = {1.0f, 1.0f, 1.0f};
    f32 intensity = 1.0f;
    ox::option<f32> range = ox::nullopt;
    ox::option<f32> inner_cone_angle = ox::nullopt;
    ox::option<f32> outer_cone_angle = ox::nullopt;
  };

  std::vector<UUID> textures = {};
  std::vector<UUID> materials = {};
  // nullptr unless the glTF carried a skin, and clips reference the same skeleton asset
  UUID skeleton_uuid = UUID(nullptr);
  std::vector<UUID> animations = {};
  // widest bind-pose reach of any bone, which is what inflates the per-instance culling bounds
  // enough to cover any pose
  f32 max_bone_influence_radius = 0.f;
  std::vector<MeshGroup> mesh_groups = {};
  std::vector<Light> lights = {};
  std::vector<option<u32>> material_indices = {}; // these are per mesh, not per MeshGroup
  // `ModelData::legacy_mesh_indices`: old per-node mesh index -> shared mesh index, empty for identity
  std::vector<u32> legacy_mesh_indices = {};

  // A published model is const, but its meshes stream in after it. These are sized before it is
  // published and never resized; each mesh's entries are written once, by that mesh's upload job,
  // before it sets `mesh_ready[i]`. Read a mesh's entries only after `is_mesh_ready(i)`.
  mutable std::vector<u32> lod0_meshlet_counts = {};
  mutable std::vector<IndexRange> lod0_index_ranges = {};
  mutable std::vector<GPU::Mesh> gpu_meshes = {};
  mutable std::vector<gir::Buffer> gpu_mesh_buffers = {};
  // device address of each mesh's snorm to mesh space affine for its BLAS build, zero on a skinned mesh
  mutable std::vector<u64> blas_transforms = {};
  // what rays are traced against, null until something traces any. Only the main thread touches these, and they may
  // come long after a mesh is ready
  mutable std::vector<AccelerationStructure> mesh_structures = {};
  // set up before the model is published, see `use_in_memory_collision` and `use_pack_collision`
  std::shared_ptr<CollisionCache> collision = {};
  mutable std::vector<std::atomic_flag> mesh_ready = {};
  mutable u32 pending_meshes = 0;

  usize default_scene_index = 0;

  auto is_mesh_ready(this const Model& self, usize mesh_index) -> bool;
  // for the model's last owner, when its storage slot destroys it
  auto destroy_gpu_resources(this const Model& self, RenderContext& render_context) -> void;
  auto is_fully_loaded(this const Model& self) -> bool;

  auto get_mesh_bounds(this const Model& self) -> GPU::MeshBounds;

  // the LOD0 triangles of a mesh, null when it has none to give: no such mesh, no collision source on the model, or
  // a pack mesh that failed to decode (which is logged once). A pack-backed mesh is decoded on its first call and kept,
  // so later calls (from any thread) return the same object. Callers keep the pointer for as long as they read it. The
  // first call of a large mesh reads the pack, so it is not for a frame's hot path
  auto collision_mesh(this const Model& self, usize mesh_index) -> std::shared_ptr<const CollisionMesh>;
  // collision comes from `set_collision_mesh`, for a model built in memory
  auto use_in_memory_collision(this Model& self, usize mesh_count) -> void;
  // stores the triangles of an in-memory mesh. Needs `use_in_memory_collision` first, thread safe
  auto set_collision_mesh(this const Model& self, usize mesh_index, CollisionMesh&& mesh) -> void;
  // collision comes from the pack at `pack_path`, decoded per mesh by `collision_mesh`. `data` is the model as
  // `AssetFile::open_deferred` returned it, `source_hash` is the pack's. A pack recooked since has a different hash,
  // and its meshes are refused
  auto use_pack_collision(
    this Model& self, const ModelData& data, const std::filesystem::path& pack_path, u64 source_hash
  ) -> void;
};

enum struct MeshInstanceID : u64 { Invalid = ~0_u64 };
struct MeshInstance {
  UUID model_uuid = UUID(nullptr);
  usize mesh_node_index = 0;
  UUID material_uuid = UUID(nullptr);
  GPU::TransformID transform_id = GPU::TransformID::Invalid;
  flecs::entity_t animator_entity = 0;
  bool cast_shadows = true;
  u32 layer_mask = 1;
};

} // namespace ox
