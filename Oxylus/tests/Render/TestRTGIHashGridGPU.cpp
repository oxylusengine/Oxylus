#include <SDL3/SDL_filesystem.h>
#include <VkBootstrap.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/packing.hpp>
#include <gtest/gtest.h>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <vir/Allocator.hpp>
#include <vir/Context.hpp>
#include <vir/RenderGraph.hpp>

#ifdef OX_PLATFORM_LINUX
  #include <dlfcn.h>
  #include <link.h>
#endif

#include "Asset/AssetFile.hpp"
#include "Core/Base.hpp"
#include "Render/GPU/Shared.hpp"
#include "Render/RenderContext.hpp"
#include "Render/RenderResources.hpp"

namespace ox {
constexpr static auto HALF_SIZE = 64_u32;
constexpr static auto HALF_PIXELS = HALF_SIZE * HALF_SIZE;
constexpr static auto CELL_SIZE_PX = 4.0f;
constexpr static auto MIN_CELL_SIZE = 0.05f;
constexpr static auto INVALID_CELL = GPU::RTGI_HASH_GRID_INVALID_CELL;

constexpr static auto WALL_A_Z = -5.3f;
constexpr static auto WALL_B_X = 1.1f;
constexpr static auto FLOOR_Y = -1.0f;

constexpr static auto TRANSIENT_BUFFER_USAGE = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                               VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                               VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;

static VKAPI_ATTR auto VKAPI_CALL rtgi_hash_grid_validation_message(
  VkDebugUtilsMessageSeverityFlagBitsEXT severity,
  VkDebugUtilsMessageTypeFlagsEXT,
  const VkDebugUtilsMessengerCallbackDataEXT* message,
  void* user
) -> VkBool32 {
  if ((severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0) {
    static_cast<std::atomic<u32>*>(user)->fetch_add(1, std::memory_order_relaxed);
    std::fprintf(stderr, "%s\n", message->pMessage);
  }

  return VK_FALSE;
}

static auto retain_rtgi_hash_grid_driver_modules() -> void {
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

static auto rtgi_hash_grid_gpu_pack() -> option<AssetFile> {
  auto error = std::error_code{};
  const auto* base_path = SDL_GetBasePath();
  const auto binary_dir = base_path ? std::filesystem::path(base_path) : std::filesystem::path();
  for (const auto& directory : {std::filesystem::current_path(error), binary_dir}) {
    if (directory.empty()) {
      continue;
    }

    const auto path = directory / "Assets" / "Shaders" / "engine.oxpack";
    if (std::filesystem::exists(path, error)) {
      return AssetFile::unpack(path);
    }
  }

  return nullopt;
}

struct RTGIHashGridTestDirectory {
  std::filesystem::path previous = std::filesystem::current_path();
  std::filesystem::path temporary = std::filesystem::temp_directory_path() /
                                    ("oxylus-rtgi-hash-grid-gpu-" +
                                     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

  RTGIHashGridTestDirectory() {
    std::filesystem::create_directories(temporary);
    std::filesystem::current_path(temporary);
  }

  ~RTGIHashGridTestDirectory() {
    std::filesystem::current_path(previous);
    std::filesystem::remove_all(temporary);
  }
};

// --- cpu ports of the shader math ---

static auto lowbias32(u32 x) -> u32 {
  x ^= x >> 16u;
  x *= 0x7feb352du;
  x ^= x >> 15u;
  x *= 0x846ca68bu;
  x ^= x >> 16u;
  return x;
}

static auto compress_normal_32(glm::vec3 v) -> u32 {
  const auto p = glm::vec2(v) * (1.0f / (std::abs(v.x) + std::abs(v.y) + std::abs(v.z)));
  const auto sign = glm::vec2(p.x >= 0.0f ? 1.0f : -1.0f, p.y >= 0.0f ? 1.0f : -1.0f);
  const auto oct = v.z <= 0.0f ? (1.0f - glm::abs(glm::vec2(p.y, p.x))) * sign : p;
  const auto d = glm::uvec2(glm::round(32767.5f + oct * 32767.5f));
  return d.x | (d.y << 16u);
}

struct CPUKey {
  glm::ivec3 coord = {};
  u32 level = 0;
  u32 normal_bucket = 0;
};

static auto hash_key(const CPUKey& key, u32 seed) -> u32 {
  auto h = lowbias32(seed ^ static_cast<u32>(key.coord.x));
  h = lowbias32(h ^ static_cast<u32>(key.coord.y));
  h = lowbias32(h ^ static_cast<u32>(key.coord.z));
  return lowbias32(h ^ (key.level | (key.normal_bucket << 8u)));
}

static auto key_checksum(const CPUKey& key) -> u32 { return std::max(hash_key(key, 0x85EBCA6Bu), 1_u32); }

static auto normal_bucket(glm::vec3 normal) -> u32 {
  const auto a = glm::abs(normal);
  const auto is_x = a.x >= a.y && a.x >= a.z;
  const auto is_y = a.y >= a.z;
  const auto axis = is_x ? 0_u32 : (is_y ? 1_u32 : 2_u32);
  return axis * 2u + (normal[static_cast<i32>(axis)] < 0.0f ? 1u : 0u);
}

// nullopt when the position sits too close to a level or cell boundary for float differences to be ruled out
static auto stable_key(glm::vec3 position, glm::vec3 normal, f32 pixel_width_per_distance) -> option<CPUKey> {
  const auto distance = glm::length(position);
  const auto facing = std::abs(glm::dot(glm::normalize(normal), position)) / std::max(distance, 1.0e-6f);
  const auto footprint_distance = distance / std::max(facing, 1.0f / GPU::RTGI_HASH_GRID_MAX_FOOTPRINT_STRETCH);
  const auto target = footprint_distance * pixel_width_per_distance * CELL_SIZE_PX / MIN_CELL_SIZE;
  const auto levels = std::ceil(std::log2(std::max(target, 1.0f)));
  const auto level_fraction = std::log2(std::max(target, 1.0f));
  if (target > 1.0f && std::abs(level_fraction - std::round(level_fraction)) < 1.0e-3f) {
    return nullopt;
  }

  auto key = CPUKey{};
  key.level = static_cast<u32>(std::min(levels, static_cast<f32>(GPU::RTGI_HASH_GRID_MAX_LEVEL)));
  const auto scaled = position / (MIN_CELL_SIZE * static_cast<f32>(1u << key.level));
  const auto fraction = scaled - glm::floor(scaled);
  for (auto axis = 0; axis < 3; axis++) {
    if (fraction[axis] < 1.0e-3f || fraction[axis] > 1.0f - 1.0e-3f) {
      return nullopt;
    }
  }

  key.coord = glm::ivec3(glm::floor(scaled));
  key.normal_bucket = normal_bucket(normal);
  return key;
}

// rtgi_hash_grid_find_nearest_level over a sorted list of the stored keys
static auto is_found_near_level(std::span<const u32> keys, glm::vec3 position, const CPUKey& key) -> bool {
  if (std::ranges::binary_search(keys, key_checksum(key))) {
    return true;
  }

  if (key.level < GPU::RTGI_HASH_GRID_MAX_LEVEL) {
    auto parent = key;
    parent.level = key.level + 1u;
    parent.coord = key.coord >> 1;
    if (std::ranges::binary_search(keys, key_checksum(parent))) {
      return true;
    }
  }

  if (key.level == 0u) {
    return false;
  }

  auto child = key;
  child.level = key.level - 1u;
  child.coord = glm::ivec3(glm::floor(position / (MIN_CELL_SIZE * static_cast<f32>(1u << child.level))));
  return std::ranges::binary_search(keys, key_checksum(child));
}

// --- synthetic scene ---

struct WallShading {
  glm::vec4 sh_y = {};
  glm::vec2 co_cg = {};
  f32 sample_count = 0.0f;
};

// fp16 exact so the blend mean of identical pixels reproduces them bit for bit
constexpr static auto WALL_A = WallShading{
  glm::vec4(0.125f, 0.25f, 0.375f, 0.5f), glm::vec2(0.0625f, -0.03125f), 20.0f
};
constexpr static auto WALL_B = WallShading{glm::vec4(0.5f, 0.0f, -0.25f, 1.0f), glm::vec2(-0.125f, 0.25f), 8.0f};

constexpr static auto WALL_A_NORMAL = glm::vec3(0.0f, 0.0f, 1.0f);
constexpr static auto WALL_B_NORMAL = glm::vec3(-1.0f, 0.0f, 0.0f);
constexpr static auto FLOOR_NORMAL = glm::vec3(0.0f, 1.0f, 0.0f);

enum class Surface : u8 { Sky, WallA, WallB, Floor };

struct FrameInput {
  std::vector<f32> depth = std::vector<f32>(HALF_PIXELS, 0.0f);
  std::vector<u32> face_normal = std::vector<u32>(HALF_PIXELS, 0);
  std::vector<u16> diffuse = std::vector<u16>(HALF_PIXELS * 4, 0);
  std::vector<u16> diffuse2 = std::vector<u16>(HALF_PIXELS * 2, 0);
  std::vector<u16> sample_count = std::vector<u16>(HALF_PIXELS, 0);
  std::vector<Surface> surface = std::vector<Surface>(HALF_PIXELS, Surface::Sky);
  std::vector<glm::vec3> position = std::vector<glm::vec3>(HALF_PIXELS, glm::vec3(0.0f));
};

struct FrameOutput {
  std::vector<GPU::RTGIHashGridCell> cells = {};
  std::vector<glm::uvec2> pixel_cells = {};
};

static auto pack_sample_count(f32 normal_count) -> u16 {
  return static_cast<u16>(static_cast<u32>(std::round(normal_count * 4.0f)) | (12u << 10u));
}

static auto wall_shading(Surface surface) -> const WallShading& { return surface == Surface::WallB ? WALL_B : WALL_A; }

static auto wall_normal(Surface surface) -> glm::vec3 {
  switch (surface) {
    case Surface::WallB: return WALL_B_NORMAL;
    case Surface::Floor: return FLOOR_NORMAL;
    default            : return WALL_A_NORMAL;
  }
}

// the shader's division is not correctly rounded, so a mean of identical pixels can be an ulp or two off
static auto is_close(f32 a, f32 b) -> bool { return std::abs(a - b) <= 1.0e-6f * std::max(std::abs(b), 1.0f); }

static auto is_shading(const GPU::RTGIHashGridCell& cell, const WallShading& shading) -> bool {
  auto is_match = is_close(cell.sample_count, shading.sample_count);
  for (auto c = 0; c < 4; c++) {
    is_match = is_match && is_close(cell.sh_y[c], shading.sh_y[c]);
  }

  for (auto c = 0; c < 2; c++) {
    is_match = is_match && is_close(cell.co_cg[c], shading.co_cg[c]);
  }

  return is_match;
}

static auto occupied_slots(std::span<const GPU::RTGIHashGridCell> cells) -> std::vector<u32> {
  auto slots = std::vector<u32>{};
  for (auto slot = 0_u32; slot < cells.size(); slot++) {
    if (cells[slot].key != 0) {
      slots.push_back(slot);
    }
  }

  return slots;
}

class RTGIHashGridGPUTest : public ::testing::Test {
protected:
  auto SetUp() -> void override {
    auto builder = vkb::InstanceBuilder{};
    builder.set_headless().require_api_version(1, 3, 0).enable_extension(VK_KHR_SURFACE_EXTENSION_NAME);
    if (std::getenv("OX_RTGI_HASH_GRID_GPU_VALIDATION")) {
      builder.request_validation_layers()
        .set_debug_callback(rtgi_hash_grid_validation_message)
        .set_debug_callback_user_data_pointer(&validation_errors)
        .add_validation_feature_enable(VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT);
    }

    const auto instance = builder.build();
    if (!instance) {
      GTEST_SKIP() << "headless Vulkan instance unavailable: " << instance.error().message();
    }

    vkb_instance = *instance;

    auto features = VkPhysicalDeviceFeatures{};
    features.shaderInt64 = VK_TRUE;
    features.shaderStorageImageReadWithoutFormat = VK_TRUE;
    features.shaderStorageImageWriteWithoutFormat = VK_TRUE;
    auto features11 = VkPhysicalDeviceVulkan11Features{};
    features11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    features11.shaderDrawParameters = VK_TRUE;
    auto features12 = VkPhysicalDeviceVulkan12Features{};
    features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    features12.timelineSemaphore = VK_TRUE;
    features12.bufferDeviceAddress = VK_TRUE;
    features12.scalarBlockLayout = VK_TRUE;
    features12.vulkanMemoryModel = VK_TRUE;
    features12.vulkanMemoryModelDeviceScope = VK_TRUE;
    auto features13 = VkPhysicalDeviceVulkan13Features{};
    features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    features13.synchronization2 = VK_TRUE;
    features13.dynamicRendering = VK_TRUE;
    features13.maintenance4 = VK_TRUE;
    features13.robustImageAccess = VK_TRUE;
    const auto physical = vkb::PhysicalDeviceSelector(vkb_instance)
                            .require_present(false)
                            .add_required_extension(VK_KHR_SWAPCHAIN_EXTENSION_NAME)
                            .set_minimum_version(1, 3)
                            .set_required_features(features)
                            .set_required_features_11(features11)
                            .set_required_features_12(features12)
                            .set_required_features_13(features13)
                            .select();
    if (!physical) {
      GTEST_SKIP() << "no Vulkan device supports the RTGI hash grid shaders: " << physical.error().message();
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

    directory = std::make_unique<RTGIHashGridTestDirectory>();
    render = std::make_unique<RenderContext>();
    ASSERT_TRUE(render->initialize_graph(std::move(*context)));

    const auto sampler_binding = std::array{VkDescriptorSetLayoutBinding{
      .binding = 0,
      .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER,
      .descriptorCount = 1,
      .stageFlags = VK_SHADER_STAGE_ALL,
      .pImmutableSamplers = nullptr
    }};
    auto sampler_set = render->create_persistent_descriptor_set(
      sampler_binding,
      std::array<VkDescriptorBindingFlags, 1>{0}
    );
    ASSERT_TRUE(sampler_set);
    render->resources->descriptor_set = std::move(*sampler_set);

    const auto pack = rtgi_hash_grid_gpu_pack();
    ASSERT_TRUE(pack) << "engine.oxpack must be built before this test";
    constexpr auto pipelines = std::array<std::string_view, 4>{
      "rtgi_hash_grid_query",
      "rtgi_hash_grid_allocate",
      "rtgi_hash_grid_scatter",
      "rtgi_hash_grid_blend",
    };
    for (const auto& entry : pack->entries) {
      const auto* shader = std::get_if<ShaderPipelineData>(&entry.data);
      if (shader && std::ranges::find(pipelines, std::string_view(shader->module_name)) != pipelines.end()) {
        ASSERT_TRUE(render->create_pipeline(*shader));
      }
    }

    for (const auto name : pipelines) {
      ASSERT_NE(render->pipeline(name), vir::PipelineID::Invalid) << name;
    }

    auto projection = glm::perspective(glm::radians(60.0f), 1.0f, 1000.0f, 0.1f);
    projection[1][1] *= -1.0f;
    camera.position = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
    camera.projection = projection;
    camera.inv_projection = glm::inverse(projection);
    camera.view = glm::mat4(1.0f);
    camera.inv_view = glm::mat4(1.0f);
    camera.projection_view = projection;
    camera.inv_projection_view = camera.inv_projection;
    camera.resolution = glm::vec2(static_cast<f32>(HALF_SIZE * 2));
    pixel_width_per_distance = 2.0f / (std::abs(projection[1][1]) * static_cast<f32>(HALF_SIZE));

    camera_buffer = allocate_buffer(
      sizeof(GPU::Camera),
      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
      vir::MemoryLocation::CpuToGpu
    );
    ASSERT_TRUE(camera_buffer.write<GPU::Camera>(0, std::array{camera}));
    ASSERT_TRUE(render->persistent->flush_buffer(camera_buffer));

    constexpr auto cells_size = sizeof(GPU::RTGIHashGridCell) * GPU::RTGI_HASH_GRID_CAPACITY;
    cells_buffer = allocate_buffer(
      cells_size,
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
      vir::MemoryLocation::GpuOnly
    );
    cells_readback = allocate_buffer(cells_size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, vir::MemoryLocation::GpuToCpu);
    pixel_cell_readback = allocate_buffer(
      HALF_PIXELS * sizeof(glm::uvec2),
      VK_BUFFER_USAGE_TRANSFER_DST_BIT,
      vir::MemoryLocation::GpuToCpu
    );
  }

  auto TearDown() -> void override {
    if (render) {
      for (const auto& image : images) {
        render->persistent->deallocate_image(image);
      }

      for (const auto& buffer : buffers) {
        render->persistent->deallocate_buffer(buffer);
      }

      images.clear();
      buffers.clear();
      render->seal_retirements({});
      render->collect_retired();
    }

    EXPECT_EQ(validation_errors.load(std::memory_order_relaxed), 0u);
    render.reset();
    directory.reset();
    if (vkb_device.device != VK_NULL_HANDLE) {
      retain_rtgi_hash_grid_driver_modules();
      vkb::destroy_device(vkb_device);
    }

    if (vkb_instance.instance != VK_NULL_HANDLE) {
      vkb::destroy_instance(vkb_instance);
    }
  }

  auto allocate_buffer(u64 size, VkBufferUsageFlags usage, vir::MemoryLocation location) -> vir::Buffer {
    const auto buffer = render->persistent->allocate_buffer(
      {.size = std::max<u64>(size, 16), .usage = usage, .location = location}
    );
    EXPECT_TRUE(buffer);
    if (!buffer) {
      return {};
    }

    buffers.push_back(*buffer);
    return *buffer;
  }

  auto allocate_image(vir::Format format, vir::ImageUsageFlags usage) -> vir::Image {
    const auto image = render->persistent->allocate_image({
      .extent = {HALF_SIZE, HALF_SIZE, 1},
      .format = format,
      .usage = usage,
      .view_type = vir::ImageViewType::e2D,
    });
    EXPECT_TRUE(image);
    if (!image) {
      return {};
    }

    images.push_back(*image);
    return *image;
  }

  auto upload_image(vir::Module& module, vir::Format format, std::span<const u8> bytes) -> vir::ValueID {
    auto staging = allocate_buffer(bytes.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, vir::MemoryLocation::CpuToGpu);
    EXPECT_TRUE(staging.write_bytes(0, bytes));
    EXPECT_TRUE(render->persistent->flush_buffer(staging));
    const auto image = allocate_image(format, vir::ImageUsageFlags::Sampled | vir::ImageUsageFlags::TransferDst);
    return module.copy_buffer_to_image(
      module.import_buffer(staging, vir::Access::HostWrite),
      module.import_image(image, VK_IMAGE_LAYOUT_UNDEFINED, vir::Access::None)
    );
  }

  auto make_flat_wall() const -> FrameInput {
    auto input = FrameInput{};
    for (auto y = 0_u32; y < HALF_SIZE; y++) {
      for (auto x = 0_u32; x < HALF_SIZE; x++) {
        const auto on_near = near_plane_point(x, y);
        set_pixel(input, x, y, Surface::WallA, on_near * (-WALL_A_Z / std::abs(on_near.z)));
      }
    }

    return input;
  }

  // a concave corner, wall A faces the camera and wall B closes off the right side
  auto make_corner() const -> FrameInput {
    auto input = FrameInput{};
    for (auto y = 0_u32; y < HALF_SIZE; y++) {
      for (auto x = 0_u32; x < HALF_SIZE; x++) {
        const auto on_near = near_plane_point(x, y);
        const auto t_a = -WALL_A_Z / std::abs(on_near.z);
        const auto t_b = on_near.x > 0.0f ? WALL_B_X / on_near.x : 1.0e30f;
        const auto is_b = t_b < t_a;
        set_pixel(input, x, y, is_b ? Surface::WallB : Surface::WallA, on_near * (is_b ? t_b : t_a));
      }
    }

    return input;
  }

  // a floor one unit below the camera, seen down to the grazing rows just under the horizon
  auto make_floor() const -> FrameInput {
    auto input = FrameInput{};
    for (auto y = 0_u32; y < HALF_SIZE; y++) {
      for (auto x = 0_u32; x < HALF_SIZE; x++) {
        const auto on_near = near_plane_point(x, y);
        if (on_near.y < 0.0f) {
          set_pixel(input, x, y, Surface::Floor, on_near * (FLOOR_Y / on_near.y));
        }
      }
    }

    return input;
  }

  // view space, identity view, so view_position(uv, 1.0) of scene.slang
  auto near_plane_point(u32 x, u32 y) const -> glm::vec3 {
    return full_res_near_plane_point(glm::vec2(static_cast<f32>(x * 2 + 1), static_cast<f32>(y * 2 + 1)));
  }

  auto full_res_near_plane_point(glm::vec2 full_res_coord) const -> glm::vec3 {
    const auto uv = full_res_coord / camera.resolution;
    const auto view = camera.inv_projection * glm::vec4(uv * 2.0f - 1.0f, 1.0f, 1.0f);
    return glm::vec3(view) / view.w;
  }

  static auto set_pixel(FrameInput& input, u32 x, u32 y, Surface surface, glm::vec3 position) -> void {
    const auto index = y * HALF_SIZE + x;
    const auto& shading = wall_shading(surface);
    input.surface[index] = surface;
    input.position[index] = position;
    input.depth[index] = std::abs(position.z);
    input.face_normal[index] = compress_normal_32(wall_normal(surface));
    for (auto c = 0; c < 4; c++) {
      input.diffuse[index * 4 + static_cast<u32>(c)] = glm::packHalf1x16(shading.sh_y[c]);
    }

    for (auto c = 0; c < 2; c++) {
      input.diffuse2[index * 2 + static_cast<u32>(c)] = glm::packHalf1x16(shading.co_cg[c]);
    }

    input.sample_count[index] = pack_sample_count(shading.sample_count);
  }

  template <typename T>
  static auto bytes(const std::vector<T>& data) -> std::span<const u8> {
    return {reinterpret_cast<const u8*>(data.data()), data.size() * sizeof(T)};
  }

  // one frame of query, allocate, scatter and blend, recorded like record_rtgi does
  auto run(const FrameInput& input, u32 max_untouched_frames, bool is_reading = true) -> FrameOutput {
    auto module = vir::Module{};
    auto cells = module.import_buffer(cells_buffer, is_first_frame ? vir::Access::None : vir::Access::ComputeRW);
    if (is_first_frame) {
      cells = module.fill_buffer(cells, 0);
    }

    auto camera_value = module.import_buffer(camera_buffer, vir::Access::HostWrite);
    auto depth = upload_image(module, vir::Format::R32Sfloat, bytes(input.depth));
    auto face_normal = upload_image(module, vir::Format::R32Uint, bytes(input.face_normal));
    auto diffuse = upload_image(module, vir::Format::RGBA16Sfloat, bytes(input.diffuse));
    auto diffuse2 = upload_image(module, vir::Format::RG16Sfloat, bytes(input.diffuse2));
    auto sample_count = upload_image(module, vir::Format::R16Uint, bytes(input.sample_count));
    const auto pixel_cell_image = allocate_image(
      vir::Format::RG32Uint,
      vir::ImageUsageFlags::Storage | vir::ImageUsageFlags::Sampled | vir::ImageUsageFlags::TransferSrc
    );
    auto pixel_cell = module.import_image(pixel_cell_image, VK_IMAGE_LAYOUT_UNDEFINED, vir::Access::None);

    const auto zero_counters = std::array<u32, 2>{};
    auto counters = module.transient_buffer({
      .size = sizeof(zero_counters),
      .usage = TRANSIENT_BUFFER_USAGE,
      .location = vir::MemoryLocation::GpuOnly,
      .name = "test hash grid counters",
    });
    counters = module.update_buffer(
      counters,
      std::span{reinterpret_cast<const u8*>(zero_counters.data()), sizeof(zero_counters)}
    );
    auto segment_cells = module.transient_buffer({
      .size = GPU::RTGI_HASH_GRID_CAPACITY * sizeof(u32),
      .usage = TRANSIENT_BUFFER_USAGE,
      .location = vir::MemoryLocation::GpuOnly,
      .name = "test hash grid segment cells",
    });
    auto pixel_list = module.transient_buffer({
      .size = HALF_PIXELS * sizeof(u32),
      .usage = TRANSIENT_BUFFER_USAGE,
      .location = vir::MemoryLocation::GpuOnly,
      .name = "test hash grid pixel list",
    });

    auto settings = GPU::RTGISettings{};
    settings.half_size = {HALF_SIZE, HALF_SIZE};
    settings.frame_index = frame_index & 0xFFF_u32;
    settings.hash_grid_cell_size_px = CELL_SIZE_PX;
    settings.hash_grid_min_cell_size = MIN_CELL_SIZE;
    settings.hash_grid_max_untouched_frames = max_untouched_frames;
    settings.hash_grid_pixel_width_per_distance = pixel_width_per_distance;

    std::tie(camera_value, depth, face_normal, cells, pixel_cell) = std::tuple_cat( //
      module
        .begin_compute(
          {{camera_value, vir::Access::ComputeUniformRead},
           {depth, vir::Access::ComputeSampled},
           {face_normal, vir::Access::ComputeSampled},
           {cells, vir::Access::ComputeRW},
           {pixel_cell, vir::Access::ComputeWrite}}
        )
        .with_name("rtgi hash grid query")
        .bind_compute_pipeline(render->pipeline("rtgi_hash_grid_query"))
        .bind_buffer(0, 0, camera_value)
        .bind_image(0, 1, depth)
        .bind_image(0, 2, face_normal)
        .bind_buffer(0, 3, cells)
        .bind_image(0, 4, pixel_cell)
        .push_constants(settings)
        .dispatch_invocations(HALF_SIZE, HALF_SIZE, 1)
        .end_compute()
    );

    std::tie(cells, counters, segment_cells) = std::tuple_cat( //
      module
        .begin_compute(
          {{cells, vir::Access::ComputeRW},
           {counters, vir::Access::ComputeRW},
           {segment_cells, vir::Access::ComputeWrite}}
        )
        .with_name("rtgi hash grid allocate")
        .bind_compute_pipeline(render->pipeline("rtgi_hash_grid_allocate"))
        .bind_buffer(0, 3, cells)
        .bind_buffer(0, 5, counters)
        .bind_buffer(0, 6, segment_cells)
        .push_constants(settings)
        .dispatch_invocations(GPU::RTGI_HASH_GRID_CAPACITY, 1, 1)
        .end_compute()
    );

    std::tie(cells, pixel_cell, pixel_list) = std::tuple_cat( //
      module
        .begin_compute(
          {{cells, vir::Access::ComputeRead},
           {pixel_cell, vir::Access::ComputeSampled},
           {pixel_list, vir::Access::ComputeWrite}}
        )
        .with_name("rtgi hash grid scatter")
        .bind_compute_pipeline(render->pipeline("rtgi_hash_grid_scatter"))
        .bind_buffer(0, 3, cells)
        .bind_buffer(0, 7, pixel_list)
        .bind_image(0, 8, pixel_cell)
        .push_constants(settings)
        .dispatch_invocations(HALF_SIZE, HALF_SIZE, 1)
        .end_compute()
    );

    std::tie(cells, counters, segment_cells, pixel_list, diffuse, diffuse2, sample_count) = std::tuple_cat( //
      module
        .begin_compute(
          {{cells, vir::Access::ComputeRW},
           {counters, vir::Access::ComputeRead},
           {segment_cells, vir::Access::ComputeRead},
           {pixel_list, vir::Access::ComputeRead},
           {diffuse, vir::Access::ComputeSampled},
           {diffuse2, vir::Access::ComputeSampled},
           {sample_count, vir::Access::ComputeSampled}}
        )
        .with_name("rtgi hash grid blend")
        .bind_compute_pipeline(render->pipeline("rtgi_hash_grid_blend"))
        .bind_buffer(0, 3, cells)
        .bind_buffer(0, 5, counters)
        .bind_buffer(0, 6, segment_cells)
        .bind_buffer(0, 7, pixel_list)
        .bind_image(0, 9, diffuse)
        .bind_image(0, 10, diffuse2)
        .bind_image(0, 11, sample_count)
        .push_constants(settings)
        .dispatch_invocations(GPU::RTGI_HASH_GRID_CAPACITY, 1, 1)
        .end_compute()
    );

    if (is_reading) {
      auto cells_download = module.copy_buffer(cells, module.import_buffer(cells_readback, vir::Access::None));
      auto pixel_cell_download = module.copy_image_to_buffer_region(
        pixel_cell,
        module.import_buffer(pixel_cell_readback, vir::Access::None),
        {.buffer_offset = 0, .image_extent = {HALF_SIZE, HALF_SIZE, 1}}
      );
      module.export_to(cells_download, vir::Access::HostRead);
      module.export_to(pixel_cell_download, vir::Access::HostRead);
    }

    module.export_to(cells, vir::Access::ComputeRW);
    module.keep(pixel_cell);

    is_first_frame = false;
    frame_index++;

    const auto program = render->compile(std::move(module));
    EXPECT_TRUE(program);
    if (!program) {
      return {};
    }

    EXPECT_TRUE(render->execute_blocking(*program));

    auto output = FrameOutput{};
    if (!is_reading) {
      return output;
    }

    EXPECT_TRUE(render->persistent->invalidate_buffer(cells_readback));
    EXPECT_TRUE(render->persistent->invalidate_buffer(pixel_cell_readback));
    const auto* cell_data = reinterpret_cast<const GPU::RTGIHashGridCell*>(cells_readback.mapped);
    output.cells.assign(cell_data, cell_data + GPU::RTGI_HASH_GRID_CAPACITY);
    const auto* pixel_data = reinterpret_cast<const glm::uvec2*>(pixel_cell_readback.mapped);
    output.pixel_cells.assign(pixel_data, pixel_data + HALF_PIXELS);
    return output;
  }

  // every geometry pixel landed in a live cell, every live cell is some pixel's, and each cell's pixel indices are
  // exactly 0 to its pixel count - 1
  static auto expect_consistent_assignment(const FrameInput& input, const FrameOutput& output) -> void {
    auto pixels_per_cell = std::vector<std::vector<u32>>(GPU::RTGI_HASH_GRID_CAPACITY);
    for (auto index = 0_u32; index < HALF_PIXELS; index++) {
      const auto cell = output.pixel_cells[index].x;
      const auto index_in_cell = output.pixel_cells[index].y;
      if (input.surface[index] == Surface::Sky) {
        EXPECT_EQ(cell, INVALID_CELL) << "sky pixel " << index;
        continue;
      }

      ASSERT_LT(cell, GPU::RTGI_HASH_GRID_CAPACITY) << "pixel " << index;
      EXPECT_NE(output.cells[cell].key, 0u) << "pixel " << index;
      pixels_per_cell[cell].push_back(index_in_cell);
    }

    for (const auto slot : occupied_slots(output.cells)) {
      auto& indices = pixels_per_cell[slot];
      EXPECT_FALSE(indices.empty()) << "cell " << slot << " has no pixel";
      std::ranges::sort(indices);
      for (auto i = 0_u32; i < indices.size(); i++) {
        EXPECT_EQ(indices[i], i) << "cell " << slot;
      }

      EXPECT_EQ(output.cells[slot].pixel_count, 0u) << "cell " << slot;
      EXPECT_EQ(output.cells[slot].frames_untouched, 0u) << "cell " << slot;
    }
  }

  // the key the shader stored matches the cpu key math wherever float differences cannot flip a boundary
  auto expect_cpu_keys(const FrameInput& input, const FrameOutput& output, std::vector<u32>& buckets_seen) const
    -> u32 {
    auto checked = 0_u32;
    for (auto index = 0_u32; index < HALF_PIXELS; index++) {
      if (input.surface[index] == Surface::Sky) {
        continue;
      }

      const auto key = stable_key(input.position[index], wall_normal(input.surface[index]), pixel_width_per_distance);
      if (!key) {
        continue;
      }

      const auto cell = output.pixel_cells[index].x;
      if (cell >= GPU::RTGI_HASH_GRID_CAPACITY) {
        ADD_FAILURE() << "pixel " << index << " has no cell";
        continue;
      }

      EXPECT_EQ(output.cells[cell].key, key_checksum(*key)) << "pixel " << index << " level " << key->level;
      if (std::ranges::find(buckets_seen, key->normal_bucket) == buckets_seen.end()) {
        buckets_seen.push_back(key->normal_bucket);
      }

      checked++;
    }

    return checked;
  }

  vkb::Instance vkb_instance = {};
  vkb::Device vkb_device = {};
  std::atomic<u32> validation_errors = {0};
  std::unique_ptr<RTGIHashGridTestDirectory> directory = nullptr;
  std::unique_ptr<RenderContext> render = nullptr;
  std::vector<vir::Buffer> buffers = {};
  std::vector<vir::Image> images = {};

  GPU::Camera camera = {};
  f32 pixel_width_per_distance = 0.0f;
  vir::Buffer camera_buffer = {};
  vir::Buffer cells_buffer = {};
  vir::Buffer cells_readback = {};
  vir::Buffer pixel_cell_readback = {};
  bool is_first_frame = true;
  u32 frame_index = 0;
};

TEST_F(RTGIHashGridGPUTest, FlatWallCellsHoldTheInput) {
  const auto input = make_flat_wall();
  const auto output = run(input, 64);
  ASSERT_EQ(output.cells.size(), GPU::RTGI_HASH_GRID_CAPACITY);

  expect_consistent_assignment(input, output);
  const auto slots = occupied_slots(output.cells);
  EXPECT_GT(slots.size(), 16u);
  for (const auto slot : slots) {
    const auto& cell = output.cells[slot];
    EXPECT_TRUE(is_shading(cell, WALL_A)) << "cell " << slot << " sh_y " << cell.sh_y.x << " " << cell.sh_y.y << " "
                                          << cell.sh_y.z << " " << cell.sh_y.w << " count " << cell.sample_count;
  }

  auto buckets = std::vector<u32>{};
  const auto checked = expect_cpu_keys(input, output, buckets);
  EXPECT_GT(checked, HALF_PIXELS / 2);
  EXPECT_EQ(buckets, std::vector<u32>{4u});

  // the wall spans a level boundary, so both levels must appear
  auto levels = std::vector<u32>{};
  for (auto index = 0_u32; index < HALF_PIXELS; index++) {
    if (const auto key = stable_key(input.position[index], WALL_A_NORMAL, pixel_width_per_distance)) {
      if (std::ranges::find(levels, key->level) == levels.end()) {
        levels.push_back(key->level);
      }
    }
  }

  EXPECT_GE(levels.size(), 2u);
}

TEST_F(RTGIHashGridGPUTest, CornerWallsStayApart) {
  const auto input = make_corner();
  const auto output = run(input, 64);
  ASSERT_EQ(output.cells.size(), GPU::RTGI_HASH_GRID_CAPACITY);

  expect_consistent_assignment(input, output);
  auto surface_of_cell = std::vector<Surface>(GPU::RTGI_HASH_GRID_CAPACITY, Surface::Sky);
  auto wall_pixels = std::array<u32, 3>{};
  for (auto index = 0_u32; index < HALF_PIXELS; index++) {
    const auto surface = input.surface[index];
    wall_pixels[static_cast<usize>(surface)]++;
    const auto cell = output.pixel_cells[index].x;
    ASSERT_LT(cell, GPU::RTGI_HASH_GRID_CAPACITY) << "pixel " << index;
    if (surface_of_cell[cell] == Surface::Sky) {
      surface_of_cell[cell] = surface;
    }

    EXPECT_EQ(surface_of_cell[cell], surface) << "cell " << cell << " holds pixels of both walls";
    EXPECT_TRUE(is_shading(output.cells[cell], wall_shading(surface))) << "pixel " << index << " cell " << cell;
  }

  EXPECT_GT(wall_pixels[static_cast<usize>(Surface::WallA)], HALF_PIXELS / 4);
  EXPECT_GT(wall_pixels[static_cast<usize>(Surface::WallB)], HALF_PIXELS / 8);

  auto buckets = std::vector<u32>{};
  const auto checked = expect_cpu_keys(input, output, buckets);
  EXPECT_GT(checked, HALF_PIXELS / 2);
  std::ranges::sort(buckets);
  EXPECT_EQ(buckets, (std::vector<u32>{1u, 4u}));
}

// the debug view and the upscale look cells up per full res pixel, the query only inserts at half res pixel centres.
// cells sized by distance alone shrink below one half res row on a grazing floor and those lookups miss, and a level
// boundary can leave a sliver of a cell that only the neighbouring level covers
TEST_F(RTGIHashGridGPUTest, GrazingFloorCellsCoverEveryFullResPixel) {
  const auto input = make_floor();
  const auto output = run(input, 64);
  ASSERT_EQ(output.cells.size(), GPU::RTGI_HASH_GRID_CAPACITY);

  expect_consistent_assignment(input, output);
  auto keys = std::vector<u32>{};
  for (const auto slot : occupied_slots(output.cells)) {
    keys.push_back(output.cells[slot].key);
  }

  std::ranges::sort(keys);
  auto checked = 0_u32;
  auto missing = 0_u32;
  auto max_distance = 0.0f;
  for (auto y = 0_u32; y < HALF_SIZE * 2; y++) {
    for (auto x = 0_u32; x < HALF_SIZE * 2; x++) {
      const auto on_near = full_res_near_plane_point(glm::vec2(static_cast<f32>(x), static_cast<f32>(y)) + 0.5f);
      if (on_near.y >= 0.0f) {
        continue;
      }

      // past the stretch cap the cells are allowed to thin out again
      const auto position = on_near * (FLOOR_Y / on_near.y);
      const auto distance = glm::length(position);
      if (std::abs(glm::dot(FLOOR_NORMAL, position)) / distance < 1.0f / 16.0f) {
        continue;
      }

      const auto key = stable_key(position, FLOOR_NORMAL, pixel_width_per_distance);
      if (!key) {
        continue;
      }

      checked++;
      max_distance = std::max(max_distance, distance);
      missing += is_found_near_level(keys, position, *key) ? 0u : 1u;
    }
  }

  EXPECT_GT(checked, HALF_PIXELS);
  EXPECT_GT(max_distance, 12.0f * std::abs(FLOOR_Y));
  EXPECT_EQ(missing, 0u) << "of " << checked << " full res floor pixels";
}

TEST_F(RTGIHashGridGPUTest, ScratchFarWallCoverage) {
  for (const auto wall_z : {-5.0f, -20.0f, -60.0f, -150.0f, -400.0f}) {
    auto input = FrameInput{};
    for (auto y = 0_u32; y < HALF_SIZE; y++) {
      for (auto x = 0_u32; x < HALF_SIZE; x++) {
        const auto on_near = near_plane_point(x, y);
        set_pixel(input, x, y, Surface::WallA, on_near * (-wall_z / std::abs(on_near.z)));
      }
    }

    const auto output = run(input, 64);
    auto keys = std::vector<u32>{};
    for (const auto slot : occupied_slots(output.cells)) {
      keys.push_back(output.cells[slot].key);
    }

    std::ranges::sort(keys);
    auto checked = 0_u32;
    auto missing = 0_u32;
    auto half_missing = 0_u32;
    for (auto index = 0_u32; index < HALF_PIXELS; index++) {
      half_missing += output.pixel_cells[index].x == INVALID_CELL ? 1u : 0u;
    }

    for (auto y = 0_u32; y < HALF_SIZE * 2; y++) {
      for (auto x = 0_u32; x < HALF_SIZE * 2; x++) {
        const auto on_near = full_res_near_plane_point(glm::vec2(static_cast<f32>(x), static_cast<f32>(y)) + 0.5f);
        const auto position = on_near * (-wall_z / std::abs(on_near.z));
        const auto key = stable_key(position, WALL_A_NORMAL, pixel_width_per_distance);
        if (!key) {
          continue;
        }

        checked++;
        missing += is_found_near_level(keys, position, *key) ? 0u : 1u;
      }
    }

    std::fprintf(stderr, "SCRATCH z %.0f cells %zu half_missing %u full checked %u missing %u\n", wall_z, keys.size(), half_missing, checked, missing);
  }
}

TEST_F(RTGIHashGridGPUTest, SecondIdenticalFrameIsStable) {
  const auto input = make_corner();
  const auto first = run(input, 64);
  const auto second = run(input, 64);
  ASSERT_EQ(first.cells.size(), GPU::RTGI_HASH_GRID_CAPACITY);
  ASSERT_EQ(second.cells.size(), GPU::RTGI_HASH_GRID_CAPACITY);

  expect_consistent_assignment(input, second);
  for (auto index = 0_u32; index < HALF_PIXELS; index++) {
    EXPECT_EQ(first.pixel_cells[index].x, second.pixel_cells[index].x) << "pixel " << index;
  }

  const auto first_slots = occupied_slots(first.cells);
  EXPECT_EQ(first_slots, occupied_slots(second.cells));
  for (const auto slot : first_slots) {
    EXPECT_EQ(first.cells[slot].key, second.cells[slot].key) << "cell " << slot;
    EXPECT_TRUE(is_shading(second.cells[slot], WALL_A) || is_shading(second.cells[slot], WALL_B)) << "cell " << slot;
  }
}

TEST_F(RTGIHashGridGPUTest, UnseenCellsAreFreedAfterMaxUntouchedFrames) {
  constexpr auto max_untouched = 3_u32;
  const auto seen = run(make_flat_wall(), max_untouched);
  const auto live = occupied_slots(seen.cells);
  ASSERT_FALSE(live.empty());

  const auto sky = FrameInput{};
  for (auto frame = 1_u32; frame < max_untouched; frame++) {
    run(sky, max_untouched, false);
  }

  const auto last_alive = run(sky, max_untouched);
  ASSERT_EQ(last_alive.cells.size(), GPU::RTGI_HASH_GRID_CAPACITY);
  EXPECT_EQ(occupied_slots(last_alive.cells), live);
  for (const auto slot : live) {
    EXPECT_EQ(last_alive.cells[slot].frames_untouched, max_untouched) << "cell " << slot;
    EXPECT_TRUE(is_shading(last_alive.cells[slot], WALL_A)) << "cell " << slot;
  }

  for (const auto cell : last_alive.pixel_cells) {
    EXPECT_EQ(cell.x, INVALID_CELL);
  }

  const auto freed = run(sky, max_untouched);
  ASSERT_EQ(freed.cells.size(), GPU::RTGI_HASH_GRID_CAPACITY);
  EXPECT_TRUE(occupied_slots(freed.cells).empty());
  const auto zero = GPU::RTGIHashGridCell{};
  for (const auto slot : live) {
    EXPECT_EQ(std::memcmp(&freed.cells[slot], &zero, sizeof(zero)), 0) << "cell " << slot << " was not cleared";
  }
}
} // namespace ox
