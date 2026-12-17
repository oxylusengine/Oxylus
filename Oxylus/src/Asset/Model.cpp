#include "Asset/Model.hpp"

#include <mutex>
#include <shared_mutex>

#include "Asset/AssetFile.hpp"
#include "Render/RenderContext.hpp"
#include "Utils/Log.hpp"

namespace ox {
static_assert(sizeof(glm::vec3) == 3 * sizeof(f32));

// the chunks one pack mesh keeps its collision triangles in
struct CollisionChunks {
  AssetChunk positions = {};
  AssetChunk indices = {};
};

// `meshes` and `failed` are sized once, before the model is published, and `mutex` guards what they hold. The rest is
// written before publishing and only read after, so a decode reads it without a lock. A mesh is decoded outside every
// lock, so two threads that miss together both decode and the first to store wins, which keeps the result one object
// and never holds a lock across file IO
struct Model::CollisionCache {
  std::shared_mutex mutex = {};
  std::vector<std::shared_ptr<const CollisionMesh>> meshes = {};
  // a mesh whose decode failed stays failed, a model is reloaded to retry. Without it a stale pack would be reopened
  // and logged on every call
  std::vector<u8> failed = {};
  // empty for an in-memory model
  std::filesystem::path pack_path = {};
  u64 source_hash = 0;
  std::vector<CollisionChunks> chunks = {};
};

// decodes the collision triangles of mesh `mesh_index` from the pack, which is reopened so no mapping outlives the
// load. A pack recooked since the load has other chunk offsets, so one with another source hash is not read at all
static auto decode_pack_collision(const Model::CollisionCache& cache, usize mesh_index)
  -> option<Model::CollisionMesh> {
  ZoneScoped;

  const auto reader = AssetPackReader::open(cache.pack_path);
  if (!reader) {
    OX_LOG_ERROR("Can't read the collision of mesh {} from '{}': {}", mesh_index, cache.pack_path, reader.error());
    return nullopt;
  }

  if ((*reader)->header().source_hash != cache.source_hash) {
    OX_LOG_ERROR(
      "Can't read the collision of mesh {} from '{}': the pack was cooked again since the model loaded",
      mesh_index,
      cache.pack_path
    );
    return nullopt;
  }

  const auto& chunks = cache.chunks[mesh_index];
  if (chunks.positions.size % sizeof(glm::vec3) != 0 || chunks.indices.size % sizeof(u32) != 0) {
    OX_LOG_ERROR("The collision of mesh {} in '{}' isn't whole vertices and indices", mesh_index, cache.pack_path);
    return nullopt;
  }

  auto collision = Model::CollisionMesh{};
  collision.positions.resize(chunks.positions.size / sizeof(glm::vec3));
  collision.indices.resize(chunks.indices.size / sizeof(u32));
  const auto position_bytes = std::span(
    reinterpret_cast<u8*>(collision.positions.data()),
    collision.positions.size() * sizeof(glm::vec3)
  );
  const auto index_bytes = std::span(
    reinterpret_cast<u8*>(collision.indices.data()),
    collision.indices.size() * sizeof(u32)
  );
  const auto positions_read = (*reader)->read_chunk(chunks.positions, position_bytes);
  const auto indices_read = positions_read ? (*reader)->read_chunk(chunks.indices, index_bytes) : positions_read;
  if (!positions_read || !indices_read) {
    OX_LOG_ERROR(
      "Failed to read the collision of mesh {} from '{}': {}",
      mesh_index,
      cache.pack_path,
      !positions_read ? positions_read.error() : indices_read.error()
    );
    return nullopt;
  }

  // physics builds shapes straight from these, so an index off the end of the positions has to stop here
  for (const auto index : collision.indices) {
    if (index >= collision.positions.size()) {
      OX_LOG_ERROR("The collision of mesh {} in '{}' has an index past its positions", mesh_index, cache.pack_path);
      return nullopt;
    }
  }

  return collision;
}

auto Model::collision_mesh(this const Model& self, usize mesh_index) -> std::shared_ptr<const CollisionMesh> {
  ZoneScoped;

  auto* cache = self.collision.get();
  if (!cache || mesh_index >= cache->meshes.size()) {
    return nullptr;
  }

  {
    auto lock = std::shared_lock(cache->mutex);
    if (cache->meshes[mesh_index]) {
      return cache->meshes[mesh_index];
    }

    // an in-memory mesh that was never set has nothing to decode
    if (cache->failed[mesh_index] != 0 || mesh_index >= cache->chunks.size()) {
      return nullptr;
    }
  }

  auto decoded = decode_pack_collision(*cache, mesh_index);

  auto lock = std::unique_lock(cache->mutex);
  if (cache->meshes[mesh_index]) {
    return cache->meshes[mesh_index];
  }

  if (!decoded) {
    cache->failed[mesh_index] = 1;
    return nullptr;
  }

  cache->meshes[mesh_index] = std::make_shared<const CollisionMesh>(std::move(*decoded));

  return cache->meshes[mesh_index];
}

auto Model::use_in_memory_collision(this Model& self, usize mesh_count) -> void {
  self.collision = std::make_shared<CollisionCache>();
  self.collision->meshes.resize(mesh_count);
  self.collision->failed.assign(mesh_count, 0);
}

auto Model::set_collision_mesh(this const Model& self, usize mesh_index, CollisionMesh&& mesh) -> void {
  auto* cache = self.collision.get();
  if (!cache || mesh_index >= cache->meshes.size()) {
    return;
  }

  auto stored = std::make_shared<const CollisionMesh>(std::move(mesh));
  auto lock = std::unique_lock(cache->mutex);
  cache->meshes[mesh_index] = std::move(stored);
}

auto Model::use_pack_collision(
  this Model& self, const ModelData& data, const std::filesystem::path& pack_path, u64 source_hash
) -> void {
  self.use_in_memory_collision(data.meshes.size());
  self.collision->pack_path = pack_path;
  self.collision->source_hash = source_hash;
  self.collision->chunks.reserve(data.meshes.size());
  for (const auto& mesh : data.meshes) {
    self.collision->chunks.push_back({.positions = mesh.collision_positions_chunk, .indices = mesh.lod0_indices_chunk});
  }
}

auto Model::is_mesh_ready(this const Model& self, usize mesh_index) -> bool {
  if (mesh_index >= self.mesh_ready.size()) {
    return false;
  }

  return self.mesh_ready[mesh_index].test(std::memory_order_acquire);
}

auto Model::destroy_gpu_resources(this const Model& self, RenderContext& render_context) -> void {
  for (const auto blas : self.mesh_blases) {
    if (blas != AccelerationStructureID::Invalid) {
      render_context.destroy_acceleration_structure(blas);
    }
  }

  for (const auto buffer : self.gpu_mesh_buffers) {
    if (buffer != BufferID::Invalid) {
      render_context.destroy_buffer(buffer);
    }
  }
}

auto Model::is_fully_loaded(this const Model& self) -> bool {
  return std::atomic_ref(self.pending_meshes).load(std::memory_order_acquire) == 0;
}

auto Model::get_mesh_bounds(this const Model& self) -> GPU::MeshBounds {
  ZoneScoped;

  if (self.gpu_meshes.empty()) {
    return GPU::MeshBounds{};
  }

  auto global_min = glm::vec3(std::numeric_limits<f32>::max());
  auto global_max = glm::vec3(std::numeric_limits<f32>::lowest());

  auto any_ready = false;
  for (auto mesh_index = 0_sz; mesh_index < self.gpu_meshes.size(); mesh_index++) {
    if (!self.is_mesh_ready(mesh_index)) {
      continue;
    }

    const auto& mesh = self.gpu_meshes[mesh_index];
    any_ready = true;
    auto mesh_min = mesh.bounds.aabb_center - mesh.bounds.aabb_extent * 0.5f;
    auto mesh_max = mesh.bounds.aabb_center + mesh.bounds.aabb_extent * 0.5f;

    global_min = glm::min(global_min, mesh_min);
    global_max = glm::max(global_max, mesh_max);
  }

  if (!any_ready) {
    return GPU::MeshBounds{};
  }

  auto base_bounds = GPU::MeshBounds{};
  base_bounds.aabb_center = (global_min + global_max) * 0.5f;
  base_bounds.aabb_extent = global_max - global_min;

  return base_bounds;
}
} // namespace ox
