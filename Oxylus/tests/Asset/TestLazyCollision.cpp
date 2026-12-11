#include <algorithm>
#include <atomic>
#include <fstream>
#include <gtest/gtest.h>
#include <thread>
#include <vector>

#include "Asset/AssetFile.hpp"
#include "Asset/MeshBuilder.hpp"
#include "Asset/Model.hpp"
#include "Utils/Log.hpp"

using namespace ox;

namespace ox {
// defined in AssetManager_Model.cpp, not part of a header
auto to_collision_mesh(const ModelData::Mesh& mesh) -> Model::CollisionMesh;
} // namespace ox

// a grid of quads, enough triangles for the simplifier to make several LODs out of
static auto grid_mesh(u32 cells, std::string name) -> ModelData::Mesh {
  auto source = MeshSource{};
  source.name = std::move(name);
  const auto stride = cells + 1;
  for (auto y = 0_u32; y <= cells; y++) {
    for (auto x = 0_u32; x <= cells; x++) {
      source.positions.emplace_back(static_cast<f32>(x) * 0.37f, static_cast<f32>(y) * 0.11f, static_cast<f32>(x ^ y));
      source.normals.emplace_back(0.0f, 0.0f, 1.0f);
    }
  }

  for (auto y = 0_u32; y < cells; y++) {
    for (auto x = 0_u32; x < cells; x++) {
      const auto i = y * stride + x;
      for (const auto corner : {i, i + 1, i + stride, i + 1, i + stride + 1, i + stride}) {
        source.indices.push_back(corner);
      }
    }
  }

  auto mesh = build_mesh(source);
  EXPECT_TRUE(mesh.has_value());

  return mesh ? std::move(*mesh) : ModelData::Mesh{};
}

static auto read_file_bytes(const std::filesystem::path& path) -> std::vector<u8> {
  auto in = std::ifstream(path, std::ios::binary);

  return std::vector<u8>(std::istreambuf_iterator<c8>(in), std::istreambuf_iterator<c8>());
}

static auto same_collision(const Model::CollisionMesh& lhs, const Model::CollisionMesh& rhs) -> bool {
  return std::ranges::equal(lhs.positions, rhs.positions) && std::ranges::equal(lhs.indices, rhs.indices);
}

class LazyCollisionTest : public ::testing::Test {
protected:
  void SetUp() override {
    loguru::g_stderr_verbosity = loguru::Verbosity_OFF;

    directory = std::filesystem::temp_directory_path() / "ox_lazy_collision_test";
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);

    // three meshes of different sizes, the biggest with LODs
    auto data = ModelData{};
    data.name = "lazy";
    data.meshes.push_back(grid_mesh(2, "small"));
    data.meshes.push_back(grid_mesh(9, "medium"));
    data.meshes.push_back(grid_mesh(40, "large"));
    for (const auto& mesh : data.meshes) {
      eager.push_back(to_collision_mesh(mesh));
    }

    path = directory / "lazy.oxpack";
    pack(std::move(data), 5);
  }

  void TearDown() override { std::filesystem::remove_all(directory); }

  // `source_hash` is what tells a recooked pack from the one a model loaded
  auto pack(ModelData&& data, u64 source_hash) const -> void {
    auto file = AssetFile{.source_hash = source_hash};
    file.add_entry(std::move(data));
    ASSERT_TRUE(file.pack(path));
  }

  // a model loaded the way the loader does it: metadata only, collision left in the pack
  auto make_model(Model& model) const -> void {
    auto deferred = AssetFile::open_deferred(path);
    ASSERT_TRUE(deferred.has_value());
    const auto* data = std::get_if<ModelData>(&deferred->file.entries[0].data);
    ASSERT_NE(data, nullptr);
    model.use_pack_collision(*data, path, deferred->reader->header().source_hash);
  }

  std::filesystem::path directory = {};
  std::filesystem::path path = {};
  std::vector<Model::CollisionMesh> eager = {};
};

TEST_F(LazyCollisionTest, MatchesTheEagerCollisionOfTheSameModelData) {
  auto model = Model{};
  make_model(model);

  ASSERT_EQ(eager.size(), 3_sz);
  for (auto i = 0_sz; i < eager.size(); i++) {
    SCOPED_TRACE(i);
    const auto lazy = model.collision_mesh(i);
    ASSERT_NE(lazy, nullptr);
    ASSERT_FALSE(eager[i].positions.empty());
    ASSERT_FALSE(eager[i].indices.empty());
    EXPECT_TRUE(same_collision(*lazy, eager[i]));
    // decoded once: the second call is the object the first one stored
    EXPECT_EQ(model.collision_mesh(i), lazy);
  }
}

TEST_F(LazyCollisionTest, ASmallerOrLargerMeshIndexIsNull) {
  auto model = Model{};
  EXPECT_EQ(model.collision_mesh(0), nullptr);

  make_model(model);
  EXPECT_EQ(model.collision_mesh(3), nullptr);
  EXPECT_EQ(model.collision_mesh(~0_sz), nullptr);
}

TEST_F(LazyCollisionTest, SeveralThreadsGetOneDecodedObjectEach) {
  auto model = Model{};
  make_model(model);

  constexpr static auto THREAD_COUNT = 8_sz;
  auto go = std::atomic<bool>(false);
  auto results = std::vector<std::vector<std::shared_ptr<const Model::CollisionMesh>>>(
    THREAD_COUNT,
    std::vector<std::shared_ptr<const Model::CollisionMesh>>(eager.size())
  );
  auto threads = std::vector<std::thread>();
  for (auto t = 0_sz; t < THREAD_COUNT; t++) {
    threads.emplace_back([&, t] {
      while (!go.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }

      // the meshes in a different order per thread, so they collide on different ones
      for (auto step = 0_sz; step < eager.size(); step++) {
        const auto i = (step + t) % eager.size();
        results[t][i] = model.collision_mesh(i);
      }
    });
  }

  go.store(true, std::memory_order_release);
  for (auto& thread : threads) {
    thread.join();
  }

  for (auto i = 0_sz; i < eager.size(); i++) {
    SCOPED_TRACE(i);
    ASSERT_NE(results[0][i], nullptr);
    EXPECT_TRUE(same_collision(*results[0][i], eager[i]));
    for (auto t = 1_sz; t < THREAD_COUNT; t++) {
      EXPECT_EQ(results[t][i], results[0][i]) << "thread " << t;
    }
  }
}

TEST_F(LazyCollisionTest, ARecookedPackIsNotReadWithTheOldChunkRefs) {
  auto model = Model{};
  make_model(model);
  // decoded before the recook, so it stays what it was
  const auto before = model.collision_mesh(0);
  ASSERT_NE(before, nullptr);

  // another cook of the same path whose layout differs, under a new source hash
  auto data = ModelData{};
  data.meshes.push_back(grid_mesh(30, "other"));
  data.meshes.push_back(grid_mesh(3, "other 2"));
  data.meshes.push_back(grid_mesh(5, "other 3"));
  pack(std::move(data), 6);

  EXPECT_EQ(model.collision_mesh(1), nullptr);
  EXPECT_EQ(model.collision_mesh(2), nullptr);
  EXPECT_EQ(model.collision_mesh(0), before);
  EXPECT_TRUE(same_collision(*model.collision_mesh(0), eager[0]));
}

TEST_F(LazyCollisionTest, AMissingPackGivesNullInsteadOfThrowing) {
  auto model = Model{};
  make_model(model);
  std::filesystem::remove(path);

  EXPECT_EQ(model.collision_mesh(0), nullptr);
  EXPECT_EQ(model.collision_mesh(0), nullptr);
}

TEST_F(LazyCollisionTest, ACorruptChunkFailsThatMeshOnly) {
  auto deferred = AssetFile::open_deferred(path);
  ASSERT_TRUE(deferred.has_value());
  const auto& meshes = std::get<ModelData>(deferred->file.entries[0].data).meshes;
  const auto chunk = meshes[1].collision_positions_chunk;
  ASSERT_GT(chunk.stored_size, 16u);
  auto model = Model{};
  model.use_pack_collision(std::get<ModelData>(deferred->file.entries[0].data), path, 5);
  // the mapping has to go before the file can be rewritten
  deferred.reset();

  auto bytes = read_file_bytes(path);
  // the frame header is intact so the ref still validates, its blocks are what goes
  for (auto i = chunk.offset + 12; i < chunk.offset + chunk.stored_size; i++) {
    bytes[i] = 0xFF;
  }
  {
    auto out = std::ofstream(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const c8*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  }

  EXPECT_EQ(model.collision_mesh(1), nullptr);
  // and it stays failed, without another read
  EXPECT_EQ(model.collision_mesh(1), nullptr);

  const auto first = model.collision_mesh(0);
  ASSERT_NE(first, nullptr);
  EXPECT_TRUE(same_collision(*first, eager[0]));
  const auto last = model.collision_mesh(2);
  ASSERT_NE(last, nullptr);
  EXPECT_TRUE(same_collision(*last, eager[2]));
}

TEST_F(LazyCollisionTest, InMemoryModelsSupplyTheirOwnCollision) {
  auto model = Model{};
  EXPECT_EQ(model.collision_mesh(0), nullptr);

  model.use_in_memory_collision(2);
  // nothing set yet, and nothing in a pack to fall back on
  EXPECT_EQ(model.collision_mesh(0), nullptr);

  auto triangle = Model::CollisionMesh{.positions = {{0.0f, 0.0f, 0.0f}, {1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}}};
  triangle.indices = {0, 1, 2};
  model.set_collision_mesh(1, Model::CollisionMesh(triangle));
  model.set_collision_mesh(7, Model::CollisionMesh(triangle));

  EXPECT_EQ(model.collision_mesh(0), nullptr);
  ASSERT_NE(model.collision_mesh(1), nullptr);
  EXPECT_TRUE(same_collision(*model.collision_mesh(1), triangle));
  EXPECT_EQ(model.collision_mesh(7), nullptr);
}
