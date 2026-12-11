#include "Asset/MeshBuilder.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <glm/common.hpp>
#include <glm/ext/vector_int3_sized.hpp>
#include <limits>
#include <meshoptimizer.h>
#include <ranges>
#include <span>
#include <utility>
#include <vector>

#include "Animation/BoneTransform.hpp"

namespace ox {
// copies an array to an already reserved blob offset, the gaps stay zero
template <typename T>
static auto blob_write(std::span<u8> blob, u64 offset, std::span<const T> data) -> void {
  if (!data.empty()) {
    std::memcpy(blob.data() + offset, data.data(), data.size_bytes());
  }
}

// weights of the simplifier's attribute error, one per float of the interleaved normal + uv stream
static constexpr f32 NORMAL_ATTRIBUTE_WEIGHT = 1.0f;
static constexpr f32 TEXCOORD_ATTRIBUTE_WEIGHT = 0.5f;
// how much meshlet grouping favours a tight normal cone over a compact cluster
static constexpr f32 MESHLET_CONE_WEIGHT = 0.25f;

// gathers a vertex stream through a remap table, entries of ~0u are vertices nothing refers to
template <typename T>
static auto remap_stream(std::span<const T> source, std::span<const u32> remap, usize vertex_count) -> std::vector<T> {
  auto result = std::vector<T>(vertex_count);
  meshopt_remapVertexBuffer(result.data(), source.data(), source.size(), sizeof(T), remap.data());

  return result;
}

// area weighted vertex normals. vertices that share a position (split by a uv seam in the source) share one normal,
// so the shading doesn't crack along the seam. a vertex whose triangles have no area gets +Y
static auto generate_smooth_normals(std::span<const glm::vec3> positions, std::span<const u32> indices)
  -> std::vector<glm::vec3> {
  auto shadow = std::vector<u32>(indices.size());
  meshopt_generateShadowIndexBuffer(
    shadow.data(),
    indices.data(),
    indices.size(),
    positions.data(),
    positions.size(),
    sizeof(glm::vec3),
    sizeof(glm::vec3)
  );

  // the first vertex at each position stands for all of them
  auto canonical = std::vector<u32>(positions.size());
  for (auto i = 0_u32; i < canonical.size(); i++) {
    canonical[i] = i;
  }

  for (auto i = 0_sz; i < indices.size(); i++) {
    canonical[indices[i]] = shadow[i];
  }

  auto accumulated = std::vector<glm::vec3>(positions.size(), glm::vec3(0.0f));
  for (auto i = 0_sz; i + 2 < indices.size(); i += 3) {
    const auto& p0 = positions[indices[i]];
    // the cross product's length is twice the triangle's area, which is the weight
    const auto face = glm::cross(positions[indices[i + 1]] - p0, positions[indices[i + 2]] - p0);
    accumulated[shadow[i]] += face;
    accumulated[shadow[i + 1]] += face;
    accumulated[shadow[i + 2]] += face;
  }

  auto normals = std::vector<glm::vec3>(positions.size());
  for (auto i = 0_sz; i < normals.size(); i++) {
    const auto& sum = accumulated[canonical[i]];
    const auto length = glm::length(sum);
    normals[i] = std::isfinite(length) && length > 1e-30f ? sum / length : glm::vec3(0.0f, 1.0f, 0.0f);
  }

  return normals;
}

// snorm16 step count: the stored integer 32767 is the top of the bounds and -32767 the bottom
static constexpr f32 POSITION_SNORM_SCALE = 32767.0f;

// the GPU and the BLAS build decode these as `centre + snorm * half_extent`, so both come from the one pair of floats
// the mesh stores. A flat axis has no half extent to divide by and keeps the centre exactly
static auto quantize_position(const glm::vec3& position, const glm::vec3& center, const glm::vec3& half_extent)
  -> glm::u16vec4 {
  auto quantized = glm::u16vec4(0, 0, 0, 0);
  for (auto axis = 0; axis < 3; axis++) {
    const auto normalized = half_extent[axis] > 0.0f ? (position[axis] - center[axis]) / half_extent[axis] : 0.0f;
    quantized[axis] = static_cast<u16>(static_cast<i16>(meshopt_quantizeSnorm(normalized, 16)));
  }

  return quantized;
}

// a meshlet's box as a snorm16 centre and half extent of the mesh's half extent, rounded outwards so the decoded box
// holds the true one and every decoded vertex of the meshlet
static auto quantize_meshlet_box(
  const glm::vec3& box_min,
  const glm::vec3& box_max,
  const glm::i16vec3& vertex_min,
  const glm::i16vec3& vertex_max,
  const glm::vec3& center,
  const glm::vec3& half_extent,
  GPU::MeshletBounds& bounds
) -> void {
  for (auto axis = 0; axis < 3; axis++) {
    auto low = 0;
    auto high = 0;
    if (half_extent[axis] > 0.0f) {
      const auto scale = static_cast<f64>(POSITION_SNORM_SCALE) / static_cast<f64>(half_extent[axis]);
      low = static_cast<int>(std::floor((static_cast<f64>(box_min[axis]) - static_cast<f64>(center[axis])) * scale));
      high = static_cast<int>(std::ceil((static_cast<f64>(box_max[axis]) - static_cast<f64>(center[axis])) * scale));
    }

    low = std::clamp(std::min(low, static_cast<int>(vertex_min[axis])), -32767, 32767);
    high = std::clamp(std::max(high, static_cast<int>(vertex_max[axis])), -32767, 32767);
    // the arithmetic shift floors, and the half extent below makes up whatever that rounds off
    const auto middle = (low + high) >> 1;
    bounds.aabb_center[axis] = static_cast<u16>(static_cast<i16>(middle));
    bounds.aabb_extent[axis] = static_cast<u16>(std::max(middle - low, high - middle));
  }
}

// everything one LOD contributes to the blob besides its LOD0-only index list
struct BuiltLod {
  std::vector<GPU::Meshlet> meshlets = {};
  std::vector<GPU::MeshletBounds> meshlet_bounds = {};
  std::vector<u8> local_triangle_indices = {};
  std::vector<u32> indirect_vertex_indices = {};
};

MeshSource::operator MeshView() const {
  return MeshView{
    .name = name,
    .positions = positions,
    .normals = normals,
    .texcoords = texcoords,
    .joints = joints,
    .weights = weights,
    .indices = indices,
  };
}

// bytes one vertex takes in the float streams a source comes with
static auto source_vertex_bytes(const MeshBuildShape& shape) -> u64 {
  return sizeof(glm::vec3) + (shape.has_normals ? sizeof(glm::vec3) : 0_u64) +
         (shape.has_texcoords ? sizeof(glm::vec2) : 0_u64) +
         (shape.has_skin ? sizeof(glm::u16vec4) + sizeof(glm::vec4) : 0_u64);
}

// and in the quantized streams that reach the blob
static auto quantized_vertex_bytes(const MeshBuildShape& shape) -> u64 {
  return sizeof(glm::u16vec4) + sizeof(u32) + (shape.has_texcoords ? sizeof(glm::u16vec2) : 0_u64) +
         (shape.has_skin ? sizeof(glm::u16vec4) * 2 : 0_u64);
}

// floats a vertex gives the simplifier besides its position, none when there is no second LOD to make
static auto attribute_float_count(const MeshBuildShape& shape, u32 lod_limit) -> u64 {
  if (lod_limit <= 1) {
    return 0;
  }

  return 3_u64 + (shape.has_texcoords ? 2_u64 : 0_u64);
}

// The functions below follow what meshoptimizer allocates, array by array, so they have to be read again when its
// version moves.
//
// meshopt_generateVertexRemapMulti and meshopt_generateShadowIndexBuffer: a remap entry a vertex, and a hash table of
// 4 byte slots that is the next power of two above 1.25 slots a vertex
constexpr static auto WELD_BYTES_PER_VERTEX = 14_u64;

// meshopt_optimizeVertexCache: triangle adjacency (an entry an index, a count and an offset a vertex), a score a
// vertex, a score and a flag a triangle
static auto vertex_cache_bytes(u64 index_count, u64 vertex_count) -> u64 {
  return index_count * 4 + (index_count / 3) * 5 + vertex_count * 12;
}

// meshopt_simplifyWithAttributes: edge adjacency (8 an index, an offset a vertex) and a collapse candidate with its
// sort slot (16) for every edge, which is one an index when no two triangles share an edge. A vertex has its position
// remap, wedge, loop, loopback and collapse remap (4 each), its kind and lock (1 each), its rescaled position and its
// quadric, and with attributes their rescaled copy, another quadric and a gradient per attribute
static auto simplify_bytes(u64 index_count, u64 vertex_count, u64 attribute_count) -> u64 {
  const auto per_vertex = 82_u64 + (attribute_count != 0 ? 44_u64 + attribute_count * 20 : 0_u64);

  return index_count * 24 + vertex_count * per_vertex;
}

// the first LOD that is simplified as a sparse list. the one before it reads LOD0, which touches every vertex
constexpr static auto FIRST_SPARSE_LOD = 2_u32;

// the same with meshopt_SimplifySparse: every table above is sized for the `used_vertex_count` vertices the list
// touches instead of all of them, and what it costs is a bit a vertex to find those and a remap entry for each. The
// hash table it renumbers them with is gone before the tables are made and is smaller than they are
static auto sparse_simplify_bytes(u64 index_count, u64 used_vertex_count, u64 vertex_count, u64 attribute_count)
  -> u64 {
  return simplify_bytes(index_count, used_vertex_count, attribute_count) + used_vertex_count * 4 +
         (vertex_count + 7) / 8;
}

static auto meshlet_count_bound(u64 index_count) -> u64 {
  // whole triangles, a source that has not been checked yet may not be
  return meshopt_buildMeshletsBound(
    ((index_count + 2) / 3) * 3,
    GPU::Mesh::MAX_MESHLET_INDICES,
    GPU::Mesh::MAX_MESHLET_PRIMITIVES
  );
}

// meshopt_buildMeshlets: the three arrays it fills, which have to be sized for the worst case, then its triangle
// adjacency, a cone, a kd tree index, two kd tree nodes and a flag a triangle, and a slot a vertex
static auto meshlet_build_bytes(u64 index_count, u64 vertex_count) -> u64 {
  const auto outputs = meshlet_count_bound(index_count) *
                       (sizeof(meshopt_Meshlet) + GPU::Mesh::MAX_MESHLET_INDICES * sizeof(u32) +
                        GPU::Mesh::MAX_MESHLET_PRIMITIVES * 3);

  return outputs + index_count * 4 + (index_count / 3) * 45 + vertex_count * 10;
}

// the most a LOD's meshlet arrays can come to once they are trimmed: a local corner an index, and an indirect vertex
// an index when no two triangles of a meshlet share a vertex
static auto meshlet_output_bound(u64 index_count) -> u64 {
  return index_count * 5 + meshlet_count_bound(index_count) * (sizeof(GPU::Meshlet) + sizeof(GPU::MeshletBounds) + 3);
}

// how far a build's LOD chain has come, which is what bounds the memory the rest of it needs
struct LodProgress {
  // index counts of the LODs that have their triangles, LOD0 first
  std::array<u64, GPU::Mesh::MAX_LODS> index_counts = {};
  // and how many vertices each of those lists touches, never more than the one before it does
  std::array<u64, GPU::Mesh::MAX_LODS> vertex_counts = {};
  u32 listed_count = 1;
  // more simplification may follow
  bool is_simplifying = true;
  // LODs whose meshlets are built, and what their arrays came to
  u32 built_count = 0;
  u64 built_bytes = 0;
};

// what the simplifier is handed for the next LOD: half the triangles, as whole triangles
static auto lod_target_index_count(u64 index_count) -> u64 { return ((index_count + 5) / 6) * 3; }

// the most everything from the LOD chain on keeps alive, given how far the chain is. LODs that are not simplified yet
// are taken at their largest, a result over 1.5 times its target is rejected
static auto lod_stages_bytes(const MeshBuildShape& shape, u32 lod_limit, const LodProgress& progress) -> u64 {
  const auto vertex_count = shape.vertex_count;
  const auto attribute_count = attribute_float_count(shape, lod_limit);
  // every stage has LOD0's index list, the float positions and the quantized streams
  const auto base = progress.index_counts[0] * sizeof(u32) +
                    vertex_count * (sizeof(glm::vec3) + quantized_vertex_bytes(shape));

  auto index_counts = progress.index_counts;
  auto vertex_counts = progress.vertex_counts;
  auto listed_count = glm::max(progress.listed_count, 1_u32);
  auto peak = 0_u64;
  if (progress.is_simplifying) {
    // the lists of every LOD but the first are kept until their meshlets are built, which is after the last
    // simplification
    auto lists = 0_u64;
    for (auto lod_index = 1_u32; lod_index < listed_count; lod_index++) {
      lists += index_counts[lod_index] * sizeof(u32);
    }

    for (auto lod_index = listed_count; lod_index < lod_limit; lod_index++) {
      const auto input_count = index_counts[lod_index - 1];
      const auto input_vertex_count = std::min<u64>(vertex_counts[lod_index - 1], vertex_count);
      const auto simplifier = lod_index >= FIRST_SPARSE_LOD
                                ? sparse_simplify_bytes(input_count, input_vertex_count, vertex_count, attribute_count)
                                : simplify_bytes(input_count, vertex_count, attribute_count);
      const auto stage = base + vertex_count * attribute_count * sizeof(f32) + lists + input_count * sizeof(u32) +
                         simplifier;
      peak = std::max<u64>(peak, stage);

      const auto target = lod_target_index_count(input_count);
      const auto result_bound = ((std::min<u64>(input_count, target + target / 2) + 2) / 3) * 3;
      if (result_bound < 6 || result_bound >= input_count) {
        break;
      }

      index_counts[lod_index] = result_bound;
      // a simplified list only has vertices the list it came from had
      vertex_counts[lod_index] = std::min<u64>(input_vertex_count, result_bound);
      lists += result_bound * sizeof(u32);
      listed_count = lod_index + 1;
    }
  }

  auto lists_ahead = 0_u64;
  for (auto lod_index = glm::max(progress.built_count, 1_u32); lod_index < listed_count; lod_index++) {
    lists_ahead += index_counts[lod_index] * sizeof(u32);
  }

  auto held = progress.built_bytes;
  for (auto lod_index = progress.built_count; lod_index < listed_count; lod_index++) {
    const auto index_count = index_counts[lod_index];
    auto work = meshlet_build_bytes(index_count, vertex_count);
    if (lod_index != 0) {
      // the list is traded for its cache ordered copy before the meshlets are built
      lists_ahead -= index_count * sizeof(u32);
      work = std::max<u64>(
        index_count * sizeof(u32) * 2 + vertex_cache_bytes(index_count, vertex_count),
        index_count * sizeof(u32) + work
      );
    }

    peak = std::max<u64>(peak, base + lists_ahead + held + work);
    held += meshlet_output_bound(index_count);
  }

  // the blob is filled from the arrays while they are still there, and the collision positions are a second copy of
  // the float ones
  const auto blob = vertex_count * quantized_vertex_bytes(shape) + index_counts[0] * sizeof(u32) + held +
                    GPU::Mesh::MAX_LODS * sizeof(GPU::MeshLOD) + 256;

  return std::max<u64>(peak, blob * 2 + vertex_count * sizeof(glm::vec3) * 2);
}

// the most a build keeps alive once its source is welded and gone, `shape` being what the weld left
static auto welded_stages_bytes(const MeshBuildShape& shape, u32 lod_limit) -> u64 {
  const auto index_bytes = shape.index_count * sizeof(u32);
  const auto vertex_count = shape.vertex_count;
  // normals exist from here on, generated when the source had none
  const auto float_vertex_bytes = source_vertex_bytes(shape) + (shape.has_normals ? 0_u64 : sizeof(glm::vec3));

  auto peak = 0_u64;
  if (!shape.has_normals) {
    // the index list and its shadow, the streams, and a canonical vertex, a sum and a normal a vertex
    const auto generated = sizeof(u32) + sizeof(glm::vec3) * 2;
    peak = index_bytes * 2 + vertex_count * (source_vertex_bytes(shape) + generated + WELD_BYTES_PER_VERTEX);
  }

  // the index list and its cache ordered copy. the fetch pass after it needs less: a remap and one stream's copy
  const auto cache = index_bytes * 2 + vertex_count * float_vertex_bytes +
                     vertex_cache_bytes(shape.index_count, vertex_count);
  // every float stream, the simplifier's attributes and the quantized streams at once
  const auto quantize = index_bytes + vertex_count * (float_vertex_bytes + quantized_vertex_bytes(shape) +
                                                      attribute_float_count(shape, lod_limit) * sizeof(f32));
  const auto progress = LodProgress{.index_counts = {shape.index_count}, .vertex_counts = {shape.vertex_count}};

  return std::max<u64>(
    std::max<u64>(peak, cache),
    std::max<u64>(quantize, lod_stages_bytes(shape, lod_limit, progress))
  );
}

auto estimate_mesh_build_memory(const MeshBuildShape& shape, u32 max_lod_count) -> u64 {
  const auto lod_limit = glm::min(max_lod_count, GPU::Mesh::MAX_LODS);
  // the source, the welded copy of it and of its index list, and the weld's own tables
  const auto source = shape.index_count * sizeof(u32) + shape.vertex_count * source_vertex_bytes(shape);
  const auto weld = source * 2 + shape.vertex_count * WELD_BYTES_PER_VERTEX;

  return std::max<u64>(weld, welded_stages_bytes(shape, lod_limit));
}

// TEMP-PROBE begin
extern "C" {
__declspec(dllimport) void* __stdcall VirtualAlloc(void*, unsigned long long, unsigned long, unsigned long);
__declspec(dllimport) int __stdcall VirtualFree(void*, unsigned long long, unsigned long);
__declspec(dllimport) int __stdcall VirtualProtect(void*, unsigned long long, unsigned long, unsigned long*);
}
static void* probe_alloc(size_t size) {
  constexpr auto PAGE = 4096_sz;
  const auto body = (size + PAGE - 1) / PAGE * PAGE;
  // a 16 byte header page in front keeps the base, a no-access page sits right after the last byte
  auto* base = static_cast<u8*>(VirtualAlloc(nullptr, PAGE + body + PAGE, 0x3000, 0x04));
  if (base == nullptr) {
    std::abort();
  }
  auto old = 0ul;
  VirtualProtect(base + PAGE + body, PAGE, 0x01, &old);
  auto* user = base + PAGE + body - size;
  std::memcpy(base, &user, sizeof(user));
  // the slack in front of the block, checked on free
  std::memset(base + PAGE, 0xA5, body - size);
  std::memcpy(base + 8, &size, sizeof(size));
  return user;
}
static void probe_free(void* pointer) {
  if (pointer == nullptr) {
    return;
  }
  constexpr auto PAGE = 4096_sz;
  auto* user = static_cast<u8*>(pointer);
  auto* first = reinterpret_cast<u8*>(reinterpret_cast<usize>(user) / PAGE * PAGE);
  // the base is the page before the first body page, walk back until the header names this block
  auto* base = first - PAGE;
  auto size = 0_sz;
  std::memcpy(&size, base + 8, sizeof(size));
  const auto body = (size + PAGE - 1) / PAGE * PAGE;
  for (auto* slack = base + PAGE; slack < user; slack++) {
    if (*slack != 0xA5) {
      std::fprintf(stderr, "PROBE: underflow before a meshopt block of %zu bytes\n", size);
      std::fflush(stderr);
      std::abort();
    }
  }
  (void)body;
  VirtualFree(base, 0, 0x8000);
}
struct ProbeInstall {
  ProbeInstall() { meshopt_setAllocator(probe_alloc, probe_free); }
};
static ProbeInstall probe_install;
// TEMP-PROBE end

// how many of `vertex_count` vertices a triangle list touches
static auto count_used_vertices(std::span<const u32> indices, usize vertex_count) -> u64 {
  ZoneScoped;

  // a bit a vertex, as large as the mesh is, so not something for the scratch stack
  auto is_used = std::vector<u8>((vertex_count + 7) / 8, 0_u8);
  auto used_count = 0_u64;
  for (const auto index : indices) {
    auto& bits = is_used[index / 8];
    const auto bit = static_cast<u8>(1_u32 << (index % 8));
    used_count += (bits & bit) == 0 ? 1 : 0;
    bits |= bit;
  }

  return used_count;
}

// `owned` is the source `source` views when the build may free it, null when it is someone else's
static auto build_mesh_from(
  const MeshView& source, MeshSource* owned, const SkinBinding& skin, const MeshBuildOptions& options
) -> option<ModelData::Mesh> {
  ZoneScoped;

  if (source.positions.empty() || source.indices.empty()) {
    return nullopt;
  }

  // The project scan compiles every model it finds, so a malformed primitive has to be rejected
  // here rather than reaching meshoptimizer, which only asserts about it in debug builds.
  if (source.indices.size() % 3 != 0) {
    return nullopt;
  }

  if (std::ranges::any_of(source.indices, [&](u32 index) { return index >= source.positions.size(); })) {
    return nullopt;
  }

  const auto has_normals = source.normals.size() == source.positions.size();
  const auto has_texcoords = source.texcoords.size() == source.positions.size();
  const auto has_skin = !skin.joint_to_bone.empty() && source.joints.size() == source.positions.size() &&
                        source.weights.size() == source.positions.size();
  const auto lod_limit = glm::min(options.max_lod_count, GPU::Mesh::MAX_LODS);

  // what the caller was last told, it only ever hears a lower one
  auto memory_bound = std::numeric_limits<u64>::max();
  const auto lower_memory_bound = [&options, &memory_bound](u64 bytes) {
    if (options.on_memory_bound && bytes < memory_bound) {
      memory_bound = bytes;
      options.on_memory_bound(bytes);
    }
  };

  // weld every vertex that matches in all the streams the source has, which also gives a primitive that came in
  // without an index buffer a real one, so it can be simplified
  auto indices = std::vector<u32>(source.indices.size());
  auto positions = std::vector<glm::vec3>();
  auto normals = std::vector<glm::vec3>();
  auto texcoords = std::vector<glm::vec2>();
  auto joints = std::vector<glm::u16vec4>();
  auto weights = std::vector<glm::vec4>();
  {
    auto streams = std::array<meshopt_Stream, 5>{};
    auto stream_count = 0_sz;
    streams[stream_count++] = {source.positions.data(), sizeof(glm::vec3), sizeof(glm::vec3)};
    if (has_normals) {
      streams[stream_count++] = {source.normals.data(), sizeof(glm::vec3), sizeof(glm::vec3)};
    }

    if (has_texcoords) {
      streams[stream_count++] = {source.texcoords.data(), sizeof(glm::vec2), sizeof(glm::vec2)};
    }

    if (has_skin) {
      streams[stream_count++] = {source.joints.data(), sizeof(glm::u16vec4), sizeof(glm::u16vec4)};
      streams[stream_count++] = {source.weights.data(), sizeof(glm::vec4), sizeof(glm::vec4)};
    }

    auto weld_remap = std::vector<u32>(source.positions.size());
    const auto unique_count = meshopt_generateVertexRemapMulti(
      weld_remap.data(),
      source.indices.data(),
      source.indices.size(),
      source.positions.size(),
      streams.data(),
      stream_count
    );

    meshopt_remapIndexBuffer(indices.data(), source.indices.data(), source.indices.size(), weld_remap.data());
    positions = remap_stream(source.positions, weld_remap, unique_count);
    if (has_normals) {
      normals = remap_stream(source.normals, weld_remap, unique_count);
    }

    if (has_texcoords) {
      texcoords = remap_stream(source.texcoords, weld_remap, unique_count);
    }

    if (has_skin) {
      joints = remap_stream(source.joints, weld_remap, unique_count);
      weights = remap_stream(source.weights, weld_remap, unique_count);
    }
  }

  // the only thing read from the source past this point is its name, which stays
  const auto name = source.name;
  if (owned != nullptr) {
    std::vector<glm::vec3>().swap(owned->positions);
    std::vector<glm::vec3>().swap(owned->normals);
    std::vector<glm::vec2>().swap(owned->texcoords);
    std::vector<glm::u16vec4>().swap(owned->joints);
    std::vector<glm::vec4>().swap(owned->weights);
    std::vector<u32>().swap(owned->indices);
  }

  // what the stages below are sized by, the welded vertex count is often far under the source's
  const auto shape = MeshBuildShape{
    .index_count = indices.size(),
    .vertex_count = positions.size(),
    .has_normals = has_normals,
    .has_texcoords = has_texcoords,
    .has_skin = has_skin,
  };
  if (owned != nullptr) {
    lower_memory_bound(welded_stages_bytes(shape, lod_limit));
  }

  // done after the weld, on fewer vertices that are already split exactly where the uvs differ. the shadow index
  // merges those seam vertices by position again, so each one still gets the full normal of its position. generating
  // before the weld would only have meant more work, and a generated normal can't be a weld key anyway
  if (!has_normals) {
    normals = generate_smooth_normals(positions, indices);
  }

  // the cache pass comes first and the fetch pass orders the vertices by the order that leaves, the reverse would
  // optimise the fetch for triangles the cache pass then moves around
  {
    auto cache_indices = std::vector<u32>(indices.size());
    meshopt_optimizeVertexCache(cache_indices.data(), indices.data(), indices.size(), positions.size());

    auto fetch_remap = std::vector<u32>(positions.size());
    const auto vertex_total = meshopt_optimizeVertexFetchRemap(
      fetch_remap.data(),
      cache_indices.data(),
      cache_indices.size(),
      positions.size()
    );

    meshopt_remapIndexBuffer(indices.data(), cache_indices.data(), cache_indices.size(), fetch_remap.data());
    cache_indices = {};

    positions = remap_stream<glm::vec3>(positions, fetch_remap, vertex_total);
    normals = remap_stream<glm::vec3>(normals, fetch_remap, vertex_total);
    if (has_texcoords) {
      texcoords = remap_stream<glm::vec2>(texcoords, fetch_remap, vertex_total);
    }

    if (has_skin) {
      joints = remap_stream<glm::u16vec4>(joints, fetch_remap, vertex_total);
      weights = remap_stream<glm::vec4>(weights, fetch_remap, vertex_total);
    }
  }

  const auto vertex_count = static_cast<u32>(positions.size());

  // normals and uvs as one stream for the simplifier, only worth having when there is a second LOD to make
  const auto attribute_count = 3_sz + (has_texcoords ? 2_sz : 0_sz);
  const auto attribute_weights = std::array<f32, 5>{
    NORMAL_ATTRIBUTE_WEIGHT,
    NORMAL_ATTRIBUTE_WEIGHT,
    NORMAL_ATTRIBUTE_WEIGHT,
    TEXCOORD_ATTRIBUTE_WEIGHT,
    TEXCOORD_ATTRIBUTE_WEIGHT,
  };
  auto attributes = std::vector<f32>();
  if (lod_limit > 1) {
    attributes.resize(vertex_count * attribute_count);
    for (auto i = 0_sz; i < vertex_count; i++) {
      auto* attribute = &attributes[i * attribute_count];
      attribute[0] = normals[i].x;
      attribute[1] = normals[i].y;
      attribute[2] = normals[i].z;
      if (has_texcoords) {
        attribute[3] = texcoords[i].x;
        attribute[4] = texcoords[i].y;
      }
    }
  }

  // the bounds come from the final float positions, before anything is quantized, because a static mesh's positions
  // are stored relative to them
  auto position_min = glm::vec3(std::numeric_limits<f32>::max());
  auto position_max = glm::vec3(std::numeric_limits<f32>::lowest());
  for (const auto& position : positions) {
    if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z)) {
      return nullopt;
    }

    position_min = glm::min(position_min, position);
    position_max = glm::max(position_max, position);
  }

  const auto bounds_center = (position_max + position_min) * 0.5f;
  const auto bounds_extent = position_max - position_min;
  // halving is exact, so this is bit for bit what the shader and the BLAS transform get from `bounds_extent`
  const auto bounds_half_extent = bounds_extent * 0.5f;

  // a skinned mesh keeps half floats: the skinning pass reads them as the bind pose and writes half floats in mesh
  // space, and a skinned mesh is small
  auto quantized_positions = std::vector<glm::u16vec4>(vertex_count);
  for (const auto& [position, quantized_position] : std::views::zip(positions, quantized_positions)) {
    if (has_skin) {
      quantized_position.x = meshopt_quantizeHalf(position.x);
      quantized_position.y = meshopt_quantizeHalf(position.y);
      quantized_position.z = meshopt_quantizeHalf(position.z);
    } else {
      quantized_position = quantize_position(position, bounds_center, bounds_half_extent);
    }
  }

  auto quantized_normals = std::vector<u32>(vertex_count);
  for (const auto& [normal, quantized_normal] : std::views::zip(normals, quantized_normals)) {
    quantized_normal = ((meshopt_quantizeSnorm(normal.x, 10) + 511) << 20) |
                       ((meshopt_quantizeSnorm(normal.y, 10) + 511) << 10) |
                       (meshopt_quantizeSnorm(normal.z, 10) + 511);
  }

  auto quantized_texcoords = std::vector<glm::u16vec2>(texcoords.size());
  for (const auto& [texcoord, quantized_texcoord] : std::views::zip(texcoords, quantized_texcoords)) {
    quantized_texcoord.x = meshopt_quantizeHalf(texcoord.x);
    quantized_texcoord.y = meshopt_quantizeHalf(texcoord.y);
  }

  texcoords = {};
  normals = {};

  auto quantized_joints = std::vector<glm::u16vec4>();
  auto quantized_weights = std::vector<glm::u16vec4>();
  auto max_bone_influence_radius = 0.0f;
  if (!joints.empty()) {
    quantized_joints.resize(vertex_count);
    quantized_weights.resize(vertex_count);

    for (auto i = 0_u32; i < vertex_count; ++i) {
      // exporters routinely emit weights that sum to slightly off 1.0, and the shader does a plain
      // weighted sum with no correction of its own
      auto weight = weights[i];
      const auto sum = weight.x + weight.y + weight.z + weight.w;
      weight = sum > glm::epsilon<f32>() ? weight / sum : glm::vec4(1.0f, 0.0f, 0.0f, 0.0f);

      for (auto influence = 0_u32; influence < MAX_BONE_INFLUENCES; ++influence) {
        const auto component = static_cast<int>(influence);
        const auto joint = joints[i][component];
        const auto bone = joint < skin.joint_to_bone.size() ? skin.joint_to_bone[joint] : 0_u32;
        quantized_joints[i][component] = static_cast<u16>(bone);
        quantized_weights[i][component] = static_cast<u16>(glm::clamp(weight[component], 0.0f, 1.0f) * 65535.0f + 0.5f);

        // widest bind-pose reach of any bone, which is what inflates the animated culling bounds
        if (weight[component] > 0.0f && bone < skin.inverse_bind_pose.size()) {
          const auto bone_local = skin.inverse_bind_pose[bone].transform_point(positions[i]);
          max_bone_influence_radius = glm::max(max_bone_influence_radius, glm::length(bone_local));
        }
      }
    }
  }

  joints = {};
  weights = {};

  auto mesh = ModelData::Mesh{};
  mesh.name = name;
  mesh.vertex_count = vertex_count;
  mesh.max_bone_influence_radius = max_bone_influence_radius;
  mesh.bounds_center = {bounds_center.x, bounds_center.y, bounds_center.z};
  mesh.bounds_extent = {bounds_extent.x, bounds_extent.y, bounds_extent.z};

  // LOD0 triangles in vertex cache order, the only index list that reaches the blob. every LOD indexes the same
  // vertices, so it is also what the first simplification reads
  auto lod0_indices = std::move(indices);
  auto progress = LodProgress{.index_counts = {lod0_indices.size()}, .vertex_counts = {vertex_count}};
  lower_memory_bound(lod_stages_bytes(shape, lod_limit, progress));

  // Every simplification runs before any meshlet is built. The first one needs more memory than anything else in the
  // build and each one after it more than the meshlets do, so this way the peak comes as early as it can and the
  // meshlets are built with the simplifier's memory handed back. A LOD's triangles are kept as the simplifier left
  // them, which is what the next one is simplified from, slot 0 stays empty
  auto lod_lists = std::array<std::vector<u32>, GPU::Mesh::MAX_LODS>{};
  auto lod_errors = std::array<f32, GPU::Mesh::MAX_LODS>{};
  // what the simplifier measures an error against when it is given every vertex
  const auto mesh_scale = lod_limit > FIRST_SPARSE_LOD ? meshopt_simplifyScale(
                                                           reinterpret_cast<const f32*>(positions.data()),
                                                           vertex_count,
                                                           sizeof(glm::vec3)
                                                         )
                                                       : 0.0f;
  // one more than the LODs that have triangles when the last simplification was turned down
  auto measured_lod_count = 1_u32;
  for (auto lod_index = 1_u32; lod_index < lod_limit; lod_index++) {
    ZoneNamedN(z, "LOD Simplification", true);

    const auto lod_source = lod_index == 1 ? std::span<const u32>(lod0_indices)
                                           : std::span<const u32>(lod_lists[lod_index - 1]);
    const auto lod_index_count = lod_target_index_count(lod_source.size());
    auto simplified = std::vector<u32>(lod_source.size());
    constexpr auto TARGET_ERROR = std::numeric_limits<f32>::max();
    // A list that was simplified already leaves most of the vertices unused, and the simplifier still sets its tables
    // up for every vertex it is given unless it is told the list is sparse, which makes each LOD cost what its own
    // triangles do. Sparse, it measures the error against the extent of the vertices in use, so the error is asked
    // for in mesh units and put back on the scale of the whole mesh below, the scale the first LOD's is on
    const auto is_sparse = lod_index >= FIRST_SPARSE_LOD;
    const auto simplify_options = static_cast<u32>(meshopt_SimplifyLockBorder) |
                                  (is_sparse ? meshopt_SimplifySparse | meshopt_SimplifyErrorAbsolute : 0_u32);

    // TEMP-PROBE
    for (const auto probe_index : lod_source) {
      if (probe_index >= vertex_count) {
        std::fprintf(stderr, "PROBE: index %u of %zu vertices at lod %u\n", probe_index, vertex_count, lod_index);
        std::fflush(stderr);
        std::abort();
      }
    }

    auto result_error = 0.0f;
    const auto result_index_count = meshopt_simplifyWithAttributes(
      simplified.data(),
      lod_source.data(),
      lod_source.size(),
      reinterpret_cast<const f32*>(positions.data()),
      vertex_count,
      sizeof(glm::vec3),
      attributes.data(),
      attribute_count * sizeof(f32),
      attribute_weights.data(),
      attribute_count,
      nullptr,
      lod_index_count,
      TARGET_ERROR,
      simplify_options,
      &result_error
    );
    if (is_sparse) {
      result_error = mesh_scale > 0.0f ? result_error / mesh_scale : 0.0f;
    }

    lod_errors[lod_index] = lod_errors[lod_index - 1] + result_error;
    measured_lod_count = lod_index + 1;
    if (result_index_count > (lod_index_count + lod_index_count / 2) || result_error > 0.5 || result_index_count < 6) {
      break;
    }

    // a copy that is no bigger than the result, the buffer the simplifier wrote to is the size of its input
    lod_lists[lod_index].assign(
      simplified.begin(),
      simplified.begin() + static_cast<std::ptrdiff_t>(result_index_count)
    );
    simplified = {};

    progress.index_counts[lod_index] = result_index_count;
    // only the next simplification wants to know, and it is what lets the memory bound follow the list down
    progress.vertex_counts[lod_index] = lod_index + 1 < lod_limit
                                          ? count_used_vertices(lod_lists[lod_index], vertex_count)
                                          : progress.vertex_counts[lod_index - 1];
    progress.listed_count = lod_index + 1;
    lower_memory_bound(lod_stages_bytes(shape, lod_limit, progress));
  }

  attributes = {};
  progress.is_simplifying = false;
  lower_memory_bound(lod_stages_bytes(shape, lod_limit, progress));

  // the blob is laid out once every LOD is known, so each LOD keeps its own arrays until then
  auto built_lods = std::array<BuiltLod, GPU::Mesh::MAX_LODS>{};
  const auto listed_lod_count = lod_limit == 0 ? 0_u32 : progress.listed_count;
  for (auto lod_index = 0_u32; lod_index < listed_lod_count; lod_index++) {
    ZoneNamedN(z, "GPU Meshlet Generation", true);

    auto& cur_lod = mesh.lods[lod_index];

    // LOD0 is already in cache order. the other LODs trade their list for a cache ordered copy, nothing reads the
    // simplifier's order after this
    auto cache_indices = std::vector<u32>();
    auto meshlet_source = std::span<const u32>(lod0_indices);
    if (lod_index != 0) {
      auto& lod_list = lod_lists[lod_index];
      cache_indices.resize(lod_list.size());
      meshopt_optimizeVertexCache(cache_indices.data(), lod_list.data(), lod_list.size(), vertex_count);
      std::vector<u32>().swap(lod_list);
      meshlet_source = cache_indices;
    }

    auto max_meshlet_count = meshopt_buildMeshletsBound(
      meshlet_source.size(),
      GPU::Mesh::MAX_MESHLET_INDICES,
      GPU::Mesh::MAX_MESHLET_PRIMITIVES
    );
    auto raw_meshlets = std::vector<meshopt_Meshlet>(max_meshlet_count);
    auto indirect_vertex_indices = std::vector<u32>(max_meshlet_count * GPU::Mesh::MAX_MESHLET_INDICES);
    auto local_triangle_indices = std::vector<u8>(max_meshlet_count * GPU::Mesh::MAX_MESHLET_PRIMITIVES * 3);

    auto meshlet_count = meshopt_buildMeshlets(
      raw_meshlets.data(),
      indirect_vertex_indices.data(),
      local_triangle_indices.data(),
      meshlet_source.data(),
      meshlet_source.size(),
      reinterpret_cast<const f32*>(positions.data()),
      vertex_count,
      sizeof(glm::vec3),
      GPU::Mesh::MAX_MESHLET_INDICES,
      GPU::Mesh::MAX_MESHLET_PRIMITIVES,
      MESHLET_CONE_WEIGHT
    );

    if (meshlet_count == 0) {
      break;
    }

    raw_meshlets.resize(meshlet_count);
    auto& built = built_lods[lod_index];
    auto& meshlets = built.meshlets;
    meshlets.resize(meshlet_count);
    const auto& last_meshlet = raw_meshlets[meshlet_count - 1];
    indirect_vertex_indices.resize(last_meshlet.vertex_offset + last_meshlet.vertex_count);
    local_triangle_indices.resize(last_meshlet.triangle_offset + ((last_meshlet.triangle_count * 3 + 3) & ~3_u32));

    auto& gpu_meshlet_bounds = built.meshlet_bounds;
    gpu_meshlet_bounds.resize(meshlet_count);
    for (const auto& [raw_meshlet, meshlet, bounds] : std::views::zip(raw_meshlets, meshlets, gpu_meshlet_bounds)) {
      auto meshlet_bb_min = glm::vec3(std::numeric_limits<f32>::max());
      auto meshlet_bb_max = glm::vec3(std::numeric_limits<f32>::lowest());
      auto meshlet_q_min = glm::i16vec3(std::numeric_limits<i16>::max());
      auto meshlet_q_max = glm::i16vec3(std::numeric_limits<i16>::lowest());

      // reorders inside the meshlet for the hardware's vertex reuse, so it has to run before anything reads the data
      meshopt_optimizeMeshlet(
        &indirect_vertex_indices[raw_meshlet.vertex_offset],
        &local_triangle_indices[raw_meshlet.triangle_offset],
        raw_meshlet.triangle_count,
        raw_meshlet.vertex_count
      );

      // the meshlet's own vertices cover every triangle corner, once each
      for (u32 i = 0; i < raw_meshlet.vertex_count; i++) {
        const auto& vertex_position = positions[indirect_vertex_indices[raw_meshlet.vertex_offset + i]];
        meshlet_bb_min = glm::min(meshlet_bb_min, vertex_position);
        meshlet_bb_max = glm::max(meshlet_bb_max, vertex_position);
        if (!has_skin) {
          const auto& quantized = quantized_positions[indirect_vertex_indices[raw_meshlet.vertex_offset + i]];
          const auto signed_position = glm::i16vec3(
            static_cast<i16>(quantized.x),
            static_cast<i16>(quantized.y),
            static_cast<i16>(quantized.z)
          );
          meshlet_q_min = glm::min(meshlet_q_min, signed_position);
          meshlet_q_max = glm::max(meshlet_q_max, signed_position);
        }
      }

      auto meshlet_bounds = meshopt_computeMeshletBounds(
        &indirect_vertex_indices[raw_meshlet.vertex_offset],
        &local_triangle_indices[raw_meshlet.triangle_offset],
        raw_meshlet.triangle_count,
        reinterpret_cast<const f32*>(positions.data()),
        vertex_count,
        sizeof(glm::vec3)
      );

      meshlet.indirect_vertex_index_offset = raw_meshlet.vertex_offset;
      meshlet.local_triangle_index_offset = raw_meshlet.triangle_offset;
      meshlet.vertex_count = raw_meshlet.vertex_count;
      meshlet.triangle_count = raw_meshlet.triangle_count;

      if (has_skin) {
        // a skinned instance's meshlet boxes are never tested, and its mesh bounds are replaced by the animated ones,
        // so these stay plain half floats
        const auto meshlet_aabb_center = (meshlet_bb_max + meshlet_bb_min) * 0.5f;
        const auto meshlet_aabb_extent = meshlet_bb_max - meshlet_bb_min;
        bounds.aabb_center.x = meshopt_quantizeHalf(meshlet_aabb_center.x);
        bounds.aabb_center.y = meshopt_quantizeHalf(meshlet_aabb_center.y);
        bounds.aabb_center.z = meshopt_quantizeHalf(meshlet_aabb_center.z);

        bounds.aabb_extent.x = meshopt_quantizeHalf(meshlet_aabb_extent.x);
        bounds.aabb_extent.y = meshopt_quantizeHalf(meshlet_aabb_extent.y);
        bounds.aabb_extent.z = meshopt_quantizeHalf(meshlet_aabb_extent.z);
      } else {
        quantize_meshlet_box(
          meshlet_bb_min,
          meshlet_bb_max,
          meshlet_q_min,
          meshlet_q_max,
          bounds_center,
          bounds_half_extent,
          bounds
        );
      }

      bounds.cone_axis_xy = {meshlet_bounds.cone_axis_s8[0], meshlet_bounds.cone_axis_s8[1]};
      bounds.cone_axis_z = meshlet_bounds.cone_axis_s8[2];
      bounds.cone_cutoff = meshlet_bounds.cone_cutoff_s8;
    }

    cur_lod.indices_count = lod_index == 0 ? static_cast<u32>(meshlet_source.size()) : 0_u32;
    cur_lod.meshlet_count = static_cast<u32>(meshlet_count);
    cur_lod.meshlet_bounds_count = static_cast<u32>(gpu_meshlet_bounds.size());
    cur_lod.local_triangle_indices_count = static_cast<u32>(local_triangle_indices.size());
    cur_lod.indirect_vertex_indices_count = static_cast<u32>(indirect_vertex_indices.size());
    // copies of what was filled. the arrays themselves are sized for the worst case, several times that, and would be
    // held at that size until the blob is written
    built.local_triangle_indices.assign(local_triangle_indices.begin(), local_triangle_indices.end());
    built.indirect_vertex_indices.assign(indirect_vertex_indices.begin(), indirect_vertex_indices.end());
    std::vector<u8>().swap(local_triangle_indices);
    std::vector<u32>().swap(indirect_vertex_indices);
    std::vector<meshopt_Meshlet>().swap(raw_meshlets);
    std::vector<u32>().swap(cache_indices);

    mesh.lod_count += 1;

    progress.built_count = mesh.lod_count;
    progress.built_bytes += ox::size_bytes(built.meshlets) + ox::size_bytes(built.meshlet_bounds) +
                            ox::size_bytes(built.local_triangle_indices) +
                            ox::size_bytes(built.indirect_vertex_indices);
    lower_memory_bound(lod_stages_bytes(shape, lod_limit, progress));
  }

  // only a LOD whose simplification was measured has an error, and only when the LOD before it got its meshlets
  for (auto lod_index = 1_u32; lod_index < measured_lod_count && lod_index <= mesh.lod_count; lod_index++) {
    mesh.lods[lod_index].error = lod_errors[lod_index];
  }

  for (auto& lod_list : lod_lists) {
    std::vector<u32>().swap(lod_list);
  }

  if (mesh.lod_count == 0) {
    return nullopt;
  }

  // the float positions are done with once physics has its copy
  mesh.collision_positions.resize(positions.size() * 3);
  std::memcpy(mesh.collision_positions.data(), positions.data(), ox::size_bytes(positions));
  std::vector<glm::vec3>().swap(positions);

  // lay the blob out in one pass so it is allocated once, and fill it from the per-LOD arrays
  auto blob_size = 0_sz;
  auto place = [&blob_size](usize size, usize alignment) -> u64 {
    const auto offset = ox::align_up(blob_size, alignment);
    blob_size = offset + size;

    return offset;
  };

  mesh.vertex_positions_offset = place(ox::size_bytes(quantized_positions), 8);
  // the BLAS build reads this through `transformData`, which has to sit on 16 bytes
  auto blas_transform = std::array<f32, 12>{};
  if (!has_skin) {
    mesh.blas_transform_offset = place(sizeof(blas_transform), 16);
    // row major 3x4 that takes a snorm position back to mesh space: scale by the half extent, then move to the centre
    blas_transform = {
      bounds_half_extent.x,
      0.0f,
      0.0f,
      bounds_center.x,
      0.0f,
      bounds_half_extent.y,
      0.0f,
      bounds_center.y,
      0.0f,
      0.0f,
      bounds_half_extent.z,
      bounds_center.z,
    };
  }

  mesh.vertex_normals_offset = place(ox::size_bytes(quantized_normals), 4);
  if (has_texcoords) {
    mesh.has_texture_coords = true;
    mesh.texture_coords_offset = place(ox::size_bytes(quantized_texcoords), 4);
  }

  if (!quantized_joints.empty()) {
    mesh.has_skin = true;
    mesh.skin_joint_indices_offset = place(ox::size_bytes(quantized_joints), 8);
    mesh.skin_weights_offset = place(ox::size_bytes(quantized_weights), 8);
  }

  for (auto lod_index = 0_u32; lod_index < mesh.lod_count; lod_index++) {
    auto& lod = mesh.lods[lod_index];
    const auto& built = built_lods[lod_index];
    if (lod_index == 0) {
      lod.indices = place(ox::size_bytes(lod0_indices), 8);
    }

    lod.meshlets = place(ox::size_bytes(built.meshlets), 8);
    lod.meshlet_bounds = place(ox::size_bytes(built.meshlet_bounds), 8);
    lod.local_triangle_indices = place(ox::size_bytes(built.local_triangle_indices), 8);
    lod.indirect_vertex_indices = place(ox::size_bytes(built.indirect_vertex_indices), 4);
  }

  mesh.lod_metadata_offset = ox::align_up(blob_size, 8);
  mesh.blob.assign(mesh.lod_metadata_offset + mesh.lod_count * sizeof(GPU::MeshLOD), 0_u8);

  blob_write(std::span(mesh.blob), mesh.vertex_positions_offset, std::span(std::as_const(quantized_positions)));
  if (!has_skin) {
    blob_write(std::span(mesh.blob), mesh.blas_transform_offset, std::span<const f32>(blas_transform));
  }

  blob_write(std::span(mesh.blob), mesh.vertex_normals_offset, std::span(std::as_const(quantized_normals)));
  if (mesh.has_texture_coords) {
    blob_write(std::span(mesh.blob), mesh.texture_coords_offset, std::span(std::as_const(quantized_texcoords)));
  }

  if (mesh.has_skin) {
    blob_write(std::span(mesh.blob), mesh.skin_joint_indices_offset, std::span(std::as_const(quantized_joints)));
    blob_write(std::span(mesh.blob), mesh.skin_weights_offset, std::span(std::as_const(quantized_weights)));
  }

  blob_write(std::span(mesh.blob), mesh.lods[0].indices, std::span(std::as_const(lod0_indices)));
  for (auto lod_index = 0_u32; lod_index < mesh.lod_count; lod_index++) {
    const auto& lod = mesh.lods[lod_index];
    const auto& built = built_lods[lod_index];
    blob_write(std::span(mesh.blob), lod.meshlets, std::span(std::as_const(built.meshlets)));
    blob_write(std::span(mesh.blob), lod.meshlet_bounds, std::span(std::as_const(built.meshlet_bounds)));
    blob_write(
      std::span(mesh.blob),
      lod.local_triangle_indices,
      std::span(std::as_const(built.local_triangle_indices))
    );
    blob_write(
      std::span(mesh.blob),
      lod.indirect_vertex_indices,
      std::span(std::as_const(built.indirect_vertex_indices))
    );
  }

  return mesh;
}

auto build_mesh(const MeshView& source, const SkinBinding& skin, u32 max_lod_count) -> option<ModelData::Mesh> {
  return build_mesh_from(source, nullptr, skin, {.max_lod_count = max_lod_count});
}

auto build_mesh(MeshSource&& source, const SkinBinding& skin, const MeshBuildOptions& options)
  -> option<ModelData::Mesh> {
  return build_mesh_from(source, &source, skin, options);
}

auto build_runtime_model(std::span<const RuntimeMeshSource> meshes) -> option<ModelData> {
  ZoneScoped;

  auto model = ModelData{};
  model.name = "runtime";
  auto& root_group = model.mesh_groups.emplace_back();
  root_group.name = "Root";

  for (const auto& runtime_mesh : meshes) {
    if (runtime_mesh.indices.empty()) {
      continue;
    }

    if (!runtime_mesh.normals.empty() && runtime_mesh.normals.size() != runtime_mesh.positions.size()) {
      return nullopt;
    }

    if (!runtime_mesh.texcoords.empty() && runtime_mesh.texcoords.size() != runtime_mesh.positions.size()) {
      return nullopt;
    }

    const auto source = MeshView{
      .positions = runtime_mesh.positions,
      .normals = runtime_mesh.normals,
      .texcoords = runtime_mesh.texcoords,
      .indices = runtime_mesh.indices,
    };
    auto mesh = build_mesh(source, {}, 1);
    if (!mesh.has_value()) {
      return nullopt;
    }

    if (runtime_mesh.material) {
      mesh->material_index = static_cast<u32>(model.materials.size());
      model.materials.push_back({.uuid = PackedUUID::pack(runtime_mesh.material)});
    }

    root_group.mesh_indices.push_back(static_cast<u32>(model.meshes.size()));
    model.meshes.push_back(std::move(mesh.value()));
  }

  if (model.meshes.empty()) {
    return nullopt;
  }

  return model;
}
} // namespace ox
