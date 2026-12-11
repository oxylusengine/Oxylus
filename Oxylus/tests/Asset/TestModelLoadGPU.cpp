#include <VkBootstrap.h>
#include <algorithm>
#include <array>
#include <fstream>
#include <gtest/gtest.h>
#include <memory>
#include <span>
#include <string_view>
#include <vector>
#include <vir/Allocator.hpp>
#include <vir/Context.hpp>

#ifdef OX_PLATFORM_LINUX
  #include <dlfcn.h>
  #include <link.h>
#endif

#include "Asset/AssetFile.hpp"
#include "Asset/AssetManager.hpp"
#include "Asset/MeshBuilder.hpp"
#include "Asset/Model.hpp"
#include "Audio/AudioEngine.hpp"
#include "Core/App.hpp"
#include "Render/RenderContext.hpp"
#include "Utils/Log.hpp"

namespace ox {
// defined in AssetManager_Model.cpp, not part of a header
auto to_collision_mesh(const ModelData::Mesh& mesh) -> Model::CollisionMesh;

static auto retain_model_load_driver_modules() -> void {
#ifdef OX_PLATFORM_LINUX
  // keep driver process globals visible to leak checking after the Vulkan loader closes them
  dl_iterate_phdr(
    [](dl_phdr_info* info, usize, void*) -> i32 {
      const auto path = std::string_view(info->dlpi_name);
      if (path.find("libvulkan_") != std::string_view::npos || path.find("libVkLayer_") != std::string_view::npos) {
        if (auto* module = dlopen(info->dlpi_name, RTLD_LAZY | RTLD_NOLOAD | RTLD_NODELETE)) {
          dlclose(module);
        }
      }

      return 0;
    },
    nullptr
  );
#endif
}

// a grid of quads, enough triangles for the simplifier to make several LODs out of
static auto grid_mesh(u32 cells, std::string name) -> ModelData::Mesh {
  auto source = MeshSource{};
  source.name = std::move(name);
  const auto stride = cells + 1;
  for (auto y = 0_u32; y <= cells; y++) {
    for (auto x = 0_u32; x <= cells; x++) {
      source.positions.emplace_back(static_cast<f32>(x) * 0.37f, static_cast<f32>(y) * 0.11f, static_cast<f32>(x ^ y));
      source.normals.emplace_back(0.0f, 0.0f, 1.0f);
      source.texcoords.emplace_back(static_cast<f32>(x) / static_cast<f32>(cells), static_cast<f32>(y) / 7.0f);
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

static auto relative(u64 address, u64 base) -> u64 { return address == 0 ? 0 : address - base; }

static auto same_collision(const Model::CollisionMesh& lhs, const Model::CollisionMesh& rhs) -> bool {
  return std::ranges::equal(lhs.positions, rhs.positions) && std::ranges::equal(lhs.indices, rhs.indices);
}

class ModelLoadGPUTest : public ::testing::Test {
protected:
  void SetUp() override {
    loguru::g_stderr_verbosity = loguru::Verbosity_OFF;

    auto instance = vkb::InstanceBuilder{}
                      .set_headless()
                      .require_api_version(1, 3, 0)
                      .enable_extension(VK_KHR_SURFACE_EXTENSION_NAME)
                      .build();
    if (!instance) {
      GTEST_SKIP() << "headless Vulkan instance unavailable: " << instance.error().message();
    }

    vkb_instance = *instance;

    auto features12 = VkPhysicalDeviceVulkan12Features{};
    features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    features12.timelineSemaphore = VK_TRUE;
    features12.bufferDeviceAddress = VK_TRUE;
    auto features13 = VkPhysicalDeviceVulkan13Features{};
    features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    features13.synchronization2 = VK_TRUE;
    const auto physical = vkb::PhysicalDeviceSelector(vkb_instance)
                            .require_present(false)
                            .set_minimum_version(1, 3)
                            .add_required_extension(VK_KHR_SWAPCHAIN_EXTENSION_NAME)
                            .set_required_features_12(features12)
                            .set_required_features_13(features13)
                            .select();
    if (!physical) {
      GTEST_SKIP() << "no Vulkan device to load meshes onto: " << physical.error().message();
    }

    const auto device = vkb::DeviceBuilder(*physical).build();
    ASSERT_TRUE(device) << device.error().message();
    vkb_device = *device;

    auto context = vir::Context::create(
      {.instance = vkb_instance.instance,
       .physical_device = physical->physical_device,
       .device = vkb_device.device,
       .get_instance_proc_addr = vkb_instance.fp_vkGetInstanceProcAddr}
    );
    ASSERT_TRUE(context);
    const auto queue = vkb_device.get_queue_index(vkb::QueueType::graphics);
    ASSERT_TRUE(queue);
    ASSERT_TRUE((*context)->create_command_queue(*queue, vir::DomainFlag::Graphics));

    auto render = std::make_unique<RenderContext>();
    ASSERT_TRUE(render->initialize_graph(std::move(*context)));

    static char arg0[] = "TestModelLoadGPU";
    static char* argv[] = {arg0, nullptr};
    app = std::make_unique<App>(1, argv);
    app->with_render_context(std::move(render));
    // registered for the dependency check only, nothing here plays audio
    app->with<AudioEngine>().with<AssetManager>();
    ASSERT_TRUE(asset_man().init().has_value());
    is_ready = true;

    directory = std::filesystem::temp_directory_path() / "ox_model_load_gpu_test";
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);
  }

  void TearDown() override {
    if (is_ready) {
      EXPECT_TRUE(asset_man().deinit().has_value());
    }

    if (app) {
      App::get_rendercontext().wait();
      app.reset();
    }

    if (vkb_device.device != VK_NULL_HANDLE) {
      retain_model_load_driver_modules();
      vkb::destroy_device(vkb_device);
    }

    if (vkb_instance.instance != VK_NULL_HANDLE) {
      vkb::destroy_instance(vkb_instance);
    }

    std::filesystem::remove_all(directory);
  }

  static auto asset_man() -> AssetManager& { return App::mod<AssetManager>(); }

  static auto make_data(std::span<const u32> cells) -> ModelData {
    auto data = ModelData{};
    data.name = "loaded";
    auto group = ModelData::MeshGroup{.name = "root"};
    for (const auto count : cells) {
      group.mesh_indices.push_back(static_cast<u32>(data.meshes.size()));
      data.meshes.push_back(grid_mesh(count, fmt::format("grid{}", count)));
    }
    data.mesh_groups.push_back(std::move(group));

    return data;
  }

  // the model both ways: from its pack through the deferred loader, and from the same data in memory
  struct Loaded {
    UUID from_pack = UUID(nullptr);
    UUID from_memory = UUID(nullptr);
    ModelData data = {};
  };

  auto load_both(std::span<const u32> cells) -> Loaded {
    auto loaded = Loaded{.data = make_data(cells)};

    auto packed = loaded.data;
    auto file = AssetFile{.source_hash = 11};
    file.add_entry(std::move(packed));
    pack_path = directory / "loaded.oxpack";
    EXPECT_TRUE(file.pack(pack_path));

    loaded.from_pack = asset_man().create_asset(AssetType::Model, pack_path);
    EXPECT_TRUE(asset_man().load_asset(loaded.from_pack));
    loaded.from_memory = asset_man().create_asset(AssetType::Model, directory / "in_memory.oxpack");
    auto in_memory = loaded.data;
    EXPECT_TRUE(asset_man().load_asset(loaded.from_memory, std::move(in_memory)));

    return loaded;
  }

  static auto buffer_base(const Model& model, usize mesh_index) -> u64 {
    return App::get_rendercontext().buffer(model.gpu_mesh_buffers[mesh_index]).device_address;
  }

  // everything a mesh job leaves in the model, with the device addresses taken relative to the mesh's own buffer, as
  // two loads never land at the same address
  static auto expect_same_mesh(const Model& lhs, const Model& rhs, usize mesh_index) -> void {
    SCOPED_TRACE(mesh_index);
    ASSERT_TRUE(lhs.is_mesh_ready(mesh_index));
    ASSERT_TRUE(rhs.is_mesh_ready(mesh_index));

    const auto lhs_base = buffer_base(lhs, mesh_index);
    const auto rhs_base = buffer_base(rhs, mesh_index);
    const auto& a = lhs.gpu_meshes[mesh_index];
    const auto& b = rhs.gpu_meshes[mesh_index];
    EXPECT_EQ(a.vertex_count, b.vertex_count);
    EXPECT_EQ(a.lod_count, b.lod_count);
    EXPECT_EQ(a.bounds.aabb_center, b.bounds.aabb_center);
    EXPECT_EQ(a.bounds.aabb_extent, b.bounds.aabb_extent);
    EXPECT_EQ(relative(a.vertex_positions, lhs_base), relative(b.vertex_positions, rhs_base));
    EXPECT_EQ(relative(a.vertex_normals, lhs_base), relative(b.vertex_normals, rhs_base));
    EXPECT_EQ(relative(a.texture_coords, lhs_base), relative(b.texture_coords, rhs_base));
    EXPECT_EQ(relative(a.skin_joint_indices, lhs_base), relative(b.skin_joint_indices, rhs_base));
    EXPECT_EQ(relative(a.skin_weights, lhs_base), relative(b.skin_weights, rhs_base));
    EXPECT_EQ(relative(a.lods, lhs_base), relative(b.lods, rhs_base));
    EXPECT_NE(a.lod_count, 0u);

    EXPECT_EQ(lhs.lod0_meshlet_counts[mesh_index], rhs.lod0_meshlet_counts[mesh_index]);
    EXPECT_GT(lhs.lod0_meshlet_counts[mesh_index], 0u);
    EXPECT_EQ(lhs.lod0_index_ranges[mesh_index].count, rhs.lod0_index_ranges[mesh_index].count);
    EXPECT_GT(lhs.lod0_index_ranges[mesh_index].count, 0u);
    EXPECT_EQ(
      relative(lhs.lod0_index_ranges[mesh_index].device_address, lhs_base),
      relative(rhs.lod0_index_ranges[mesh_index].device_address, rhs_base)
    );
    EXPECT_EQ(relative(lhs.blas_transforms[mesh_index], lhs_base), relative(rhs.blas_transforms[mesh_index], rhs_base));

    const auto lazy = lhs.collision_mesh(mesh_index);
    const auto eager = rhs.collision_mesh(mesh_index);
    ASSERT_NE(lazy, nullptr);
    ASSERT_NE(eager, nullptr);
    EXPECT_FALSE(eager->positions.empty());
    EXPECT_TRUE(same_collision(*lazy, *eager));
  }

  vkb::Instance vkb_instance = {};
  vkb::Device vkb_device = {};
  std::unique_ptr<App> app = nullptr;
  bool is_ready = false;
  std::filesystem::path directory = {};
  std::filesystem::path pack_path = {};
};

// over the loader's inline limit, so every mesh goes through a job and a staging allocation
TEST_F(ModelLoadGPUTest, DeferredLoadMatchesLoadingTheSameDataFromMemory) {
  const auto cells = std::array{3_u32, 120_u32, 24_u32, 60_u32};
  const auto loaded = load_both(cells);
  ASSERT_GT(loaded.data.meshes[1].blob.size(), 256_sz * 1024_sz);

  const auto from_pack = asset_man().get_model(loaded.from_pack);
  const auto from_memory = asset_man().get_model(loaded.from_memory);
  ASSERT_TRUE(from_pack);
  ASSERT_TRUE(from_memory);
  EXPECT_TRUE(from_pack->is_fully_loaded());
  EXPECT_TRUE(from_memory->is_fully_loaded());

  ASSERT_EQ(from_pack->gpu_meshes.size(), cells.size());
  ASSERT_EQ(from_memory->gpu_meshes.size(), cells.size());
  for (auto mesh_index = 0_sz; mesh_index < cells.size(); mesh_index++) {
    expect_same_mesh(*from_pack, *from_memory, mesh_index);
  }

  EXPECT_EQ(from_pack->mesh_groups.size(), from_memory->mesh_groups.size());
  EXPECT_EQ(from_pack->mesh_groups[0].mesh_indices, from_memory->mesh_groups[0].mesh_indices);
  EXPECT_EQ(from_pack->default_scene_index, from_memory->default_scene_index);
}

// small enough to be written straight into host visible memory, which the test can read back
TEST_F(ModelLoadGPUTest, InlineLoadPutsTheDecodedBlobInTheBuffer) {
  const auto cells = std::array{2_u32, 6_u32};
  const auto loaded = load_both(cells);

  const auto from_pack = asset_man().get_model(loaded.from_pack);
  const auto from_memory = asset_man().get_model(loaded.from_memory);
  ASSERT_TRUE(from_pack);
  ASSERT_TRUE(from_memory);
  for (auto mesh_index = 0_sz; mesh_index < cells.size(); mesh_index++) {
    expect_same_mesh(*from_pack, *from_memory, mesh_index);

    const auto& mesh = loaded.data.meshes[mesh_index];
    const auto buffer = App::get_rendercontext().buffer(from_pack->gpu_mesh_buffers[mesh_index]);
    ASSERT_NE(buffer.mapped, nullptr);
    ASSERT_GE(buffer.size, mesh.blob.size());

    // everything but the LOD table, which only becomes addresses once there is a buffer to put them relative to
    const auto table_begin = mesh.lod_metadata_offset;
    const auto table_end = table_begin + mesh.lod_count * sizeof(GPU::MeshLOD);
    EXPECT_TRUE(
      std::equal(mesh.blob.begin(), mesh.blob.begin() + static_cast<std::ptrdiff_t>(table_begin), buffer.mapped)
    );
    EXPECT_TRUE(
      std::equal(mesh.blob.begin() + static_cast<std::ptrdiff_t>(table_end), mesh.blob.end(), buffer.mapped + table_end)
    );
  }
}

TEST_F(ModelLoadGPUTest, ACorruptMeshFailsWithoutHangingTheLoad) {
  const auto cells = std::array{3_u32, 12_u32, 8_u32};
  auto data = make_data(cells);
  auto file = AssetFile{.source_hash = 3};
  file.add_entry(std::move(data));
  pack_path = directory / "garbled.oxpack";
  ASSERT_TRUE(file.pack(pack_path));

  auto chunk = AssetChunk{};
  {
    auto deferred = AssetFile::open_deferred(pack_path);
    ASSERT_TRUE(deferred.has_value());
    chunk = std::get<ModelData>(deferred->file.entries[0].data).meshes[1].blob_chunk;
    ASSERT_GT(chunk.stored_size, 16u);
  }

  auto bytes = std::vector<u8>();
  {
    auto in = std::ifstream(pack_path, std::ios::binary);
    bytes.assign(std::istreambuf_iterator<c8>(in), std::istreambuf_iterator<c8>());
  }

  // the frame header is intact so the ref still validates, its blocks are what goes
  for (auto i = chunk.offset + 12; i < chunk.offset + chunk.stored_size; i++) {
    bytes[i] = 0xFF;
  }
  {
    auto out = std::ofstream(pack_path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const c8*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  }

  const auto uuid = asset_man().create_asset(AssetType::Model, pack_path);
  ASSERT_TRUE(asset_man().load_asset(uuid));

  const auto model = asset_man().get_model(uuid);
  ASSERT_TRUE(model);
  // every job counted itself off, the bad one included
  EXPECT_TRUE(model->is_fully_loaded());
  ASSERT_EQ(model->gpu_meshes.size(), cells.size());
  EXPECT_TRUE(model->is_mesh_ready(0));
  EXPECT_FALSE(model->is_mesh_ready(1));
  EXPECT_TRUE(model->is_mesh_ready(2));
  EXPECT_EQ(model->gpu_mesh_buffers[1], BufferID::Invalid);
  EXPECT_NE(model->gpu_mesh_buffers[0], BufferID::Invalid);
  EXPECT_NE(model->gpu_mesh_buffers[2], BufferID::Invalid);
  // its collision chunks weren't touched
  EXPECT_NE(model->collision_mesh(1), nullptr);
}
} // namespace ox
