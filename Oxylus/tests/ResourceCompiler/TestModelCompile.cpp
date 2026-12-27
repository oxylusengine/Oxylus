#include <algorithm>
#include <array>
#include <filesystem>
#include <fmt/format.h>
#include <fstream>
#include <gtest/gtest.h>
#include <meshoptimizer.h>
#include <string>
#include <variant>
#include <vector>

#include "Asset/AssetFile.hpp"
#include "AssetImport.hpp"
#include "ResourceCompiler.hpp"

using namespace ox;

static auto write_bytes(const std::filesystem::path& path, std::span<const u8> bytes) -> void {
  std::filesystem::create_directories(path.parent_path());
  auto out = std::ofstream(path, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const c8*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

static auto write_text(const std::filesystem::path& path, std::string_view text) -> void {
  write_bytes(path, std::span(reinterpret_cast<const u8*>(text.data()), text.size()));
}

// two unit quads side by side, the second one two units over, each as two triangles
static constexpr auto QUAD_INDICES = std::array<u32, 6>{0, 1, 2, 0, 2, 3};

static auto quad_positions(u32 quad) -> std::array<f32, 12> {
  const auto x = static_cast<f32>(quad) * 2.0f;
  return {x, 0.0f, 0.0f, x + 1.0f, 0.0f, 0.0f, x + 1.0f, 1.0f, 0.0f, x, 1.0f, 0.0f};
}

template <typename T>
static auto append(std::vector<u8>& bytes, std::span<const T> values) -> usize {
  const auto offset = bytes.size();
  const auto* begin = reinterpret_cast<const u8*>(values.data());
  bytes.insert(bytes.end(), begin, begin + values.size_bytes());
  while (bytes.size() % 4 != 0) {
    bytes.push_back(0);
  }

  return offset;
}

// a glTF with one node per entry of `node_meshes`, each naming that glTF mesh, and a quad per mesh. Positions and
// indices live in `<stem>.bin`. `scenes` replaces the one scene that has every node
static auto write_plain_gltf(
  const std::filesystem::path& directory,
  std::string_view stem,
  std::span<const u32> node_meshes,
  std::string_view scenes = {}
) -> std::filesystem::path {
  auto mesh_count = 0_u32;
  for (const auto mesh : node_meshes) {
    mesh_count = std::max(mesh_count, mesh + 1);
  }

  auto bin = std::vector<u8>();
  auto views = std::string();
  auto accessors = std::string();
  auto meshes = std::string();
  for (auto mesh = 0_u32; mesh < mesh_count; mesh++) {
    const auto positions = quad_positions(mesh);
    const auto offset = append<f32>(bin, positions);
    views += fmt::format(R"({{"buffer":0,"byteOffset":{},"byteLength":48}},)", offset);
    accessors += fmt::format(
      R"({{"bufferView":{},"componentType":5126,"count":4,"type":"VEC3","min":[{},0,0],"max":[{},1,0]}},)",
      mesh,
      mesh * 2,
      mesh * 2 + 1
    );
    meshes += fmt::format(R"({{"primitives":[{{"attributes":{{"POSITION":{}}},"indices":{}}}]}},)", mesh, mesh_count);
  }

  const auto index_offset = append<u32>(bin, QUAD_INDICES);
  views += fmt::format(R"({{"buffer":0,"byteOffset":{},"byteLength":24}})", index_offset);
  accessors += fmt::format(R"({{"bufferView":{},"componentType":5125,"count":6,"type":"SCALAR"}})", mesh_count);
  meshes.pop_back();

  auto nodes = std::string();
  auto node_list = std::string();
  for (auto i = 0_u32; i < node_meshes.size(); i++) {
    nodes += fmt::format(R"({{"name":"node{}","mesh":{}}},)", i, node_meshes[i]);
    node_list += fmt::format("{},", i);
  }

  nodes.pop_back();
  node_list.pop_back();

  const auto path = directory / fmt::format("{}.gltf", stem);
  write_bytes(directory / fmt::format("{}.bin", stem), bin);
  write_text(
    path,
    fmt::format(
      R"({{"asset":{{"version":"2.0"}},{},"nodes":[{}],"meshes":[{}],)"
      R"("accessors":[{}],"bufferViews":[{}],"buffers":[{{"uri":"{}.bin","byteLength":{}}}]}})",
      scenes.empty() ? fmt::format(R"("scene":0,"scenes":[{{"nodes":[{}]}}])", node_list) : std::string(scenes),
      nodes,
      meshes,
      accessors,
      views,
      stem,
      bin.size()
    )
  );

  return path;
}

// the first quad again, with its positions and indices compressed by EXT_meshopt_compression. The views point at a
// fallback buffer that holds nothing, the bytes are in the second buffer
static auto write_meshopt_gltf(const std::filesystem::path& directory, std::string_view stem) -> std::filesystem::path {
  const auto positions = quad_positions(0);

  auto encoded_positions = std::vector<u8>(meshopt_encodeVertexBufferBound(4, 12));
  encoded_positions.resize(
    meshopt_encodeVertexBuffer(encoded_positions.data(), encoded_positions.size(), positions.data(), 4, 12)
  );
  auto encoded_indices = std::vector<u8>(meshopt_encodeIndexBufferBound(6, 4));
  encoded_indices.resize(
    meshopt_encodeIndexBuffer(encoded_indices.data(), encoded_indices.size(), QUAD_INDICES.data(), 6)
  );

  auto bin = std::vector<u8>();
  const auto positions_offset = append<u8>(bin, encoded_positions);
  const auto indices_offset = append<u8>(bin, encoded_indices);

  const auto path = directory / fmt::format("{}.gltf", stem);
  write_bytes(directory / fmt::format("{}.bin", stem), bin);
  write_text(
    path,
    fmt::format(
      R"({{"asset":{{"version":"2.0"}},"extensionsUsed":["EXT_meshopt_compression"],)"
      R"("extensionsRequired":["EXT_meshopt_compression"],)"
      R"("scene":0,"scenes":[{{"nodes":[0]}}],"nodes":[{{"name":"node0","mesh":0}}],)"
      R"("meshes":[{{"primitives":[{{"attributes":{{"POSITION":0}},"indices":1}}]}}],)"
      R"("accessors":[{{"bufferView":0,"componentType":5126,"count":4,"type":"VEC3","min":[0,0,0],"max":[1,1,0]}},)"
      R"({{"bufferView":1,"componentType":5125,"count":6,"type":"SCALAR"}}],)"
      R"("bufferViews":[)"
      R"({{"buffer":0,"byteOffset":0,"byteLength":48,"byteStride":12,"extensions":{{"EXT_meshopt_compression":)"
      R"({{"buffer":1,"byteOffset":{},"byteLength":{},"byteStride":12,"mode":"ATTRIBUTES","count":4}}}}}},)"
      R"({{"buffer":0,"byteOffset":48,"byteLength":24,"extensions":{{"EXT_meshopt_compression":)"
      R"({{"buffer":1,"byteOffset":{},"byteLength":{},"byteStride":4,"mode":"TRIANGLES","count":6}}}}}}],)"
      R"("buffers":[{{"byteLength":72,"extensions":{{"EXT_meshopt_compression":{{"fallback":true}}}}}},)"
      R"({{"uri":"{}.bin","byteLength":{}}}]}})",
      positions_offset,
      encoded_positions.size(),
      indices_offset,
      encoded_indices.size(),
      stem,
      bin.size()
    )
  );

  return path;
}

// cooks everything under `assets` into `output` and hands back the one model pack's contents
static auto cook_model(
  const std::filesystem::path& assets, const std::filesystem::path& output, std::vector<std::string>* errors = nullptr
) -> option<ModelData> {
  auto session = rc::Session::create();
  if (!session.has_value()) {
    return nullopt;
  }

  const auto cooked = rc::cook_assets(*session, assets, output);
  if (errors != nullptr) {
    *errors = session->get_errors();
  }

  session->destroy();
  if (!cooked) {
    return nullopt;
  }

  for (const auto& entry : std::filesystem::directory_iterator(output)) {
    if (entry.path().extension() != ".oxpack") {
      continue;
    }

    const auto file = AssetFile::unpack(entry.path());
    if (!file.has_value()) {
      continue;
    }

    for (const auto& packed : file->entries) {
      if (const auto* model = std::get_if<ModelData>(&packed.data)) {
        return *model;
      }
    }
  }

  return nullopt;
}

class ModelCompileTest : public ::testing::Test {
protected:
  void SetUp() override {
    root = std::filesystem::temp_directory_path() / "ox_test_model_compile";
    auto error = std::error_code{};
    std::filesystem::remove_all(root, error);
    std::filesystem::create_directories(root);
  }

  void TearDown() override {
    auto error = std::error_code{};
    std::filesystem::remove_all(root, error);
  }

  // the meshes each node with a mesh points at, in node order
  static auto groups_of(const ModelData& model) -> std::vector<std::vector<u32>> {
    auto groups = std::vector<std::vector<u32>>();
    for (const auto& group : model.mesh_groups) {
      if (!group.mesh_indices.empty()) {
        groups.push_back(group.mesh_indices);
      }
    }

    return groups;
  }

  std::filesystem::path root = {};
};

TEST_F(ModelCompileTest, NodesSharingAMeshShareOneBuiltMesh) {
  const auto node_meshes = std::array<u32, 3>{0, 0, 1};
  write_plain_gltf(root / "Assets", "shared", node_meshes);

  auto errors = std::vector<std::string>();
  const auto model = cook_model(root / "Assets", root / "out", &errors);
  ASSERT_TRUE(model.has_value());
  EXPECT_TRUE(errors.empty());

  EXPECT_EQ(model->meshes.size(), 2u);
  const auto groups = groups_of(*model);
  ASSERT_EQ(groups.size(), 3u);
  EXPECT_EQ(groups[0], std::vector<u32>{0});
  EXPECT_EQ(groups[1], std::vector<u32>{0});
  EXPECT_EQ(groups[2], std::vector<u32>{1});
  // the old cook numbered nodes 0, 1, 2 as three meshes
  EXPECT_EQ(model->legacy_mesh_indices, (std::vector<u32>{0, 0, 1}));
}

TEST_F(ModelCompileTest, AModelWithoutRepeatsKeepsItsNumbering) {
  const auto node_meshes = std::array<u32, 2>{0, 1};
  write_plain_gltf(root / "Assets", "distinct", node_meshes);

  const auto model = cook_model(root / "Assets", root / "out");
  ASSERT_TRUE(model.has_value());

  EXPECT_EQ(model->meshes.size(), 2u);
  const auto groups = groups_of(*model);
  ASSERT_EQ(groups.size(), 2u);
  EXPECT_EQ(groups[0], std::vector<u32>{0});
  EXPECT_EQ(groups[1], std::vector<u32>{1});
  EXPECT_TRUE(model->legacy_mesh_indices.empty());
}

TEST_F(ModelCompileTest, OnlyTheDefaultOfSeveralScenesIsImported) {
  const auto node_meshes = std::array<u32, 3>{0, 1, 2};
  write_plain_gltf(
    root / "Assets",
    "scenes",
    node_meshes,
    R"("scene":1,"scenes":[{"name":"extra","nodes":[0]},{"name":"main","nodes":[1,2]}])"
  );

  auto errors = std::vector<std::string>();
  const auto model = cook_model(root / "Assets", root / "out", &errors);
  ASSERT_TRUE(model.has_value());
  EXPECT_TRUE(errors.empty());

  EXPECT_EQ(model->meshes.size(), 2u);
  ASSERT_EQ(model->mesh_groups.size(), 3u);
  EXPECT_EQ(model->mesh_groups[0].name, "main");
  EXPECT_EQ(model->mesh_groups[1].name, "node1");
  EXPECT_EQ(model->mesh_groups[2].name, "node2");
}

TEST_F(ModelCompileTest, ADefaultSceneThatDoesNotExistFailsTheModel) {
  const auto node_meshes = std::array<u32, 1>{0};
  write_plain_gltf(root / "Assets", "sceneless", node_meshes, R"("scene":3,"scenes":[{"nodes":[0]}])");

  auto errors = std::vector<std::string>();
  EXPECT_FALSE(cook_model(root / "Assets", root / "out", &errors).has_value());

  const auto is_reported = std::ranges::any_of(errors, [](const std::string& error) {
    return error.contains("sceneless.gltf") && error.contains("asks for scene 3 and has 1");
  });
  EXPECT_TRUE(is_reported);
}

TEST_F(ModelCompileTest, MeshoptCompressedPrimitiveMatchesTheUncompressedOne) {
  const auto node_meshes = std::array<u32, 1>{0};
  write_plain_gltf(root / "plain", "quad", node_meshes);
  write_meshopt_gltf(root / "compressed", "quad");

  const auto plain = cook_model(root / "plain", root / "plain_out");
  auto errors = std::vector<std::string>();
  const auto compressed = cook_model(root / "compressed", root / "compressed_out", &errors);
  ASSERT_TRUE(plain.has_value());
  ASSERT_TRUE(compressed.has_value());
  EXPECT_TRUE(errors.empty());

  ASSERT_EQ(plain->meshes.size(), 1u);
  ASSERT_EQ(compressed->meshes.size(), 1u);
  const auto& expected = plain->meshes[0];
  const auto& actual = compressed->meshes[0];
  EXPECT_EQ(actual.vertex_count, 4u);
  EXPECT_EQ(actual.vertex_count, expected.vertex_count);
  ASSERT_FALSE(actual.collision_positions.empty());
  EXPECT_EQ(actual.collision_positions, expected.collision_positions);
  EXPECT_EQ(actual.blob, expected.blob);
}

TEST_F(ModelCompileTest, EditingAnExternalBufferChangesTheSourceHash) {
  const auto node_meshes = std::array<u32, 1>{0};
  const auto gltf = write_plain_gltf(root, "hashed", node_meshes);
  const auto bin = root / "hashed.bin";

  const auto before = rc::source_hash(gltf);
  EXPECT_EQ(rc::source_hash(gltf), before);
  EXPECT_NE(before, 0u);

  // same size and the file system's clock may not have ticked, so the edit also moves the modification time
  auto contents = std::vector<u8>(std::filesystem::file_size(bin));
  {
    auto in = std::ifstream(bin, std::ios::binary);
    in.read(reinterpret_cast<c8*>(contents.data()), static_cast<std::streamsize>(contents.size()));
  }

  contents[0] ^= 0xFF;
  write_bytes(bin, contents);
  std::filesystem::last_write_time(bin, std::filesystem::last_write_time(bin) + std::chrono::seconds(5));
  const auto after = rc::source_hash(gltf);
  EXPECT_NE(after, before);

  // a buffer that is gone still hashes, to something else, rather than failing the cook
  std::filesystem::remove(bin);
  const auto missing = rc::source_hash(gltf);
  EXPECT_NE(missing, 0u);
  EXPECT_NE(missing, after);
  EXPECT_EQ(rc::source_hash(gltf), missing);
}

// ---- streaming cook, mapped buffers ----

static auto read_bytes(const std::filesystem::path& path) -> std::vector<u8> {
  auto in = std::ifstream(path, std::ios::binary);
  auto bytes = std::vector<u8>();
  in.seekg(0, std::ios::end);
  bytes.resize(static_cast<usize>(in.tellg()));
  in.seekg(0, std::ios::beg);
  in.read(reinterpret_cast<c8*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));

  return bytes;
}

static auto base64_encode(std::span<const u8> bytes) -> std::string {
  constexpr auto alphabet = std::string_view("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/");
  auto text = std::string();
  for (auto i = 0_sz; i < bytes.size(); i += 3) {
    const auto remaining = bytes.size() - i;
    const auto triple = (static_cast<u32>(bytes[i]) << 16) |
                        (remaining > 1 ? static_cast<u32>(bytes[i + 1]) << 8 : 0u) |
                        (remaining > 2 ? static_cast<u32>(bytes[i + 2]) : 0u);
    text.push_back(alphabet[(triple >> 18) & 63]);
    text.push_back(alphabet[(triple >> 12) & 63]);
    text.push_back(remaining > 1 ? alphabet[(triple >> 6) & 63] : '=');
    text.push_back(remaining > 2 ? alphabet[triple & 63] : '=');
  }

  return text;
}

enum class BufferStorage {
  External,
  DataUri,
  Glb,
};

struct GridModel {
  std::filesystem::path model = {};
  // the external buffer file, empty for the other storages
  std::filesystem::path bin = {};
  u64 bin_size = 0;
};

// one mesh per entry of `grids`, each an n by n grid of quads, so the sizes are what the entries say. `uri` is how the
// external buffer is named in the json, percent-encoded as it would be, and `bin_relative` is where that file really is
static auto write_grid_model(
  const std::filesystem::path& directory,
  std::string_view stem,
  std::span<const u32> grids,
  BufferStorage storage,
  std::string_view uri = {},
  const std::filesystem::path& bin_relative = {}
) -> GridModel {
  auto bin = std::vector<u8>();
  auto views = std::string();
  auto accessors = std::string();
  auto meshes = std::string();
  auto nodes = std::string();
  auto node_list = std::string();
  for (auto mesh = 0_u32; mesh < grids.size(); mesh++) {
    const auto n = grids[mesh];
    auto positions = std::vector<f32>();
    for (auto j = 0_u32; j <= n; j++) {
      for (auto i = 0_u32; i <= n; i++) {
        positions.push_back(static_cast<f32>(i) + static_cast<f32>(mesh) * 100.0f);
        positions.push_back(static_cast<f32>(j));
        positions.push_back(0.0f);
      }
    }

    auto indices = std::vector<u32>();
    for (auto j = 0_u32; j < n; j++) {
      for (auto i = 0_u32; i < n; i++) {
        const auto a = j * (n + 1) + i;
        const auto b = a + 1;
        const auto c = a + n + 1;
        const auto d = c + 1;
        for (const auto corner : {a, b, d, a, d, c}) {
          indices.push_back(corner);
        }
      }
    }

    const auto positions_offset = append<f32>(bin, positions);
    const auto indices_offset = append<u32>(bin, indices);
    views += fmt::format(
      R"({{"buffer":0,"byteOffset":{},"byteLength":{}}},{{"buffer":0,"byteOffset":{},"byteLength":{}}},)",
      positions_offset,
      positions.size() * sizeof(f32),
      indices_offset,
      indices.size() * sizeof(u32)
    );
    accessors += fmt::format(
      R"({{"bufferView":{},"componentType":5126,"count":{},"type":"VEC3","min":[{},0,0],"max":[{},{},0]}},)"
      R"({{"bufferView":{},"componentType":5125,"count":{},"type":"SCALAR"}},)",
      mesh * 2,
      positions.size() / 3,
      static_cast<f32>(mesh) * 100.0f,
      static_cast<f32>(n) + static_cast<f32>(mesh) * 100.0f,
      n,
      mesh * 2 + 1,
      indices.size()
    );
    meshes += fmt::format(
      R"({{"primitives":[{{"attributes":{{"POSITION":{}}},"indices":{}}}]}},)",
      mesh * 2,
      mesh * 2 + 1
    );
    nodes += fmt::format(R"({{"name":"node{}","mesh":{}}},)", mesh, mesh);
    node_list += fmt::format("{},", mesh);
  }

  for (auto* text : {&views, &accessors, &meshes, &nodes, &node_list}) {
    text->pop_back();
  }

  auto buffer = std::string();
  switch (storage) {
    case BufferStorage::External: buffer = fmt::format(R"({{"uri":"{}","byteLength":{}}})", uri, bin.size()); break;
    case BufferStorage::DataUri:
      buffer = fmt::format(
        R"({{"uri":"data:application/octet-stream;base64,{}","byteLength":{}}})",
        base64_encode(bin),
        bin.size()
      );
      break;
    case BufferStorage::Glb: buffer = fmt::format(R"({{"byteLength":{}}})", bin.size()); break;
  }

  const auto json = fmt::format(
    R"({{"asset":{{"version":"2.0"}},"scene":0,"scenes":[{{"nodes":[{}]}}],"nodes":[{}],"meshes":[{}],)"
    R"("accessors":[{}],"bufferViews":[{}],"buffers":[{}]}})",
    node_list,
    nodes,
    meshes,
    accessors,
    views,
    buffer
  );

  auto result = GridModel{.bin_size = bin.size()};
  if (storage == BufferStorage::Glb) {
    auto padded_json = json;
    while (padded_json.size() % 4 != 0) {
      padded_json.push_back(' ');
    }

    auto glb = std::vector<u8>();
    const auto put_u32 = [&glb](u32 value) {
      for (auto shift = 0; shift < 32; shift += 8) {
        glb.push_back(static_cast<u8>((value >> shift) & 0xFF));
      }
    };
    put_u32(0x46546C67);
    put_u32(2);
    put_u32(static_cast<u32>(12 + 8 + padded_json.size() + 8 + bin.size()));
    put_u32(static_cast<u32>(padded_json.size()));
    put_u32(0x4E4F534A);
    glb.insert(glb.end(), padded_json.begin(), padded_json.end());
    put_u32(static_cast<u32>(bin.size()));
    put_u32(0x004E4942);
    glb.insert(glb.end(), bin.begin(), bin.end());

    result.model = directory / fmt::format("{}.glb", stem);
    write_bytes(result.model, glb);

    return result;
  }

  result.model = directory / fmt::format("{}.gltf", stem);
  write_text(result.model, json);
  if (storage == BufferStorage::External) {
    result.bin = directory / bin_relative;
    write_bytes(result.bin, bin);
  }

  return result;
}

static constexpr auto GRID_SIZES = std::array<u32, 12>{3, 17, 5, 1, 24, 9, 2, 13, 7, 20, 4, 11};

// what a session cooks `assets` into `output` with, and the one pack that came out of it
static auto cook_into(
  const std::filesystem::path& assets,
  const std::filesystem::path& output,
  const rc::SessionCreateInfo& info,
  std::vector<std::string>* errors = nullptr
) -> option<std::filesystem::path> {
  auto session = rc::Session::create(info);
  if (!session.has_value()) {
    return nullopt;
  }

  const auto cooked = rc::cook_assets(*session, assets, output);
  if (errors != nullptr) {
    *errors = session->get_errors();
  }

  session->destroy();
  if (!cooked) {
    return nullopt;
  }

  auto pack = option<std::filesystem::path>(nullopt);
  for (const auto& entry : std::filesystem::directory_iterator(output)) {
    if (entry.path().extension() == ".tmp") {
      return nullopt;
    }

    if (entry.path().extension() == ".oxpack") {
      pack = entry.path();
    }
  }

  return pack;
}

static auto model_of(const AssetFile& file) -> const ModelData* {
  for (const auto& entry : file.entries) {
    if (const auto* model = std::get_if<ModelData>(&entry.data)) {
      return model;
    }
  }

  return nullptr;
}

class StreamingCookTest : public ModelCompileTest {};

TEST_F(StreamingCookTest, PacksAreByteIdenticalWhateverTheBudgetOrThreadCount) {
  write_grid_model(root / "Assets", "grids", GRID_SIZES, BufferStorage::External, "grids.bin", "grids.bin");

  // the first cook writes the sidecar, the rest read the same UUIDs out of it
  const auto reference = cook_into(root / "Assets", root / "out_reference", {});
  ASSERT_TRUE(reference.has_value());
  const auto expected = read_bytes(*reference);
  ASSERT_FALSE(expected.empty());

  const auto again = cook_into(root / "Assets", root / "out_again", {});
  ASSERT_TRUE(again.has_value());
  EXPECT_EQ(read_bytes(*again), expected);

  // one byte of budget leaves room for a single mesh at a time
  const auto tiny = cook_into(root / "Assets", root / "out_tiny", {.memory_budget = 1});
  ASSERT_TRUE(tiny.has_value());
  EXPECT_EQ(read_bytes(*tiny), expected);

  // a budget that holds a few of the meshes
  const auto some = cook_into(root / "Assets", root / "out_some", {.memory_budget = 200'000});
  ASSERT_TRUE(some.has_value());
  EXPECT_EQ(read_bytes(*some), expected);

  const auto single_thread = cook_into(root / "Assets", root / "out_one", {.thread_count = 1});
  ASSERT_TRUE(single_thread.has_value());
  EXPECT_EQ(read_bytes(*single_thread), expected);

  const auto tiny_single_thread = cook_into(
    root / "Assets",
    root / "out_one_tiny",
    {.thread_count = 1, .memory_budget = 1}
  );
  ASSERT_TRUE(tiny_single_thread.has_value());
  EXPECT_EQ(read_bytes(*tiny_single_thread), expected);

  const auto many_threads = cook_into(root / "Assets", root / "out_many", {.thread_count = 8, .memory_budget = 1});
  ASSERT_TRUE(many_threads.has_value());
  EXPECT_EQ(read_bytes(*many_threads), expected);
}

TEST_F(StreamingCookTest, CookedMeshesMatchTheOnesBuiltWithoutAWriter) {
  const auto
    source = write_grid_model(root / "Assets", "grids", GRID_SIZES, BufferStorage::External, "grids.bin", "grids.bin");

  const auto pack = cook_into(root / "Assets", root / "out", {.memory_budget = 1});
  ASSERT_TRUE(pack.has_value());
  const auto file = AssetFile::unpack(*pack);
  ASSERT_TRUE(file.has_value());
  const auto* cooked = model_of(*file);
  ASSERT_NE(cooked, nullptr);

  // no writer: every mesh stays in memory, the way every other caller of the compiler gets it
  auto session = rc::Session::create();
  ASSERT_TRUE(session.has_value());
  auto direct = session->process(rc::ModelCompileRequest{.path = source.model, .name = "grids.gltf"});
  ASSERT_TRUE(direct.has_value());
  session->destroy();

  ASSERT_EQ(cooked->meshes.size(), GRID_SIZES.size());
  ASSERT_EQ(direct->model.meshes.size(), GRID_SIZES.size());
  for (auto i = 0_sz; i < GRID_SIZES.size(); i++) {
    const auto& actual = cooked->meshes[i];
    const auto& expected = direct->model.meshes[i];
    EXPECT_EQ(actual.name, expected.name) << i;
    EXPECT_EQ(actual.vertex_count, expected.vertex_count) << i;
    EXPECT_EQ(actual.lod_count, expected.lod_count) << i;
    EXPECT_EQ(actual.bounds_center, expected.bounds_center) << i;
    EXPECT_EQ(actual.bounds_extent, expected.bounds_extent) << i;
    EXPECT_FALSE(expected.blob.empty()) << i;
    EXPECT_EQ(actual.blob, expected.blob) << i;
    ASSERT_FALSE(expected.collision_positions.empty()) << i;
    EXPECT_EQ(actual.collision_positions, expected.collision_positions) << i;
  }
}

TEST_F(StreamingCookTest, ABufferShorterThanItsByteLengthIsReportedAndSkipped) {
  const auto
    source = write_grid_model(root / "Assets", "short", GRID_SIZES, BufferStorage::External, "short.bin", "short.bin");
  std::filesystem::resize_file(source.bin, source.bin_size / 2);

  auto errors = std::vector<std::string>();
  const auto model = cook_model(root / "Assets", root / "out", &errors);
  ASSERT_TRUE(model.has_value());

  auto reported = false;
  for (const auto& error : errors) {
    reported = reported || error.find("short.bin") != std::string::npos;
  }

  EXPECT_TRUE(reported);
  // nothing was read out of bounds, every primitive that used the buffer is an empty placeholder
  ASSERT_EQ(model->meshes.size(), GRID_SIZES.size());
  for (const auto& mesh : model->meshes) {
    EXPECT_EQ(mesh.vertex_count, 0u);
    EXPECT_TRUE(mesh.blob.empty());
  }
}

TEST_F(StreamingCookTest, AMissingBufferFileFailsTheModelAndLeavesNoTempFile) {
  write_grid_model(root / "Assets", "gone", GRID_SIZES, BufferStorage::External, "gone.bin", "gone.bin");
  std::filesystem::remove(root / "Assets" / "gone.bin");

  auto errors = std::vector<std::string>();
  EXPECT_FALSE(cook_model(root / "Assets", root / "out", &errors).has_value());
  EXPECT_FALSE(errors.empty());

  for (const auto& entry : std::filesystem::directory_iterator(root / "out")) {
    EXPECT_NE(entry.path().extension(), ".tmp");
    EXPECT_NE(entry.path().extension(), ".oxpack");
  }
}

TEST_F(StreamingCookTest, APercentEncodedUriInASubdirectoryResolves) {
  const auto sizes = std::array<u32, 2>{3, 6};
  write_grid_model(
    root / "Assets",
    "spaced",
    sizes,
    BufferStorage::External,
    "sub%20dir/my%20model.bin",
    std::filesystem::path("sub dir") / "my model.bin"
  );

  auto errors = std::vector<std::string>();
  const auto model = cook_model(root / "Assets", root / "out", &errors);
  ASSERT_TRUE(model.has_value());
  EXPECT_TRUE(errors.empty());
  ASSERT_EQ(model->meshes.size(), 2u);
  EXPECT_EQ(model->meshes[0].vertex_count, 16u);
  EXPECT_EQ(model->meshes[1].vertex_count, 49u);
}

TEST_F(StreamingCookTest, DataUriAndGlbBuffersCookTheSameMeshesAsAnExternalOne) {
  const auto sizes = std::array<u32, 3>{4, 8, 2};
  write_grid_model(root / "external", "model", sizes, BufferStorage::External, "model.bin", "model.bin");
  write_grid_model(root / "embedded", "model", sizes, BufferStorage::DataUri);
  write_grid_model(root / "binary", "model", sizes, BufferStorage::Glb);

  const auto external = cook_model(root / "external", root / "external_out");
  auto errors = std::vector<std::string>();
  const auto embedded = cook_model(root / "embedded", root / "embedded_out", &errors);
  const auto binary = cook_model(root / "binary", root / "binary_out", &errors);
  ASSERT_TRUE(external.has_value());
  ASSERT_TRUE(embedded.has_value());
  ASSERT_TRUE(binary.has_value());
  EXPECT_TRUE(errors.empty());

  ASSERT_EQ(embedded->meshes.size(), external->meshes.size());
  ASSERT_EQ(binary->meshes.size(), external->meshes.size());
  for (auto i = 0_sz; i < external->meshes.size(); i++) {
    EXPECT_GT(external->meshes[i].vertex_count, 0u);
    EXPECT_EQ(embedded->meshes[i].blob, external->meshes[i].blob) << i;
    EXPECT_EQ(binary->meshes[i].blob, external->meshes[i].blob) << i;
    EXPECT_EQ(binary->meshes[i].collision_positions, external->meshes[i].collision_positions) << i;
  }
}

TEST_F(StreamingCookTest, AFailedRecookKeepsThePreviousPackAndLeavesNoTempFile) {
  const auto sizes = std::array<u32, 3>{4, 8, 2};
  const auto source = write_grid_model(root / "Assets", "keep", sizes, BufferStorage::External, "keep.bin", "keep.bin");

  auto session = rc::Session::create();
  ASSERT_TRUE(session.has_value());
  const auto first = rc::import_asset(*session, root / "out", source.model);
  ASSERT_TRUE(static_cast<bool>(first.uuid));

  auto pack = option<std::filesystem::path>(nullopt);
  for (const auto& entry : std::filesystem::directory_iterator(root / "out")) {
    if (entry.path().extension() == ".oxpack") {
      pack = entry.path();
    }
  }

  ASSERT_TRUE(pack.has_value());
  const auto good_pack = read_bytes(*pack);
  ASSERT_FALSE(good_pack.empty());

  // the buffer goes away, so the model's hash moves, it recooks, and the cook fails after the pack was begun
  auto remove_error = std::error_code{};
  ASSERT_TRUE(std::filesystem::remove(source.bin, remove_error)) << remove_error.message();
  const auto second = rc::import_asset(*session, root / "out", source.model);
  EXPECT_FALSE(static_cast<bool>(second.uuid));
  EXPECT_FALSE(session->get_errors().empty());
  session->destroy();

  EXPECT_EQ(read_bytes(*pack), good_pack);
  for (const auto& entry : std::filesystem::directory_iterator(root / "out")) {
    EXPECT_NE(entry.path().extension(), ".tmp") << entry.path();
  }
}
