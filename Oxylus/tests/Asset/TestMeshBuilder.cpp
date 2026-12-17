#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <glm/common.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <glm/vector_relational.hpp>
#include <gtest/gtest.h>
#include <limits>
#include <meshoptimizer.h>
#include <set>
#include <vector>

#include "Asset/MeshBuilder.hpp"
#include "Asset/Model.hpp"

using namespace ox;

namespace ox {
// defined in AssetManager_Model.cpp, not part of a header
auto to_collision_mesh(const ModelData::Mesh& mesh) -> Model::CollisionMesh;
} // namespace ox

// a closed box of 12 triangles with a vertex per corner per face, the way a flat shaded runtime mesh comes in
static auto box_triangles(glm::vec3 half_extent, std::vector<glm::vec3>& positions, std::vector<glm::vec3>& normals)
  -> std::vector<u32> {
  constexpr auto FACES = std::array{
    glm::vec3(1.0f, 0.0f, 0.0f),
    glm::vec3(-1.0f, 0.0f, 0.0f),
    glm::vec3(0.0f, 1.0f, 0.0f),
    glm::vec3(0.0f, -1.0f, 0.0f),
    glm::vec3(0.0f, 0.0f, 1.0f),
    glm::vec3(0.0f, 0.0f, -1.0f),
  };

  auto indices = std::vector<u32>();
  for (const auto& normal : FACES) {
    const auto u = glm::vec3(normal.y, normal.z, normal.x);
    const auto v = glm::cross(normal, u);
    const auto first = static_cast<u32>(positions.size());
    for (const auto& corner : {-u - v, u - v, u + v, -u + v}) {
      positions.push_back((normal + corner) * half_extent);
      normals.push_back(normal);
    }

    for (const auto offset : {0_u32, 1_u32, 2_u32, 0_u32, 2_u32, 3_u32}) {
      indices.push_back(first + offset);
    }
  }

  return indices;
}

TEST(MeshBuilderTest, BuildsOneLodWhenAsked) {
  auto source = MeshSource{};
  source.indices = box_triangles(glm::vec3(1.0f, 2.0f, 3.0f), source.positions, source.normals);

  const auto mesh = build_mesh(source, {}, 1);

  ASSERT_TRUE(mesh.has_value());
  EXPECT_EQ(mesh->lod_count, 1);
  EXPECT_EQ(mesh->vertex_count, 24);
  EXPECT_EQ(mesh->lods[0].indices_count, 36);
  EXPECT_GT(mesh->lods[0].meshlet_count, 0);
  EXPECT_EQ(mesh->lod_metadata_offset + sizeof(GPU::MeshLOD), mesh->blob.size());
  EXPECT_FLOAT_EQ(mesh->bounds_extent[0], 2.0f);
  EXPECT_FLOAT_EQ(mesh->bounds_extent[1], 4.0f);
  EXPECT_FLOAT_EQ(mesh->bounds_extent[2], 6.0f);
}

// every triangle as a sorted triple of positions, so the set is the same whatever order the builder put them in
using TriangleSet =
  std::multiset<std::array<glm::vec3, 3>, bool (*)(const std::array<glm::vec3, 3>&, const std::array<glm::vec3, 3>&)>;

static auto triangle_less(const std::array<glm::vec3, 3>& lhs, const std::array<glm::vec3, 3>& rhs) -> bool {
  for (auto i = 0_sz; i < 3; i++) {
    for (auto axis = 0; axis < 3; axis++) {
      if (lhs[i][axis] != rhs[i][axis]) {
        return lhs[i][axis] < rhs[i][axis];
      }
    }
  }

  return false;
}

static auto make_triangle_set(std::span<const glm::vec3> positions, std::span<const u32> indices) -> TriangleSet {
  auto triangles = TriangleSet(&triangle_less);
  for (auto i = 0_sz; i + 2 < indices.size(); i += 3) {
    auto triangle = std::array{positions[indices[i]], positions[indices[i + 1]], positions[indices[i + 2]]};
    std::ranges::sort(triangle, [](const glm::vec3& lhs, const glm::vec3& rhs) {
      return triangle_less({lhs, lhs, lhs}, {rhs, rhs, rhs});
    });
    triangles.insert(triangle);
  }

  return triangles;
}

TEST(MeshBuilderTest, KeepsTheTrianglesUnquantizedForPhysics) {
  auto source = MeshSource{};
  source.indices = box_triangles(glm::vec3(0.0123f, 0.0456f, 0.0789f), source.positions, source.normals);

  const auto mesh = build_mesh(source, {}, 1);

  ASSERT_TRUE(mesh.has_value());
  ASSERT_EQ(mesh->collision_positions.size(), source.positions.size() * 3);

  const auto collision = to_collision_mesh(*mesh);
  ASSERT_EQ(collision.indices.size(), source.indices.size());
  ASSERT_EQ(collision.positions.size(), source.positions.size());
  for (const auto index : collision.indices) {
    ASSERT_LT(index, collision.positions.size());
  }

  // the cache pass reorders the triangles, so the check is on the set of triangles rather than their order
  const auto expected = make_triangle_set(source.positions, source.indices);
  const auto actual = make_triangle_set(collision.positions, collision.indices);
  EXPECT_EQ(actual.size(), expected.size());
  EXPECT_TRUE(std::ranges::equal(actual, expected));
}

// a grid of quads, enough triangles for the simplifier to make several LODs out of
static auto grid_triangles(u32 cells, std::vector<glm::vec3>& positions, std::vector<glm::vec3>& normals)
  -> std::vector<u32> {
  auto indices = std::vector<u32>();
  const auto stride = cells + 1;
  for (auto y = 0_u32; y <= cells; y++) {
    for (auto x = 0_u32; x <= cells; x++) {
      positions.emplace_back(static_cast<f32>(x), static_cast<f32>(y), 0.0f);
      normals.emplace_back(0.0f, 0.0f, 1.0f);
    }
  }

  for (auto y = 0_u32; y < cells; y++) {
    for (auto x = 0_u32; x < cells; x++) {
      const auto i = y * stride + x;
      for (const auto corner : {i, i + 1, i + stride, i + 1, i + stride + 1, i + stride}) {
        indices.push_back(corner);
      }
    }
  }

  return indices;
}

TEST(MeshBuilderTest, OnlyLod0KeepsAnIndexList) {
  auto source = MeshSource{};
  source.indices = grid_triangles(64, source.positions, source.normals);

  const auto mesh = build_mesh(source, {}, GPU::Mesh::MAX_LODS);

  ASSERT_TRUE(mesh.has_value());
  ASSERT_GT(mesh->lod_count, 1);
  EXPECT_EQ(mesh->lods[0].indices_count, source.indices.size());
  for (auto lod_index = 1_u32; lod_index < mesh->lod_count; lod_index++) {
    EXPECT_EQ(mesh->lods[lod_index].indices_count, 0);
    EXPECT_GT(mesh->lods[lod_index].meshlet_count, 0);
  }

  // the LOD0 list is the only one in the blob, and the blob stays tightly packed up to the LOD table
  EXPECT_LE(mesh->lods[0].indices + mesh->lods[0].indices_count * sizeof(u32), mesh->lods[0].meshlets);
  EXPECT_EQ(mesh->lod_metadata_offset + mesh->lod_count * sizeof(GPU::MeshLOD), mesh->blob.size());
}

TEST(MeshBuilderTest, RejectsMalformedSources) {
  auto source = MeshSource{};
  source.indices = box_triangles(glm::vec3(1.0f), source.positions, source.normals);

  auto short_indices = source;
  short_indices.indices.pop_back();
  auto out_of_range = source;
  out_of_range.indices[5] = static_cast<u32>(source.positions.size());

  EXPECT_FALSE(build_mesh(short_indices, {}, 1).has_value());
  EXPECT_FALSE(build_mesh(out_of_range, {}, 1).has_value());
  EXPECT_FALSE(build_mesh(MeshSource{}, {}, 1).has_value());
}

TEST(MeshBuilderTest, BuildsARuntimeModelWithAMaterialPerMesh) {
  auto skin_positions = std::vector<glm::vec3>();
  auto skin_normals = std::vector<glm::vec3>();
  const auto skin_indices = box_triangles(glm::vec3(1.0f), skin_positions, skin_normals);
  auto cut_positions = std::vector<glm::vec3>();
  auto cut_normals = std::vector<glm::vec3>();
  auto cut_indices = box_triangles(glm::vec3(0.5f), cut_positions, cut_normals);
  cut_indices.resize(6);

  const auto skin_material = UUID::generate_random();
  const auto meshes = std::array{
    RuntimeMeshSource{
      .positions = skin_positions,
      .normals = skin_normals,
      .indices = skin_indices,
      .material = skin_material,
    },
    RuntimeMeshSource{.positions = cut_positions, .normals = cut_normals, .indices = cut_indices},
  };

  const auto model = build_runtime_model(meshes);

  ASSERT_TRUE(model.has_value());
  ASSERT_EQ(model->meshes.size(), 2);
  ASSERT_EQ(model->mesh_groups.size(), 1);
  EXPECT_EQ(model->mesh_groups[0].mesh_indices, (std::vector<u32>{0, 1}));
  EXPECT_TRUE(model->mesh_groups[0].child_indices.empty());
  ASSERT_EQ(model->materials.size(), 1);
  EXPECT_EQ(model->materials[0].uuid.unpack(), skin_material);
  EXPECT_EQ(model->meshes[0].material_index, 0);
  EXPECT_EQ(model->meshes[1].material_index, ModelData::INVALID_INDEX);
  EXPECT_EQ(model->meshes[0].lod_count, 1);
  EXPECT_EQ(model->meshes[1].lod_count, 1);
  EXPECT_EQ(model->meshes[1].lods[0].indices_count, 6);
  EXPECT_FALSE(model->meshes[0].has_texture_coords);
}

TEST(MeshBuilderTest, LeavesOutMeshesWithoutTriangles) {
  auto positions = std::vector<glm::vec3>();
  auto normals = std::vector<glm::vec3>();
  const auto indices = box_triangles(glm::vec3(1.0f), positions, normals);
  const auto meshes = std::array{
    RuntimeMeshSource{},
    RuntimeMeshSource{.positions = positions, .normals = normals, .indices = indices},
  };

  const auto model = build_runtime_model(meshes);

  ASSERT_TRUE(model.has_value());
  ASSERT_EQ(model->meshes.size(), 1);
  EXPECT_EQ(model->mesh_groups[0].mesh_indices, (std::vector<u32>{0}));
  EXPECT_FALSE(build_runtime_model(std::array{RuntimeMeshSource{}}).has_value());
}

TEST(MeshBuilderTest, RefusesARuntimeMeshWithTheWrongNormalCount) {
  auto positions = std::vector<glm::vec3>();
  auto normals = std::vector<glm::vec3>();
  const auto indices = box_triangles(glm::vec3(1.0f), positions, normals);
  normals.pop_back();

  const auto meshes = std::array{
    RuntimeMeshSource{.positions = positions, .normals = normals, .indices = indices},
  };

  EXPECT_FALSE(build_runtime_model(meshes).has_value());
}

template <typename T>
static auto read_blob(const ModelData::Mesh& mesh, u64 offset, usize index) -> T {
  auto value = T();
  std::memcpy(&value, mesh.blob.data() + offset + index * sizeof(T), sizeof(T));

  return value;
}

// the way decode_normal in scene.slang unpacks it
static auto decode_normal(const ModelData::Mesh& mesh, usize index) -> glm::vec3 {
  const auto packed = read_blob<u32>(mesh, mesh.vertex_normals_offset, index);

  return glm::vec3(
           static_cast<f32>((packed >> 20) & 1023),
           static_cast<f32>((packed >> 10) & 1023),
           static_cast<f32>(packed & 1023)
         ) /
           511.0f -
         1.0f;
}

// snorm16 the way the GPU and a BLAS read it, -32768 clamps to -1 like -32767
static auto dequantize_snorm(u16 value) -> f32 {
  return std::max(static_cast<f32>(static_cast<i16>(value)) / 32767.0f, -1.0f);
}

// the way decode_position in scene.slang reads a position: snorm16 relative to the mesh bounds on a static mesh, half
// floats in mesh space on a skinned one
static auto decode_position(const ModelData::Mesh& mesh, usize index) -> glm::vec3 {
  const auto packed = read_blob<glm::u16vec4>(mesh, mesh.vertex_positions_offset, index);
  if (mesh.has_skin) {
    return {meshopt_dequantizeHalf(packed.x), meshopt_dequantizeHalf(packed.y), meshopt_dequantizeHalf(packed.z)};
  }

  const auto center = glm::make_vec3(mesh.bounds_center.data());
  const auto half_extent = glm::make_vec3(mesh.bounds_extent.data()) * 0.5f;

  return center +
         glm::vec3(dequantize_snorm(packed.x), dequantize_snorm(packed.y), dequantize_snorm(packed.z)) * half_extent;
}

// the way MeshletBounds::get_aabb_center and get_aabb_extent in scene.slang read a box, as its min and max corners
static auto decode_meshlet_box(const ModelData::Mesh& mesh, const GPU::MeshletBounds& bounds)
  -> std::array<glm::vec3, 2> {
  if (mesh.has_skin) {
    const auto center = glm::vec3(
      meshopt_dequantizeHalf(bounds.aabb_center.x),
      meshopt_dequantizeHalf(bounds.aabb_center.y),
      meshopt_dequantizeHalf(bounds.aabb_center.z)
    );
    const auto half_extent = 0.5f * glm::vec3(
                                      meshopt_dequantizeHalf(bounds.aabb_extent.x),
                                      meshopt_dequantizeHalf(bounds.aabb_extent.y),
                                      meshopt_dequantizeHalf(bounds.aabb_extent.z)
                                    );

    return {center - half_extent, center + half_extent};
  }

  const auto mesh_center = glm::make_vec3(mesh.bounds_center.data());
  const auto mesh_extent = glm::make_vec3(mesh.bounds_extent.data());
  const auto center = mesh_center + glm::vec3(
                                      dequantize_snorm(bounds.aabb_center.x),
                                      dequantize_snorm(bounds.aabb_center.y),
                                      dequantize_snorm(bounds.aabb_center.z)
                                    ) *
                                      (mesh_extent * 0.5f);
  const auto extent = glm::vec3(bounds.aabb_extent) / 32767.0f * mesh_extent;

  return {center - extent * 0.5f, center + extent * 0.5f};
}

TEST(MeshBuilderTest, CarriesTheTextureCoordinatesOfARuntimeMesh) {
  auto positions = std::vector<glm::vec3>();
  auto normals = std::vector<glm::vec3>();
  const auto indices = box_triangles(glm::vec3(1.0f), positions, normals);
  auto texcoords = std::vector<glm::vec2>();
  for (const auto& position : positions) {
    texcoords.emplace_back(position.x * 0.25f + 0.5f, position.y * 0.25f + 0.5f);
  }

  const auto meshes = std::array{
    RuntimeMeshSource{.positions = positions, .normals = normals, .texcoords = texcoords, .indices = indices},
  };

  const auto model = build_runtime_model(meshes);

  ASSERT_TRUE(model.has_value());
  ASSERT_EQ(model->meshes.size(), 1);
  const auto& mesh = model->meshes[0];
  ASSERT_TRUE(mesh.has_texture_coords);
  ASSERT_EQ(mesh.vertex_count, positions.size());
  ASSERT_LE(mesh.texture_coords_offset + mesh.vertex_count * sizeof(glm::u16vec2), mesh.blob.size());

  // the build reorders vertices, so match each one back to a source vertex by its position
  for (auto i = 0_sz; i < mesh.vertex_count; i++) {
    auto quantized_texcoord = glm::u16vec2();
    std::memcpy(
      &quantized_texcoord,
      mesh.blob.data() + mesh.texture_coords_offset + i * sizeof(glm::u16vec2),
      sizeof(glm::u16vec2)
    );

    // a static mesh's positions are snorm16 relative to its bounds, so decode before comparing
    const auto decoded = decode_position(mesh, i);
    const auto step = glm::vec3(mesh.bounds_extent[0], mesh.bounds_extent[1], mesh.bounds_extent[2]) / 32767.0f;
    const auto source = std::ranges::find_if(positions, [&](const glm::vec3& position) {
      return glm::all(glm::lessThanEqual(glm::abs(position - decoded), step));
    });
    ASSERT_NE(source, positions.end());
    const auto& texcoord = texcoords[static_cast<usize>(source - positions.begin())];
    EXPECT_EQ(quantized_texcoord.x, meshopt_quantizeHalf(texcoord.x));
    EXPECT_EQ(quantized_texcoord.y, meshopt_quantizeHalf(texcoord.y));
  }
}

TEST(MeshBuilderTest, RefusesARuntimeMeshWithTheWrongTexcoordCount) {
  auto positions = std::vector<glm::vec3>();
  auto normals = std::vector<glm::vec3>();
  const auto indices = box_triangles(glm::vec3(1.0f), positions, normals);
  const auto texcoords = std::vector<glm::vec2>(positions.size() - 1);

  const auto meshes = std::array{
    RuntimeMeshSource{.positions = positions, .normals = normals, .texcoords = texcoords, .indices = indices},
  };

  EXPECT_FALSE(build_runtime_model(meshes).has_value());
}

// the same triangles with a vertex per index, the way a primitive without an index buffer arrives
template <typename T>
static auto expand_vertices(std::span<const T> vertices, std::span<const u32> indices) -> std::vector<T> {
  auto expanded = std::vector<T>();
  for (const auto index : indices) {
    expanded.push_back(vertices[index]);
  }

  return expanded;
}

static auto sequential_indices(usize count) -> std::vector<u32> {
  auto indices = std::vector<u32>(count);
  for (auto i = 0_u32; i < count; i++) {
    indices[i] = i;
  }

  return indices;
}

TEST(MeshBuilderTest, WeldsANonIndexedCubeAndKeepsTheFaceNormalsApart) {
  auto positions = std::vector<glm::vec3>();
  auto normals = std::vector<glm::vec3>();
  const auto cube_indices = box_triangles(glm::vec3(1.0f), positions, normals);

  auto source = MeshSource{};
  source.positions = expand_vertices<glm::vec3>(positions, cube_indices);
  source.indices = sequential_indices(source.positions.size());
  ASSERT_EQ(source.positions.size(), 36);

  // nothing but positions, so the corners are all that is left
  const auto position_only = build_mesh(source, {}, 1);
  ASSERT_TRUE(position_only.has_value());
  EXPECT_EQ(position_only->vertex_count, 8);
  EXPECT_EQ(position_only->lods[0].indices_count, 36);

  // flat normals differ per face, so each face keeps its own corners
  source.normals = expand_vertices<glm::vec3>(normals, cube_indices);
  const auto with_normals = build_mesh(source, {}, 1);
  ASSERT_TRUE(with_normals.has_value());
  EXPECT_EQ(with_normals->vertex_count, 24);
  EXPECT_EQ(with_normals->lods[0].indices_count, 36);
}

TEST(MeshBuilderTest, GivesANonIndexedMeshLods) {
  auto positions = std::vector<glm::vec3>();
  auto normals = std::vector<glm::vec3>();
  const auto grid_indices = grid_triangles(64, positions, normals);

  auto source = MeshSource{};
  source.positions = expand_vertices<glm::vec3>(positions, grid_indices);
  source.indices = sequential_indices(source.positions.size());

  const auto mesh = build_mesh(source, {}, GPU::Mesh::MAX_LODS);

  ASSERT_TRUE(mesh.has_value());
  EXPECT_EQ(mesh->vertex_count, positions.size());
  EXPECT_GT(mesh->lod_count, 1);
}

TEST(MeshBuilderTest, GeneratesUnitNormalsForAMeshWithoutAny) {
  auto positions = std::vector<glm::vec3>();
  auto normals = std::vector<glm::vec3>();
  auto source = MeshSource{};
  source.indices = grid_triangles(8, positions, normals);
  source.positions = positions;
  // a bumpy surface and a triangle with no area, which has nothing to average
  for (auto& position : source.positions) {
    position.z = std::sin(position.x) * 0.5f;
  }

  const auto degenerate_first = static_cast<u32>(source.positions.size());
  source.positions.insert(source.positions.end(), 3, glm::vec3(50.0f, 50.0f, 50.0f));
  for (auto i = 0_u32; i < 3; i++) {
    source.indices.push_back(degenerate_first + i);
  }

  const auto mesh = build_mesh(source, {}, 1);

  ASSERT_TRUE(mesh.has_value());
  ASSERT_GT(mesh->vertex_count, 0);
  auto found_fallback = false;
  for (auto i = 0_sz; i < mesh->vertex_count; i++) {
    const auto normal = decode_normal(*mesh, i);
    ASSERT_TRUE(std::isfinite(normal.x) && std::isfinite(normal.y) && std::isfinite(normal.z));
    EXPECT_NEAR(glm::length(normal), 1.0f, 0.02f) << "vertex " << i;

    if (decode_position(*mesh, i).x == 50.0f) {
      found_fallback = true;
      EXPECT_NEAR(normal.y, 1.0f, 0.01f);
    }
  }

  EXPECT_TRUE(found_fallback);
}

TEST(MeshBuilderTest, SharesGeneratedNormalsAcrossUvSeams) {
  auto positions = std::vector<glm::vec3>();
  auto normals = std::vector<glm::vec3>();
  const auto cube_indices = box_triangles(glm::vec3(1.0f), positions, normals);

  // a uv per face, so the weld keeps 24 vertices and the corners are split along every edge
  auto source = MeshSource{};
  source.positions = expand_vertices<glm::vec3>(positions, cube_indices);
  source.indices = sequential_indices(source.positions.size());
  for (const auto& normal : expand_vertices<glm::vec3>(normals, cube_indices)) {
    source.texcoords.emplace_back(normal.x + 2.0f * normal.y + 3.0f * normal.z, 0.5f);
  }

  const auto mesh = build_mesh(source, {}, 1);

  ASSERT_TRUE(mesh.has_value());
  ASSERT_EQ(mesh->vertex_count, 24);
  for (auto i = 0_sz; i < mesh->vertex_count; i++) {
    const auto position = decode_position(*mesh, i);
    const auto normal = decode_normal(*mesh, i);
    EXPECT_NEAR(glm::length(normal), 1.0f, 0.02f);

    // the corner of a cube points away from its centre, whichever face the vertex belongs to
    EXPECT_GT(glm::dot(normal, glm::normalize(position)), 0.99f);
  }
}

TEST(MeshBuilderTest, MeshletBoundsContainTheirVertices) {
  auto source = MeshSource{};
  source.indices = grid_triangles(64, source.positions, source.normals);
  // out of the plane and off the origin so the bounds aren't trivially symmetric
  for (auto& position : source.positions) {
    position.z = std::sin(position.x * 0.3f) * std::cos(position.y * 0.2f) * 5.0f;
    position += glm::vec3(-20.0f, 7.0f, 3.0f);
  }

  const auto mesh = build_mesh(source, {}, GPU::Mesh::MAX_LODS);

  ASSERT_TRUE(mesh.has_value());
  ASSERT_GT(mesh->lod_count, 1);
  for (auto lod_index = 0_u32; lod_index < mesh->lod_count; lod_index++) {
    const auto& lod = mesh->lods[lod_index];
    ASSERT_GT(lod.meshlet_count, 0);
    for (auto meshlet_index = 0_sz; meshlet_index < lod.meshlet_count; meshlet_index++) {
      const auto meshlet = read_blob<GPU::Meshlet>(*mesh, lod.meshlets, meshlet_index);
      const auto bounds = read_blob<GPU::MeshletBounds>(*mesh, lod.meshlet_bounds, meshlet_index);
      const auto [box_min, box_max] = decode_meshlet_box(*mesh, bounds);

      ASSERT_GT(meshlet.vertex_count, 0);
      for (auto i = 0_u32; i < meshlet.vertex_count; i++) {
        const auto vertex = read_blob<u32>(
          *mesh,
          lod.indirect_vertex_indices,
          meshlet.indirect_vertex_index_offset + i
        );
        ASSERT_LT(vertex, mesh->vertex_count);

        // the box is rounded outwards, so only the float arithmetic of decoding it is left to allow for
        const auto slack = (glm::abs(box_min) + glm::abs(box_max) + 1.0f) * 1e-6f;
        const auto position = decode_position(*mesh, vertex);
        EXPECT_TRUE(glm::all(glm::greaterThanEqual(position, box_min - slack)))
          << "lod " << lod_index << " meshlet " << meshlet_index;
        EXPECT_TRUE(glm::all(glm::lessThanEqual(position, box_max + slack)))
          << "lod " << lod_index << " meshlet " << meshlet_index;

        // and it holds the source position too, not only what that quantizes to
        const auto source_position = glm::make_vec3(&mesh->collision_positions[vertex * 3_sz]);
        EXPECT_TRUE(glm::all(glm::greaterThanEqual(source_position, box_min - slack)))
          << "lod " << lod_index << " meshlet " << meshlet_index;
        EXPECT_TRUE(glm::all(glm::lessThanEqual(source_position, box_max + slack)))
          << "lod " << lod_index << " meshlet " << meshlet_index;
      }
    }
  }
}

// well away from the origin a half float has no precision left (at 1e5 it is already infinity), so this is what the
// bounds relative encoding exists for: every position within one 1 / 32767 step of the mesh extent
TEST(MeshBuilderTest, PositionsAroundOneHundredThousandDecodeWithinAQuantumStep) {
  auto source = MeshSource{};
  source.indices = grid_triangles(64, source.positions, source.normals);
  // 2000 units wide and a few hundred deep, with the whole thing 1e5 units out. The depth has to leave a step larger
  // than a float's own spacing at 1e5 (about 0.008), which no encoding can beat
  for (auto& position : source.positions) {
    position.z = std::sin(position.x * 0.3f) * std::cos(position.y * 0.2f) * 500.0f;
    position = position * glm::vec3(31.25f, 31.25f, 1.0f) + glm::vec3(100000.0f, -100000.0f, 100000.0f);
  }

  const auto mesh = build_mesh(source, {}, 1);

  ASSERT_TRUE(mesh.has_value());
  ASSERT_FALSE(mesh->has_skin);
  ASSERT_EQ(mesh->collision_positions.size(), mesh->vertex_count * 3_sz);
  const auto extent = glm::make_vec3(mesh->bounds_extent.data());
  ASSERT_GT(extent.x, 1900.0f);
  for (auto i = 0_sz; i < mesh->vertex_count; i++) {
    const auto expected = glm::make_vec3(&mesh->collision_positions[i * 3]);
    const auto actual = decode_position(*mesh, i);
    EXPECT_TRUE(glm::all(glm::lessThanEqual(glm::abs(actual - expected), extent / 32767.0f)))
      << "vertex " << i << " decoded to " << actual.x << " " << actual.y << " " << actual.z << " from " << expected.x
      << " " << expected.y << " " << expected.z;
  }
}

TEST(MeshBuilderTest, AFlatMeshDecodesExactlyOnItsFlatAxis) {
  auto source = MeshSource{};
  source.indices = grid_triangles(8, source.positions, source.normals);
  // nothing varies in z, so its half extent is zero and there is nothing to divide by
  for (auto& position : source.positions) {
    position += glm::vec3(1000.0f, -500.0f, 0.0f);
    position.z = 12345.678f;
  }

  const auto mesh = build_mesh(source, {}, 1);

  ASSERT_TRUE(mesh.has_value());
  EXPECT_EQ(mesh->bounds_extent[2], 0.0f);
  EXPECT_EQ(mesh->bounds_center[2], 12345.678f);
  for (auto i = 0_sz; i < mesh->vertex_count; i++) {
    const auto decoded = decode_position(*mesh, i);
    EXPECT_EQ(decoded.z, 12345.678f);
    EXPECT_TRUE(std::isfinite(decoded.x) && std::isfinite(decoded.y));
  }

  // the BLAS transform has no scale to lose on that axis either, only the centre
  const auto transform = read_blob<std::array<f32, 12>>(*mesh, mesh->blas_transform_offset, 0);
  EXPECT_EQ(transform[10], 0.0f);
  EXPECT_EQ(transform[11], 12345.678f);

  for (auto meshlet_index = 0_u32; meshlet_index < mesh->lods[0].meshlet_count; meshlet_index++) {
    const auto bounds = read_blob<GPU::MeshletBounds>(*mesh, mesh->lods[0].meshlet_bounds, meshlet_index);
    const auto [box_min, box_max] = decode_meshlet_box(*mesh, bounds);
    EXPECT_EQ(box_min.z, 12345.678f);
    EXPECT_EQ(box_max.z, 12345.678f);
  }
}

TEST(MeshBuilderTest, AStaticMeshWritesTheTransformTheBLASDecodesWith) {
  auto source = MeshSource{};
  source.indices = box_triangles(glm::vec3(1.0f, 2.0f, 3.0f), source.positions, source.normals);
  for (auto& position : source.positions) {
    position += glm::vec3(10.0f, -20.0f, 30.0f);
  }

  const auto mesh = build_mesh(source, {}, 1);

  ASSERT_TRUE(mesh.has_value());
  ASSERT_NE(mesh->blas_transform_offset, 0);
  // the build requires 16 byte alignment of transformData
  EXPECT_EQ(mesh->blas_transform_offset % 16, 0);
  ASSERT_LE(mesh->blas_transform_offset + sizeof(std::array<f32, 12>), mesh->blob.size());

  // row major 3x4: the half extent on the diagonal, the centre in the last column, the same floats the shader reads
  const auto transform = read_blob<std::array<f32, 12>>(*mesh, mesh->blas_transform_offset, 0);
  const auto expected = std::array<f32, 12>{
    mesh->bounds_extent[0] * 0.5f,
    0.0f,
    0.0f,
    mesh->bounds_center[0],
    0.0f,
    mesh->bounds_extent[1] * 0.5f,
    0.0f,
    mesh->bounds_center[1],
    0.0f,
    0.0f,
    mesh->bounds_extent[2] * 0.5f,
    mesh->bounds_center[2],
  };
  EXPECT_EQ(transform, expected);
  EXPECT_FLOAT_EQ(mesh->bounds_center[0], 10.0f);
  EXPECT_FLOAT_EQ(mesh->bounds_extent[1], 4.0f);

  // what the BLAS sees, snorm through the matrix, is what the shader decodes
  for (auto i = 0_sz; i < mesh->vertex_count; i++) {
    const auto packed = read_blob<glm::u16vec4>(*mesh, mesh->vertex_positions_offset, i);
    const auto snorm = glm::vec3(dequantize_snorm(packed.x), dequantize_snorm(packed.y), dequantize_snorm(packed.z));
    const auto through_matrix = glm::vec3(
      transform[0] * snorm.x + transform[1] * snorm.y + transform[2] * snorm.z + transform[3],
      transform[4] * snorm.x + transform[5] * snorm.y + transform[6] * snorm.z + transform[7],
      transform[8] * snorm.x + transform[9] * snorm.y + transform[10] * snorm.z + transform[11]
    );
    EXPECT_EQ(through_matrix, decode_position(*mesh, i));
    // the cook never emits -32768
    EXPECT_NE(static_cast<i16>(packed.x), std::numeric_limits<i16>::lowest());
  }
}

TEST(MeshBuilderTest, ASkinnedMeshKeepsHalfFloatPositions) {
  auto source = MeshSource{};
  source.indices = box_triangles(glm::vec3(1.0f, 2.0f, 3.0f), source.positions, source.normals);
  source.joints.assign(source.positions.size(), glm::u16vec4(0, 0, 0, 0));
  source.weights.assign(source.positions.size(), glm::vec4(1.0f, 0.0f, 0.0f, 0.0f));

  const auto joint_to_bone = std::array{0_u32};
  const auto inverse_bind_pose = std::array{BoneTransform{}};
  const auto mesh = build_mesh(source, {.joint_to_bone = joint_to_bone, .inverse_bind_pose = inverse_bind_pose}, 1);

  ASSERT_TRUE(mesh.has_value());
  ASSERT_TRUE(mesh->has_skin);
  // no snorm transform for a BLAS that is built over the half float skinning output
  EXPECT_EQ(mesh->blas_transform_offset, 0);
  ASSERT_EQ(mesh->collision_positions.size(), mesh->vertex_count * 3_sz);
  for (auto i = 0_sz; i < mesh->vertex_count; i++) {
    const auto packed = read_blob<glm::u16vec4>(*mesh, mesh->vertex_positions_offset, i);
    const auto expected = glm::make_vec3(&mesh->collision_positions[i * 3]);
    EXPECT_EQ(packed.x, meshopt_quantizeHalf(expected.x));
    EXPECT_EQ(packed.y, meshopt_quantizeHalf(expected.y));
    EXPECT_EQ(packed.z, meshopt_quantizeHalf(expected.z));
  }
}

TEST(MeshBuilderTest, RejectsPositionsThatAreNotFinite) {
  auto source = MeshSource{};
  source.indices = box_triangles(glm::vec3(1.0f), source.positions, source.normals);
  source.positions[3].y = std::numeric_limits<f32>::infinity();

  EXPECT_FALSE(build_mesh(source, {}, 1).has_value());
}

// a grid with a bump in it, so the simplifier has something to weigh and the LOD chain runs to its end
static auto bumpy_grid(u32 cells) -> MeshSource {
  auto source = MeshSource{};
  source.indices = grid_triangles(cells, source.positions, source.normals);
  for (auto& position : source.positions) {
    position.z = std::sin(position.x * 0.3f) * std::cos(position.y * 0.2f) * 5.0f;
  }

  return source;
}

TEST(MeshBuilderTest, ABuildThatOwnsItsSourceMatchesTheOneThatBorrowsIt) {
  const auto source = bumpy_grid(64);

  const auto borrowed = build_mesh(source, {}, GPU::Mesh::MAX_LODS);
  auto owned_source = source;
  const auto owned = build_mesh(std::move(owned_source), {}, MeshBuildOptions{});

  ASSERT_TRUE(borrowed.has_value());
  ASSERT_TRUE(owned.has_value());
  EXPECT_EQ(owned->blob, borrowed->blob);
  EXPECT_EQ(owned->collision_positions, borrowed->collision_positions);
  ASSERT_EQ(owned->lod_count, borrowed->lod_count);
  EXPECT_EQ(owned->vertex_count, borrowed->vertex_count);
  for (auto lod_index = 0_u32; lod_index < owned->lod_count; lod_index++) {
    EXPECT_EQ(std::memcmp(&owned->lods[lod_index], &borrowed->lods[lod_index], sizeof(GPU::MeshLOD)), 0)
      << "lod " << lod_index;
  }
}

TEST(MeshBuilderTest, TheMemoryBoundStartsUnderTheEstimateAndOnlyGoesDown) {
  auto source = bumpy_grid(96);
  const auto shape = MeshBuildShape{
    .index_count = source.indices.size(),
    .vertex_count = source.positions.size(),
    .has_normals = true,
  };
  const auto estimate = estimate_mesh_build_memory(shape);

  auto bounds = std::vector<u64>();
  const auto mesh = build_mesh(std::move(source), {}, {.on_memory_bound = [&bounds](u64 bytes) {
                                 bounds.push_back(bytes);
                               }});

  ASSERT_TRUE(mesh.has_value());
  ASSERT_GT(mesh->lod_count, 1);
  // the weld, the LOD chain and the meshlets of every LOD each get the build past a peak
  ASSERT_GT(bounds.size(), 2);
  EXPECT_LE(bounds.front(), estimate);
  for (auto i = 1_sz; i < bounds.size(); i++) {
    EXPECT_LT(bounds[i], bounds[i - 1]) << "call " << i;
  }

  // what is left at the end is the mesh itself, which the bound has to cover
  EXPECT_GE(bounds.back(), mesh->blob.size() + mesh->collision_positions.size() * sizeof(f32));
}

TEST(MeshBuilderTest, TheEstimateCoversEveryStreamAndFollowsTheLodCount) {
  const auto plain = MeshBuildShape{.index_count = 600'000, .vertex_count = 100'000};
  auto full = plain;
  full.has_normals = true;
  full.has_texcoords = true;
  full.has_skin = true;

  EXPECT_GT(
    estimate_mesh_build_memory(plain),
    plain.index_count * sizeof(u32) + plain.vertex_count * sizeof(glm::vec3)
  );
  EXPECT_GT(estimate_mesh_build_memory(full), estimate_mesh_build_memory(plain));
  // a single LOD never runs the simplifier, the stage that needs the most
  EXPECT_LT(estimate_mesh_build_memory(plain, 1), estimate_mesh_build_memory(plain));

  auto doubled = plain;
  doubled.index_count *= 2;
  doubled.vertex_count *= 2;
  EXPECT_GT(estimate_mesh_build_memory(doubled), estimate_mesh_build_memory(plain));
}

// the LODs after the first are simplified as sparse lists, which measure their error in mesh units. It has to come out
// on the scale of the whole mesh all the same, the culling pass multiplies it by the mesh's size on screen
TEST(MeshBuilderTest, LodErrorsAreRelativeToTheMeshWhateverItsSize) {
  const auto small_source = bumpy_grid(96);
  auto large_source = small_source;
  for (auto& position : large_source.positions) {
    position *= 1024.0f;
  }

  const auto small_mesh = build_mesh(small_source, {}, GPU::Mesh::MAX_LODS);
  const auto large_mesh = build_mesh(large_source, {}, GPU::Mesh::MAX_LODS);

  ASSERT_TRUE(small_mesh.has_value());
  ASSERT_TRUE(large_mesh.has_value());
  ASSERT_GT(small_mesh->lod_count, 2);
  ASSERT_EQ(large_mesh->lod_count, small_mesh->lod_count);
  EXPECT_EQ(small_mesh->lods[0].error, 0.0f);
  for (auto lod_index = 1_u32; lod_index < small_mesh->lod_count; lod_index++) {
    const auto small_error = small_mesh->lods[lod_index].error;
    const auto large_error = large_mesh->lods[lod_index].error;
    EXPECT_GE(small_error, small_mesh->lods[lod_index - 1].error) << "lod " << lod_index;
    // a fraction of the mesh's extent, the chain stops before a LOD is half of it away
    EXPECT_LT(small_error, 1.0f) << "lod " << lod_index;
    EXPECT_NEAR(large_error, small_error, small_error * 0.05f + 1.0e-6f) << "lod " << lod_index;
  }
}
