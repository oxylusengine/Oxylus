#pragma once

#include <functional>
#include <glm/ext/vector_uint4_sized.hpp>
#include <glm/vec2.hpp>
#include <glm/vec3.hpp>
#include <glm/vec4.hpp>
#include <span>

#include "Animation/BoneTransform.hpp"
#include "Asset/AssetFile.hpp"
#include "Core/UUID.hpp"

namespace ox {
// what build_mesh reads, borrowed from whoever owns the arrays. `normals` and `texcoords` may be empty
struct MeshView {
  std::string_view name = {};
  std::span<const glm::vec3> positions = {};
  std::span<const glm::vec3> normals = {};
  std::span<const glm::vec2> texcoords = {};
  std::span<const glm::u16vec4> joints = {};
  std::span<const glm::vec4> weights = {};
  std::span<const u32> indices = {};
};

// Un-indexed attribute arrays straight out of a source file. `normals` and `texcoords` may be empty;
// everything else is required.
struct MeshSource {
  std::string name = {};
  std::vector<glm::vec3> positions = {};
  std::vector<glm::vec3> normals = {};
  std::vector<glm::vec2> texcoords = {};
  // glTF joint slots and their weights, both empty on a static mesh
  std::vector<glm::u16vec4> joints = {};
  std::vector<glm::vec4> weights = {};
  std::vector<u32> indices = {};

  operator MeshView() const;
};

// what turns a primitive's glTF joint slots into skeleton bone indices, empty for a static mesh
struct SkinBinding {
  std::span<const u32> joint_to_bone = {};
  std::span<const BoneTransform> inverse_bind_pose = {};
};

// one mesh of a model made at runtime, `normals` and `texcoords` empty or one per position, `material` names a loaded
// material asset or is null
struct RuntimeMeshSource {
  std::span<const glm::vec3> positions = {};
  std::span<const glm::vec3> normals = {};
  std::span<const glm::vec2> texcoords = {};
  std::span<const u32> indices = {};
  UUID material = UUID(nullptr);
};

// what a build is about to work on, which is all its memory depends on. Known before any of the source is read
struct MeshBuildShape {
  u64 index_count = 0;
  u64 vertex_count = 0;
  bool has_normals = false;
  bool has_texcoords = false;
  bool has_skin = false;
};

struct MeshBuildOptions {
  u32 max_lod_count = GPU::Mesh::MAX_LODS;
  // called each time the build gets past whatever needed the most memory of all that was still ahead of it, with what
  // it can hold from there on, in bytes, the mesh it returns included. That only goes down from one call to the next,
  // and the first is never above `estimate_mesh_build_memory`, so a caller that set that much aside can hand the
  // difference to someone else. Runs on the thread that builds
  std::function<void(u64)> on_memory_bound = {};
};

// the most a `build_mesh` that owns its source keeps alive at once, in bytes, the source included. An upper bound that
// follows what the build and meshoptimizer allocate, so it is tight for a mesh whose vertices are shared and generous
// for one that welds down to far fewer vertices than it came with
auto estimate_mesh_build_memory(const MeshBuildShape& shape, u32 max_lod_count = GPU::Mesh::MAX_LODS) -> u64;

// what the model cook turns a primitive into: quantized vertices, meshlets, up to `max_lod_count` LODs and the
// un-quantized LOD0 triangles physics builds shapes from. nullopt for an empty or malformed source
auto build_mesh(const MeshView& source, const SkinBinding& skin = {}, u32 max_lod_count = GPU::Mesh::MAX_LODS)
  -> option<ModelData::Mesh>;

// the same build for a source nobody else needs: its arrays are freed as soon as they are welded, long before the
// stages that need the most memory
auto build_mesh(MeshSource&& source, const SkinBinding& skin, const MeshBuildOptions& options)
  -> option<ModelData::Mesh>;

// a model of one mesh group holding every mesh, each with a single LOD. A mesh with no triangles is skipped, nullopt
// when none is left or one is malformed
auto build_runtime_model(std::span<const RuntimeMeshSource> meshes) -> option<ModelData>;
} // namespace ox
