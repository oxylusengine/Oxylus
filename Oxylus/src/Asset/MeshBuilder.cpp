#include "Asset/MeshBuilder.hpp"

#include <algorithm>
#include <array>
#include <cmath>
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

auto build_mesh(const MeshView& source, const SkinBinding& skin, u32 max_lod_count) -> option<ModelData::Mesh> {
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
  const auto lod_limit = glm::min(max_lod_count, GPU::Mesh::MAX_LODS);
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

  auto quantized_texcoords = std::vector<glm::u16vec2>(vertex_count);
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
  mesh.name = source.name;
  mesh.vertex_count = vertex_count;
  mesh.max_bone_influence_radius = max_bone_influence_radius;
  mesh.bounds_center = {bounds_center.x, bounds_center.y, bounds_center.z};
  mesh.bounds_extent = {bounds_extent.x, bounds_extent.y, bounds_extent.z};

  mesh.collision_positions.reserve(positions.size() * 3);
  for (const auto& position : positions) {
    mesh.collision_positions.push_back(position.x);
    mesh.collision_positions.push_back(position.y);
    mesh.collision_positions.push_back(position.z);
  }

  // the blob is laid out once every LOD is known, so each LOD keeps its own arrays until then
  auto built_lods = std::array<BuiltLod, GPU::Mesh::MAX_LODS>{};
  // LOD0 triangles in vertex cache order, the only index list that reaches the blob. every LOD indexes the same
  // vertices, so it is also what the first simplification reads
  auto lod0_indices = std::move(indices);
  // the triangles of the LOD being built before cache optimisation, which is what the next LOD simplifies from
  auto lod_storage = std::vector<u32>();
  auto lod_source = std::span<const u32>(lod0_indices);
  auto next_lod_indices = std::vector<u32>();
  auto cache_indices = std::vector<u32>();
  for (auto lod_index = 0_sz; lod_index < lod_limit; lod_index++) {
    ZoneNamedN(z, "GPU Meshlet Generation", true);

    auto& cur_lod = mesh.lods[lod_index];
    if (lod_index != 0) {
      const auto& last_lod = mesh.lods[lod_index - 1];
      auto lod_index_count = ((lod_source.size() + 5_sz) / 6_sz) * 3_sz;
      next_lod_indices.assign(lod_source.size(), 0_u32);
      constexpr auto TARGET_ERROR = std::numeric_limits<f32>::max();

      auto result_error = 0.0f;
      auto result_index_count = meshopt_simplifyWithAttributes(
        next_lod_indices.data(),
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
        meshopt_SimplifyLockBorder,
        &result_error
      );

      cur_lod.error = last_lod.error + result_error;
      if (
        result_index_count > (lod_index_count + lod_index_count / 2) || result_error > 0.5 || result_index_count < 6
      ) {
        break;
      }

      next_lod_indices.resize(result_index_count);
      lod_storage.swap(next_lod_indices);
      lod_source = lod_storage;
    }

    if (lod_source.size() < 3) {
      break;
    }

    // LOD0 is already in cache order. the other LODs write to their own buffer so the source order survives for
    // the next simplification
    auto meshlet_source = lod_source;
    if (lod_index != 0) {
      cache_indices.resize(lod_source.size());
      meshopt_optimizeVertexCache(cache_indices.data(), lod_source.data(), lod_source.size(), vertex_count);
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
    built.local_triangle_indices = std::move(local_triangle_indices);
    built.indirect_vertex_indices = std::move(indirect_vertex_indices);

    mesh.lod_count += 1;
  }

  // only the blob's arrays are left to write
  attributes = {};
  lod_storage = {};
  next_lod_indices = {};
  cache_indices = {};
  positions = {};

  if (mesh.lod_count == 0) {
    return nullopt;
  }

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
