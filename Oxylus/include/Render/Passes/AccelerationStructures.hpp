#pragma once

#include <ankerl/svector.h>
#include <ankerl/unordered_dense.h>
#include <gir/types.hpp>
#include <span>
#include <vector>

#include "Core/Option.hpp"
#include "Render/AccelerationStructure.hpp"
#include "Render/Fwd.hpp"

namespace ox {
class Scene;
struct SceneValues;
struct SkinnedMeshInstance;
struct Skinning;

// how many triangles a frame may build structures for
struct TriangleBudget {
  // 0 for no limit
  u64 limit = 0;
  u64 spent = 0;

  // whether `count` more fit, which are spent then. The first ones always do, or a mesh with too many of them would
  // never get a structure
  auto take(this TriangleBudget& self, u64 count) -> bool;
};

// the most detailed LOD of a mesh, by device addresses
struct MeshTriangles {
  // half floats, or snorms that `transform` takes to where they are in the mesh
  u64 vertices = 0;
  // a VkTransformMatrixKHR at a multiple of 16, 0 for none
  u64 transform = 0;
  u64 indices = 0;
  u32 vertex_count = 0;
  u32 index_count = 0;

  auto is_empty(this const MeshTriangles& self) -> bool;
};

// what builds need while they run, each of them in a part of its own
struct ScratchBuffer {
  gir::Buffer buffer = {};
  // where in it the first one starts. Devices want its address to be a multiple of something, which the address of a
  // buffer doesn't have to be, transient ones included
  u64 offset = 0;
  u64 size = 0;

  // room for `needed_size` bytes. Does nothing when there already is, false when out of memory
  auto create(this ScratchBuffer& self, u64 needed_size) -> bool;
  auto destroy(this ScratchBuffer& self) -> void;
};

// where the structure of every mesh in `Scene::gpu_meshes` is, 0 for one that has none. Makes as many of the missing
// ones as `budget` allows, in modules of their own that it waits for. Empty when out of memory or the device failed
auto find_mesh_structures(const Scene& scene, TriangleBudget budget) -> option<std::vector<u64>>;

// a structure for every mesh a skeleton bends, because the one of the mesh only knows how it was made. A new pose only
// refits it, which keeps a tree that was made for another pose. That fits worse every time, so it is made anew
// once in a while
struct SkinnedStructures {
  struct Entry {
    AccelerationStructure structure = {};
    MeshTriangles triangles = {};
    u64 build_scratch_size = 0;
    u64 refit_scratch_size = 0;
    u32 refit_count = 0;
    // nothing may use it before that
    bool is_built = false;
    // whether its mesh moved since it was built or refitted
    bool is_outdated = false;
    bool is_in_scene = false;
  };

  struct Build {
    u32 slot = 0;
    bool is_refit = false;
    u64 scratch_offset = 0;
  };

  // by `SkinnedMeshInstance::mesh_instance_slot`, which stays the same as others come and go
  ankerl::unordered_dense::map<u32, Entry> entries = {};
  // the slots by `GPU::MeshInstance::skinned_instance_index`
  std::vector<u32> slots = {};
  // for the next frame that traces rays
  std::vector<Build> builds = {};
  ScratchBuffer scratch = {};
  // the last frame that did any
  u64 built_frame = 0;

  // follows what changed since the last frame. `skinning` has to know the poses of this one. False when out of memory
  auto update(
    this SkinnedStructures& self,
    std::span<const SkinnedMeshInstance> instances,
    const Skinning& skinning,
    TriangleBudget budget,
    u32 max_refits
  ) -> bool;
  auto destroy(this SkinnedStructures& self) -> void;
};

// the structure of a whole scene, made anew every frame. Only its memory is kept
struct SceneStructure {
  AccelerationStructure structure = {};
  ScratchBuffer scratch = {};
  u32 max_instance_count = 0;

  // room for that many instances. Does nothing when there already is, false when out of memory
  auto create(this SceneStructure& self, u32 instance_count) -> bool;
  auto destroy(this SceneStructure& self) -> void;
};

// what rays can hit in a frame: every opaque mesh that has a structure. Terrain has none
struct TracedScene {
  gir::AccelerationStructure structure = {};
  // the memory of it, and of the skinned ones it points at
  gir::ValueId buffer = gir::ValueId::Invalid;
  ankerl::svector<gir::ValueId, 8> skinned_buffers = {};

  // what a pass has to declare to trace rays, for it to add the rest of what it uses
  auto to_accesses(this const TracedScene& self, gir::Access access) -> ankerl::svector<gir::ResourceAccess, 16>;
};

// brings the skinned ones up to date and builds the structure of the scene. `mesh_structures` has the address of every
// mesh's, 0 for one without. The scene needs instances, and `structure` room for them
auto build_scene_structure(
  gir::Module& module,
  const RenderContext& render_context,
  const SceneStructure& structure,
  SkinnedStructures& skinned,
  const SceneValues& scene,
  std::span<const u64> mesh_structures
) -> TracedScene;
} // namespace ox
