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
#include <iterator>
#include <limits>
#include <map>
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
constexpr static auto STRATA_SIZE = (HALF_SIZE + GPU::RTGI_GRADIENT_STRATUM - 1) / GPU::RTGI_GRADIENT_STRATUM;
constexpr static auto SCREEN_HISTORY = 16.0f;
constexpr static auto CELL_SIZE_PX = 4.0f;
constexpr static auto MIN_CELL_SIZE = 0.05f;
constexpr static auto INVALID_CELL = GPU::RTGI_HASH_GRID_INVALID_CELL;

constexpr static auto WALL_A_Z = -5.3f;
constexpr static auto WALL_B_X = 1.1f;
constexpr static auto FLOOR_Y = -1.0f;

constexpr static auto MAX_TRACE_RESULTS = 256_u32;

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

static auto decompress_normal_32(u32 packed) -> glm::vec3 {
  const auto e = glm::vec2(glm::uvec2(packed & 0xffffu, packed >> 16u)) / 32767.5f - 1.0f;
  auto v = glm::vec3(e, 1.0f - std::abs(e.x) - std::abs(e.y));
  if (v.z < 0.0f) {
    const auto sign = glm::vec2(v.x >= 0.0f ? 1.0f : -1.0f, v.y >= 0.0f ? 1.0f : -1.0f);
    const auto xy = (1.0f - glm::abs(glm::vec2(v.y, v.x))) * sign;
    v.x = xy.x;
    v.y = xy.y;
  }

  return glm::normalize(v);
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

static auto slot_hash(const CPUKey& key) -> u32 { return hash_key(key, 0x9E3779B9u); }

static auto key_checksum(const CPUKey& key) -> u32 { return std::max(hash_key(key, 0x85EBCA6Bu), 1_u32); }

static auto normal_bucket(glm::vec3 normal) -> u32 {
  const auto a = glm::abs(normal);
  const auto is_x = a.x >= a.y && a.x >= a.z;
  const auto is_y = a.y >= a.z;
  const auto axis = is_x ? 0_u32 : (is_y ? 1_u32 : 2_u32);
  return axis * 2u + (normal[static_cast<i32>(axis)] < 0.0f ? 1u : 0u);
}

static auto cell_size(u32 level) -> f32 { return std::max(MIN_CELL_SIZE, 1.0e-4f) * static_cast<f32>(1u << level); }

static auto smoothstep(f32 edge0, f32 edge1, f32 x) -> f32 {
  const auto t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
  return t * t * (3.0f - 2.0f * t);
}

// the camera sits at the origin
static auto footprint_distance(glm::vec3 position, glm::vec3 normal) -> f32 {
  const auto distance = glm::length(position);
  const auto facing = std::abs(glm::dot(glm::normalize(normal), position)) / std::max(distance, 1.0e-6f);
  return distance / std::max(facing, 1.0f / GPU::RTGI_HASH_GRID_MAX_FOOTPRINT_STRETCH);
}

struct CPULevelBlend {
  u32 primary = 0;
  u32 other = 0;
  f32 p_other = 0.0f;
  // false when float differences between the cpu and the gpu could flip the primary level or the blend region
  bool is_stable = true;
};

static auto level_blend(f32 footprint, f32 pixel_width_per_distance) -> CPULevelBlend {
  constexpr auto max_level = GPU::RTGI_HASH_GRID_MAX_LEVEL;
  constexpr auto width = GPU::RTGI_HASH_GRID_LEVEL_BLEND_WIDTH;
  const auto ratio = footprint * (pixel_width_per_distance * CELL_SIZE_PX) / std::max(MIN_CELL_SIZE, 1.0e-4f);
  const auto l = std::log2(std::max(ratio, 1.0f));
  const auto ceil_l = std::ceil(l);
  const auto primary = static_cast<u32>(std::min(ceil_l, static_cast<f32>(max_level)));
  const auto u = l - (ceil_l - 1.0f);
  const auto p_up = primary < max_level ? 0.5f * (1.0f - smoothstep(0.0f, width, 1.0f - u)) : 0.0f;
  const auto p_down = primary > 0u ? 0.5f * (1.0f - smoothstep(0.0f, width, u)) : 0.0f;
  const auto is_up = p_up >= p_down;
  const auto is_blending = ratio > 1.0f && ceil_l <= static_cast<f32>(max_level);

  auto blend = CPULevelBlend{};
  blend.primary = primary;
  blend.other = is_up ? std::min(primary + 1u, max_level) : std::max(primary, 1u) - 1u;
  blend.p_other = is_blending ? (is_up ? p_up : p_down) : 0.0f;
  blend.is_stable = !(ratio > 1.0f && (std::abs(l - std::round(l)) < 1.0e-3f || std::abs(u - 0.5f) < 2.0e-3f));
  return blend;
}

static auto key_at_level(glm::vec3 position, u32 bucket, u32 level) -> CPUKey {
  auto key = CPUKey{};
  key.level = level;
  key.coord = glm::ivec3(glm::floor(position / cell_size(level)));
  key.normal_bucket = bucket;
  return key;
}

// false when the position sits close enough to a cell boundary that float differences could pick the neighbour
static auto is_cell_stable(glm::vec3 position, u32 level) -> bool {
  const auto scaled = position / cell_size(level);
  const auto fraction = scaled - glm::floor(scaled);
  for (auto axis = 0; axis < 3; axis++) {
    if (fraction[axis] < 1.0e-3f || fraction[axis] > 1.0f - 1.0e-3f) {
      return false;
    }
  }

  return true;
}

// the probe window of rtgi_hash_grid_find over the read back keys
static auto find_slot(std::span<const u32> keys, const CPUKey& key) -> u32 {
  const auto hash = slot_hash(key);
  const auto checksum = key_checksum(key);
  for (auto probe = 0_u32; probe < GPU::RTGI_HASH_GRID_MAX_PROBES; probe++) {
    const auto slot = (hash + probe) & (GPU::RTGI_HASH_GRID_CAPACITY - 1u);
    if (keys[slot] == checksum) {
      return slot;
    }
  }

  return INVALID_CELL;
}

struct CPUPixelKeys {
  CPULevelBlend blend = {};
  CPUKey primary = {};
  CPUKey other = {};
  bool is_stable = false;
};

static auto pixel_keys(glm::vec3 position, glm::vec3 normal, f32 pixel_width_per_distance) -> CPUPixelKeys {
  // the shader sees the normal after the oct32 round trip
  const auto face_normal = decompress_normal_32(compress_normal_32(normal));
  const auto bucket = normal_bucket(face_normal);

  auto keys = CPUPixelKeys{};
  keys.blend = level_blend(footprint_distance(position, face_normal), pixel_width_per_distance);
  keys.primary = key_at_level(position, bucket, keys.blend.primary);
  keys.other = key_at_level(position, bucket, keys.blend.other);
  keys.is_stable = keys.blend.is_stable && is_cell_stable(position, keys.blend.primary) &&
                   (keys.blend.p_other <= 0.0f || is_cell_stable(position, keys.blend.other));
  return keys;
}

struct CPULookup {
  u32 cell = INVALID_CELL;
  u32 level = 0;
};

// the own cell at the primary level, then up to LOOKUP_UP_LEVELS parents, the first cell with samples wins
static auto lookup_exact(
  std::span<const u32> keys,
  std::span<const GPU::RTGIHashGridCell> cells,
  glm::vec3 position,
  glm::vec3 normal,
  f32 pixel_width_per_distance
) -> CPULookup {
  const auto face_normal = decompress_normal_32(compress_normal_32(normal));
  const auto bucket = normal_bucket(face_normal);
  const auto blend = level_blend(footprint_distance(position, face_normal), pixel_width_per_distance);
  const auto last_level = std::min(blend.primary + GPU::RTGI_HASH_GRID_LOOKUP_UP_LEVELS, GPU::RTGI_HASH_GRID_MAX_LEVEL);
  for (auto level = blend.primary; level <= last_level; level++) {
    const auto cell = find_slot(keys, key_at_level(position, bucket, level));
    if (cell == INVALID_CELL || cells[cell].sample_count <= 0.0f) {
      continue;
    }

    return {.cell = cell, .level = level};
  }

  return {};
}

constexpr static auto GRADIENT_DEAD_ZONE = 0.02f;
constexpr static auto GRADIENT_GAIN = 2.0f;

struct CPUIntegrate {
  glm::vec4 sh_y = {};
  glm::vec2 co_cg = {};
  f32 sample_count = 0.0f;
};

static auto expected_integrate(
  const GPU::RTGIHashGridCell& cell, glm::vec3 radiance, glm::vec3 direction, f32 gradient, f32 history_samples
) -> CPUIntegrate {
  for (auto c = 0; c < 3; c++) {
    radiance[c] = std::isfinite(radiance[c]) ? std::clamp(radiance[c], 0.0f, 65504.0f) : 0.0f;
  }

  const auto y = 0.25f * radiance.r + 0.5f * radiance.g + 0.25f * radiance.b;
  const auto slow_y = cell.sh_y.w;
  const auto has_reference = cell.sample_count > 0.0f || slow_y > 0.0f;
  const auto max_y = GPU::RTGI_HASH_GRID_FIREFLY_RATIO * std::max(slow_y, 1.0e-3f);
  if (has_reference && y > max_y) {
    radiance *= max_y / std::max(y, 1.0e-6f);
  }

  const auto ray_y = 0.25f * radiance.r + 0.5f * radiance.g + 0.25f * radiance.b;
  const auto ray_co = 0.5f * radiance.r - 0.5f * radiance.b;
  const auto ray_cg = -0.25f * radiance.r + 0.5f * radiance.g - 0.25f * radiance.b;
  const auto dir = decompress_normal_32(compress_normal_32(direction));
  const auto ray_sh_y = glm::vec4(dir * ray_y, ray_y);

  const auto safe_gradient = std::isfinite(gradient) ? std::max(gradient, 0.0f) : 0.0f;
  const auto lag_scale = std::clamp(
    1.0f - std::max(safe_gradient - GRADIENT_DEAD_ZONE, 0.0f) * GRADIENT_GAIN,
    0.0f,
    1.0f
  );

  const auto history = std::max(history_samples, 1.0f);
  const auto n_old = std::min(cell.sample_count, history) * lag_scale;
  const auto w = 1.0f / (n_old + 1.0f);
  return {
    .sh_y = glm::mix(cell.sh_y, ray_sh_y, w),
    .co_cg = glm::mix(cell.co_cg, glm::vec2(ray_co, ray_cg), w),
    .sample_count = std::min(n_old + 1.0f, history),
  };
}

// --- synthetic scene ---

struct WallShading {
  glm::vec4 sh_y = {};
  glm::vec2 co_cg = {};
};

constexpr static auto WALL_A = WallShading{glm::vec4(0.125f, 0.25f, 0.375f, 0.5f), glm::vec2(0.0625f, -0.03125f)};
constexpr static auto WALL_B = WallShading{glm::vec4(0.5f, 0.0f, -0.25f, 1.0f), glm::vec2(-0.125f, 0.25f)};

constexpr static auto WALL_A_NORMAL = glm::vec3(0.0f, 0.0f, 1.0f);
constexpr static auto WALL_B_NORMAL = glm::vec3(-1.0f, 0.0f, 0.0f);
constexpr static auto FLOOR_NORMAL = glm::vec3(0.0f, 1.0f, 0.0f);

enum class Surface : u8 { Sky, WallA, WallB, Floor };

struct FrameInput {
  std::vector<f32> depth = std::vector<f32>(HALF_PIXELS, 0.0f);
  std::vector<u32> face_normal = std::vector<u32>(HALF_PIXELS, 0);
  std::vector<u16> diffuse = std::vector<u16>(HALF_PIXELS * 4, 0);
  std::vector<u16> diffuse2 = std::vector<u16>(HALF_PIXELS * 2, 0);
  std::vector<u8> ray_count = std::vector<u8>(HALF_PIXELS, 0);
  std::vector<u16> lambda = std::vector<u16>(STRATA_SIZE * STRATA_SIZE, 0);
  std::vector<Surface> surface = std::vector<Surface>(HALF_PIXELS, Surface::Sky);
  std::vector<glm::vec3> position = std::vector<glm::vec3>(HALF_PIXELS, glm::vec3(0.0f));
  std::vector<glm::vec3> normal = std::vector<glm::vec3>(HALF_PIXELS, glm::vec3(0.0f));
  std::vector<WallShading> shading = std::vector<WallShading>(HALF_PIXELS);
};

struct FrameOutput {
  std::vector<GPU::RTGIHashGridCell> cells = {};
  std::vector<u32> keys = {};
  std::vector<glm::uvec4> pixel_cells = {};
  std::vector<u32> candidates = {};
  GPU::RTGIHashGridCounters counters = {};
  u32 frame_index = 0;
};

struct TraceArgsPush {
  GPU::RTGISettings settings = {};
  u32 budget = 0;
};

struct RunOptions {
  u32 max_untouched = 64;
  f32 history = 32.0f;
  u32 budget = 0;
  bool is_tracing = false;
  bool is_reading = true;
  const std::vector<GPU::RTGIHashGridCell>* cells = nullptr;
  const std::vector<u32>* keys = nullptr;
  std::span<const GPU::RTGIHashGridTraceResult> trace_results = {};
};

static auto wall_shading(Surface surface) -> const WallShading& { return surface == Surface::WallB ? WALL_B : WALL_A; }

static auto wall_normal(Surface surface) -> glm::vec3 {
  switch (surface) {
    case Surface::WallB: return WALL_B_NORMAL;
    case Surface::Floor: return FLOOR_NORMAL;
    default            : return WALL_A_NORMAL;
  }
}

static auto set_shading(FrameInput& input, u32 index, const WallShading& shading) -> void {
  input.shading[index] = shading;
  for (auto c = 0; c < 4; c++) {
    input.diffuse[index * 4 + static_cast<u32>(c)] = glm::packHalf1x16(shading.sh_y[c]);
  }

  for (auto c = 0; c < 2; c++) {
    input.diffuse2[index * 2 + static_cast<u32>(c)] = glm::packHalf1x16(shading.co_cg[c]);
  }

  input.ray_count[index] = 1;
}

static auto set_lambda(FrameInput& input, f32 lambda) -> void {
  std::ranges::fill(input.lambda, glm::packHalf1x16(lambda));
}

static auto set_pixel(FrameInput& input, u32 x, u32 y, Surface surface, glm::vec3 position, glm::vec3 normal) -> void {
  const auto index = y * HALF_SIZE + x;
  input.surface[index] = surface;
  input.position[index] = position;
  input.normal[index] = normal;
  input.depth[index] = std::abs(position.z);
  input.face_normal[index] = compress_normal_32(normal);
  set_shading(input, index, wall_shading(surface));
}

static auto clear_pixel(FrameInput& input, u32 index) -> void {
  input.surface[index] = Surface::Sky;
  input.depth[index] = 0.0f;
  input.face_normal[index] = 0;
}

// the shader's division is not correctly rounded, so a mean of identical pixels can be an ulp or two off
static auto is_close(f32 a, f32 b, f32 tolerance = 1.0e-6f) -> bool {
  return std::abs(a - b) <= tolerance * std::max(std::abs(b), 1.0f);
}

static auto occupied_slots(std::span<const u32> keys) -> std::vector<u32> {
  auto slots = std::vector<u32>{};
  for (auto slot = 0_u32; slot < keys.size(); slot++) {
    if (keys[slot] != 0) {
      slots.push_back(slot);
    }
  }

  return slots;
}

static auto synthetic_key(u32 slot) -> u32 { return 0xA5000000u + slot + 1u; }

struct SyntheticState {
  std::vector<GPU::RTGIHashGridCell> cells = std::vector<GPU::RTGIHashGridCell>(GPU::RTGI_HASH_GRID_CAPACITY);
  std::vector<u32> keys = std::vector<u32>(GPU::RTGI_HASH_GRID_CAPACITY, 0);
};

static auto add_cell(SyntheticState& state, u32 slot, const GPU::RTGIHashGridCell& cell) -> void {
  state.keys[slot] = synthetic_key(slot);
  state.cells[slot] = cell;
}

static auto make_cell(u32 hit_count, u32 flags, f32 sample_count = 0.0f) -> GPU::RTGIHashGridCell {
  auto cell = GPU::RTGIHashGridCell{};
  cell.hit_count = hit_count;
  cell.flags = flags;
  cell.sample_count = sample_count;
  return cell;
}

template <typename T>
static auto bytes(const std::vector<T>& data) -> std::span<const u8> {
  return {reinterpret_cast<const u8*>(data.data()), data.size() * sizeof(T)};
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
    constexpr auto pipelines = std::array<std::string_view, 6>{
      "rtgi_hash_grid_query",
      "rtgi_hash_grid_allocate",
      "rtgi_hash_grid_scatter",
      "rtgi_hash_grid_blend",
      "rtgi_hash_grid_trace_args",
      "rtgi_hash_grid_integrate",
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

    constexpr auto state_usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                                 VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    constexpr auto cells_size = sizeof(GPU::RTGIHashGridCell) * GPU::RTGI_HASH_GRID_CAPACITY;
    constexpr auto keys_size = sizeof(u32) * GPU::RTGI_HASH_GRID_CAPACITY;
    cells_buffer = allocate_buffer(cells_size, state_usage, vir::MemoryLocation::GpuOnly);
    keys_buffer = allocate_buffer(keys_size, state_usage, vir::MemoryLocation::GpuOnly);
    counters_buffer = allocate_buffer(sizeof(GPU::RTGIHashGridCounters), state_usage, vir::MemoryLocation::GpuOnly);
    candidates_buffer = allocate_buffer(keys_size, state_usage, vir::MemoryLocation::GpuOnly);
    trace_results_buffer = allocate_buffer(
      sizeof(GPU::RTGIHashGridTraceResult) * MAX_TRACE_RESULTS,
      state_usage,
      vir::MemoryLocation::GpuOnly
    );

    cells_staging = allocate_buffer(cells_size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, vir::MemoryLocation::CpuToGpu);
    keys_staging = allocate_buffer(keys_size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, vir::MemoryLocation::CpuToGpu);
    cells_readback = allocate_buffer(cells_size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, vir::MemoryLocation::GpuToCpu);
    keys_readback = allocate_buffer(keys_size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, vir::MemoryLocation::GpuToCpu);
    candidates_readback = allocate_buffer(keys_size, VK_BUFFER_USAGE_TRANSFER_DST_BIT, vir::MemoryLocation::GpuToCpu);
    counters_readback = allocate_buffer(
      sizeof(GPU::RTGIHashGridCounters),
      VK_BUFFER_USAGE_TRANSFER_DST_BIT,
      vir::MemoryLocation::GpuToCpu
    );
    pixel_cell_readback = allocate_buffer(
      HALF_PIXELS * sizeof(glm::uvec4),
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

  auto allocate_image(vir::Format format, vir::ImageUsageFlags usage, u32 size = HALF_SIZE) -> vir::Image {
    const auto image = render->persistent->allocate_image({
      .extent = {size, size, 1},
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

  auto upload_image(vir::Module& module, vir::Format format, std::span<const u8> data, u32 size = HALF_SIZE)
    -> vir::ValueID {
    auto staging = allocate_buffer(data.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, vir::MemoryLocation::CpuToGpu);
    EXPECT_TRUE(staging.write_bytes(0, data));
    EXPECT_TRUE(render->persistent->flush_buffer(staging));
    const auto image = allocate_image(format, vir::ImageUsageFlags::Sampled | vir::ImageUsageFlags::TransferDst, size);
    return module.copy_buffer_to_image(
      module.import_buffer(staging, vir::Access::HostWrite),
      module.import_image(image, VK_IMAGE_LAYOUT_UNDEFINED, vir::Access::None)
    );
  }

  auto make_flat_wall(f32 wall_z = WALL_A_Z) const -> FrameInput {
    auto input = FrameInput{};
    for (auto y = 0_u32; y < HALF_SIZE; y++) {
      for (auto x = 0_u32; x < HALF_SIZE; x++) {
        const auto on_near = near_plane_point(x, y);
        set_pixel(input, x, y, Surface::WallA, on_near * (-wall_z / std::abs(on_near.z)), WALL_A_NORMAL);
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
        const auto surface = is_b ? Surface::WallB : Surface::WallA;
        set_pixel(input, x, y, surface, on_near * (is_b ? t_b : t_a), wall_normal(surface));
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
          set_pixel(input, x, y, Surface::Floor, on_near * (FLOOR_Y / on_near.y), FLOOR_NORMAL);
        }
      }
    }

    return input;
  }

  // every pixel has its own normal, all in the +z bucket
  auto make_bumpy_wall() const -> FrameInput {
    auto input = FrameInput{};
    for (auto y = 0_u32; y < HALF_SIZE; y++) {
      for (auto x = 0_u32; x < HALF_SIZE; x++) {
        const auto fx = static_cast<f32>(x);
        const auto fy = static_cast<f32>(y);
        const auto normal = glm::normalize(
          glm::vec3(0.3f * std::sin(0.7f * fx + 0.3f * fy), 0.3f * std::cos(0.5f * fy - 0.2f * fx), 1.0f)
        );
        const auto on_near = near_plane_point(x, y);
        set_pixel(input, x, y, Surface::WallA, on_near * (-WALL_A_Z / std::abs(on_near.z)), normal);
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

  // one frame of query, allocate, scatter and blend, then trace args and integrate when asked, recorded like
  // record_rtgi does. The persistent state carries over from the last run unless the options upload a new one
  auto run(const FrameInput& input, const RunOptions& options = {}) -> FrameOutput {
    auto module = vir::Module{};
    const auto state_access = is_first_frame ? vir::Access::None : vir::Access::ComputeRW;
    auto cells = module.import_buffer(cells_buffer, state_access);
    auto keys = module.import_buffer(keys_buffer, state_access);
    auto counters = module.import_buffer(counters_buffer, state_access);
    auto candidates = module.import_buffer(candidates_buffer, state_access);
    if (is_first_frame) {
      cells = module.fill_buffer(cells, 0);
      keys = module.fill_buffer(keys, 0);
    }

    if (options.cells) {
      EXPECT_TRUE(cells_staging.write_bytes(0, bytes(*options.cells)));
      EXPECT_TRUE(render->persistent->flush_buffer(cells_staging));
      cells = module.copy_buffer(module.import_buffer(cells_staging, vir::Access::HostWrite), cells);
    }

    if (options.keys) {
      EXPECT_TRUE(keys_staging.write_bytes(0, bytes(*options.keys)));
      EXPECT_TRUE(render->persistent->flush_buffer(keys_staging));
      keys = module.copy_buffer(module.import_buffer(keys_staging, vir::Access::HostWrite), keys);
    }

    const auto zero_counters = GPU::RTGIHashGridCounters{};
    counters = module.update_buffer(
      counters,
      std::span{reinterpret_cast<const u8*>(&zero_counters), sizeof(zero_counters)}
    );

    auto camera_value = module.import_buffer(camera_buffer, vir::Access::HostWrite);
    auto depth = upload_image(module, vir::Format::R32Sfloat, bytes(input.depth));
    auto face_normal = upload_image(module, vir::Format::R32Uint, bytes(input.face_normal));
    auto diffuse = upload_image(module, vir::Format::RGBA16Sfloat, bytes(input.diffuse));
    auto diffuse2 = upload_image(module, vir::Format::RG16Sfloat, bytes(input.diffuse2));
    auto ray_count = upload_image(module, vir::Format::R8Uint, bytes(input.ray_count));
    auto lambda = upload_image(module, vir::Format::R16Sfloat, bytes(input.lambda), STRATA_SIZE);
    const auto pixel_cell_image = allocate_image(
      vir::Format::RGBA32Uint,
      vir::ImageUsageFlags::Storage | vir::ImageUsageFlags::Sampled | vir::ImageUsageFlags::TransferSrc
    );
    auto pixel_cell = module.import_image(pixel_cell_image, VK_IMAGE_LAYOUT_UNDEFINED, vir::Access::None);

    auto segment_cells = module.transient_buffer({
      .size = GPU::RTGI_HASH_GRID_CAPACITY * sizeof(u32),
      .usage = TRANSIENT_BUFFER_USAGE,
      .location = vir::MemoryLocation::GpuOnly,
      .name = "test hash grid segment cells",
    });
    auto pixel_list = module.transient_buffer({
      .size = 2 * HALF_PIXELS * sizeof(u32),
      .usage = TRANSIENT_BUFFER_USAGE,
      .location = vir::MemoryLocation::GpuOnly,
      .name = "test hash grid pixel list",
    });

    auto settings = GPU::RTGISettings{};
    settings.half_size = {HALF_SIZE, HALF_SIZE};
    settings.frame_index = frame_index & 0xFFF_u32;
    settings.hash_grid_cell_size_px = CELL_SIZE_PX;
    settings.hash_grid_min_cell_size = MIN_CELL_SIZE;
    settings.hash_grid_max_untouched_frames = options.max_untouched;
    settings.hash_grid_pixel_width_per_distance = pixel_width_per_distance;
    settings.hash_grid_history_samples = options.history;

    std::tie(camera_value, depth, face_normal, cells, keys, pixel_cell) = std::tuple_cat( //
      module
        .begin_compute(
          {{camera_value, vir::Access::ComputeUniformRead},
           {depth, vir::Access::ComputeSampled},
           {face_normal, vir::Access::ComputeSampled},
           {cells, vir::Access::ComputeRW},
           {keys, vir::Access::ComputeRW},
           {pixel_cell, vir::Access::ComputeWrite}}
        )
        .with_name("rtgi hash grid query")
        .bind_compute_pipeline(render->pipeline("rtgi_hash_grid_query"))
        .bind_buffer(0, 0, camera_value)
        .bind_image(0, 1, depth)
        .bind_image(0, 2, face_normal)
        .bind_buffer(0, 3, cells)
        .bind_image(0, 4, pixel_cell)
        .bind_buffer(0, 12, keys)
        .push_constants(settings)
        .dispatch_invocations(HALF_SIZE, HALF_SIZE, 1)
        .end_compute()
    );

    std::tie(cells, counters, keys, segment_cells, candidates) = std::tuple_cat( //
      module
        .begin_compute(
          {{cells, vir::Access::ComputeRW},
           {counters, vir::Access::ComputeRW},
           {keys, vir::Access::ComputeRW},
           {segment_cells, vir::Access::ComputeWrite},
           {candidates, vir::Access::ComputeWrite}}
        )
        .with_name("rtgi hash grid allocate")
        .bind_compute_pipeline(render->pipeline("rtgi_hash_grid_allocate"))
        .bind_buffer(0, 3, cells)
        .bind_buffer(0, 5, counters)
        .bind_buffer(0, 6, segment_cells)
        .bind_buffer(0, 12, keys)
        .bind_buffer(0, 13, candidates)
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

    std::tie(cells, counters, segment_cells, pixel_list, diffuse, diffuse2, ray_count, lambda) = std::tuple_cat( //
      module
        .begin_compute(
          {{cells, vir::Access::ComputeRW},
           {counters, vir::Access::ComputeRead},
           {segment_cells, vir::Access::ComputeRead},
           {pixel_list, vir::Access::ComputeRead},
           {diffuse, vir::Access::ComputeSampled},
           {diffuse2, vir::Access::ComputeSampled},
           {ray_count, vir::Access::ComputeSampled},
           {lambda, vir::Access::ComputeSampled}}
        )
        .with_name("rtgi hash grid blend")
        .bind_compute_pipeline(render->pipeline("rtgi_hash_grid_blend"))
        .bind_buffer(0, 3, cells)
        .bind_buffer(0, 5, counters)
        .bind_buffer(0, 6, segment_cells)
        .bind_buffer(0, 7, pixel_list)
        .bind_image(0, 9, diffuse)
        .bind_image(0, 10, diffuse2)
        .bind_image(0, 11, ray_count)
        .bind_image(0, 15, lambda)
        .push_constants(settings)
        .dispatch_invocations(GPU::RTGI_HASH_GRID_CAPACITY, 1, 1)
        .end_compute()
    );

    if (options.is_tracing) {
      const auto push = TraceArgsPush{.settings = settings, .budget = options.budget};
      std::tie(counters) = std::tuple_cat( //
        module.begin_compute({{counters, vir::Access::ComputeRW}})
          .with_name("rtgi hash grid trace args")
          .bind_compute_pipeline(render->pipeline("rtgi_hash_grid_trace_args"))
          .bind_buffer(0, 5, counters)
          .push_constants(push)
          .dispatch_invocations(1, 1, 1)
          .end_compute()
      );
    }

    auto trace_results = vir::ValueID{};
    const auto is_integrating = !options.trace_results.empty();
    if (is_integrating) {
      EXPECT_LE(options.trace_results.size(), MAX_TRACE_RESULTS);
      trace_results = module.import_buffer(
        trace_results_buffer,
        is_trace_results_used ? vir::Access::ComputeRW : vir::Access::None
      );
      trace_results = module.update_buffer(
        trace_results,
        std::span{
          reinterpret_cast<const u8*>(options.trace_results.data()),
          options.trace_results.size() * sizeof(GPU::RTGIHashGridTraceResult)
        }
      );
      is_trace_results_used = true;

      std::tie(cells, counters, trace_results) = std::tuple_cat( //
        module
          .begin_compute(
            {{cells, vir::Access::ComputeRW},
             {counters, vir::Access::ComputeRead},
             {trace_results, vir::Access::ComputeRead}}
          )
          .with_name("rtgi hash grid integrate")
          .bind_compute_pipeline(render->pipeline("rtgi_hash_grid_integrate"))
          .bind_buffer(0, 3, cells)
          .bind_buffer(0, 5, counters)
          .bind_buffer(0, 14, trace_results)
          .push_constants(settings)
          .dispatch_invocations(std::max(options.budget, 1_u32), 1, 1)
          .end_compute()
      );
      module.export_to(trace_results, vir::Access::ComputeRW);
    }

    if (options.is_reading) {
      auto cells_download = module.copy_buffer(cells, module.import_buffer(cells_readback, vir::Access::None));
      auto keys_download = module.copy_buffer(keys, module.import_buffer(keys_readback, vir::Access::None));
      auto counters_download = module.copy_buffer(counters, module.import_buffer(counters_readback, vir::Access::None));
      auto candidates_download = module.copy_buffer(
        candidates,
        module.import_buffer(candidates_readback, vir::Access::None)
      );
      auto pixel_cell_download = module.copy_image_to_buffer_region(
        pixel_cell,
        module.import_buffer(pixel_cell_readback, vir::Access::None),
        {.buffer_offset = 0, .image_extent = {HALF_SIZE, HALF_SIZE, 1}}
      );
      module.export_to(cells_download, vir::Access::HostRead);
      module.export_to(keys_download, vir::Access::HostRead);
      module.export_to(counters_download, vir::Access::HostRead);
      module.export_to(candidates_download, vir::Access::HostRead);
      module.export_to(pixel_cell_download, vir::Access::HostRead);
    }

    module.export_to(cells, vir::Access::ComputeRW);
    module.export_to(keys, vir::Access::ComputeRW);
    module.export_to(counters, vir::Access::ComputeRW);
    module.export_to(candidates, vir::Access::ComputeRW);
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
    output.frame_index = settings.frame_index;
    if (!options.is_reading) {
      return output;
    }

    EXPECT_TRUE(render->persistent->invalidate_buffer(cells_readback));
    EXPECT_TRUE(render->persistent->invalidate_buffer(keys_readback));
    EXPECT_TRUE(render->persistent->invalidate_buffer(counters_readback));
    EXPECT_TRUE(render->persistent->invalidate_buffer(candidates_readback));
    EXPECT_TRUE(render->persistent->invalidate_buffer(pixel_cell_readback));
    const auto* cell_data = reinterpret_cast<const GPU::RTGIHashGridCell*>(cells_readback.mapped);
    output.cells.assign(cell_data, cell_data + GPU::RTGI_HASH_GRID_CAPACITY);
    const auto* key_data = reinterpret_cast<const u32*>(keys_readback.mapped);
    output.keys.assign(key_data, key_data + GPU::RTGI_HASH_GRID_CAPACITY);
    output.counters = *reinterpret_cast<const GPU::RTGIHashGridCounters*>(counters_readback.mapped);
    const auto candidate_count = std::min(output.counters.candidate_count, GPU::RTGI_HASH_GRID_CAPACITY);
    const auto* candidate_data = reinterpret_cast<const u32*>(candidates_readback.mapped);
    output.candidates.assign(candidate_data, candidate_data + candidate_count);
    const auto* pixel_data = reinterpret_cast<const glm::uvec4*>(pixel_cell_readback.mapped);
    output.pixel_cells.assign(pixel_data, pixel_data + HALF_PIXELS);
    return output;
  }

  // sky pixels have no cell, every live cell is named by some pixel, and each cell's indices over all the entries that
  // name it are exactly 0 to its pixel count - 1, so a pixel in a blend region really counted into both cells
  static auto expect_consistent_assignment(const FrameInput& input, const FrameOutput& output) -> void {
    auto members = std::vector<glm::uvec2>{};
    for (auto index = 0_u32; index < HALF_PIXELS; index++) {
      const auto entry = output.pixel_cells[index];
      if (input.surface[index] == Surface::Sky) {
        EXPECT_EQ(entry.x, INVALID_CELL) << "sky pixel " << index;
        EXPECT_EQ(entry.z, INVALID_CELL) << "sky pixel " << index;
        continue;
      }

      ASSERT_LT(entry.x, GPU::RTGI_HASH_GRID_CAPACITY) << "pixel " << index;
      EXPECT_NE(output.keys[entry.x], 0u) << "pixel " << index;
      members.emplace_back(entry.x, entry.y);
      if (entry.z != INVALID_CELL) {
        ASSERT_LT(entry.z, GPU::RTGI_HASH_GRID_CAPACITY) << "pixel " << index;
        EXPECT_NE(entry.x, entry.z) << "pixel " << index << " counted twice into one cell";
        EXPECT_NE(output.keys[entry.z], 0u) << "pixel " << index;
        members.emplace_back(entry.z, entry.w);
      }
    }

    std::ranges::sort(members, [](glm::uvec2 a, glm::uvec2 b) { return a.x != b.x ? a.x < b.x : a.y < b.y; });
    auto named = std::vector<u32>{};
    for (auto i = 0_u32; i < members.size();) {
      const auto slot = members[i].x;
      auto next_index = 0_u32;
      for (; i < members.size() && members[i].x == slot; i++) {
        EXPECT_EQ(members[i].y, next_index) << "cell " << slot;
        next_index++;
      }

      named.push_back(slot);
    }

    EXPECT_EQ(named, occupied_slots(output.keys));
    for (const auto slot : named) {
      EXPECT_EQ(output.cells[slot].pixel_count, 0u) << "cell " << slot;
      EXPECT_EQ(output.cells[slot].frames_untouched, 0u) << "cell " << slot;
    }
  }

  struct KeyCheck {
    u32 checked = 0;
    u32 blended = 0;
    u32 single = 0;
  };

  // the cells the shader made for a pixel match the cpu keys wherever float differences cannot flip a boundary
  auto expect_cpu_keys(const FrameInput& input, const FrameOutput& output) const -> KeyCheck {
    auto result = KeyCheck{};
    for (auto index = 0_u32; index < HALF_PIXELS; index++) {
      if (input.surface[index] == Surface::Sky) {
        continue;
      }

      const auto keys = pixel_keys(input.position[index], input.normal[index], pixel_width_per_distance);
      if (!keys.is_stable) {
        continue;
      }

      const auto entry = output.pixel_cells[index];
      const auto primary = find_slot(output.keys, keys.primary);
      EXPECT_NE(primary, INVALID_CELL) << "pixel " << index << " level " << keys.primary.level;
      EXPECT_EQ(entry.x, primary) << "pixel " << index << " level " << keys.primary.level;
      if (keys.blend.p_other > 0.0f) {
        const auto other = find_slot(output.keys, keys.other);
        EXPECT_NE(other, INVALID_CELL) << "pixel " << index << " level " << keys.other.level;
        EXPECT_EQ(entry.z, other) << "pixel " << index << " level " << keys.other.level;
        result.blended++;
      } else {
        EXPECT_EQ(entry.z, INVALID_CELL) << "pixel " << index;
        result.single++;
      }

      result.checked++;
    }

    return result;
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
  vir::Buffer keys_buffer = {};
  vir::Buffer counters_buffer = {};
  vir::Buffer candidates_buffer = {};
  vir::Buffer trace_results_buffer = {};
  vir::Buffer cells_staging = {};
  vir::Buffer keys_staging = {};
  vir::Buffer cells_readback = {};
  vir::Buffer keys_readback = {};
  vir::Buffer candidates_readback = {};
  vir::Buffer counters_readback = {};
  vir::Buffer pixel_cell_readback = {};
  bool is_first_frame = true;
  bool is_trace_results_used = false;
  u32 frame_index = 0;
};

template <typename T>
static auto is_finite(const T& value) -> bool {
  auto is_all_finite = true;
  for (auto c = 0; c < T::length(); c++) {
    is_all_finite = is_all_finite && std::isfinite(value[c]);
  }

  return is_all_finite;
}

static auto is_shading(
  const GPU::RTGIHashGridCell& cell, const WallShading& shading, f32 sample_count = 1.0f, f32 tolerance = 1.0e-6f
) -> bool {
  auto is_match = is_close(cell.sample_count, sample_count, tolerance);
  for (auto c = 0; c < 4; c++) {
    is_match = is_match && is_close(cell.sh_y[c], shading.sh_y[c], tolerance);
  }

  for (auto c = 0; c < 2; c++) {
    is_match = is_match && is_close(cell.co_cg[c], shading.co_cg[c], tolerance);
  }

  return is_match;
}

// the cells of every pixel entry that names a surface, both cascades of a blended pixel included
static auto cells_of_surface(const FrameInput& input, const FrameOutput& output, Surface surface) -> std::vector<u32> {
  auto slots = std::vector<u32>{};
  for (auto index = 0_u32; index < HALF_PIXELS; index++) {
    if (input.surface[index] != surface) {
      continue;
    }

    slots.push_back(output.pixel_cells[index].x);
    if (output.pixel_cells[index].z != INVALID_CELL) {
      slots.push_back(output.pixel_cells[index].z);
    }
  }

  std::ranges::sort(slots);
  slots.erase(std::ranges::unique(slots).begin(), slots.end());
  return slots;
}

TEST_F(RTGIHashGridGPUTest, FlatWallKeysMatchTheCPUPorts) {
  const auto input = make_flat_wall();
  const auto output = run(input);
  ASSERT_EQ(output.cells.size(), GPU::RTGI_HASH_GRID_CAPACITY);

  expect_consistent_assignment(input, output);
  const auto check = expect_cpu_keys(input, output);
  EXPECT_GT(check.checked, HALF_PIXELS / 2);
  EXPECT_GT(check.blended, 0u);

  auto levels = std::vector<u32>{};
  for (auto index = 0_u32; index < HALF_PIXELS; index++) {
    const auto keys = pixel_keys(input.position[index], input.normal[index], pixel_width_per_distance);
    if (keys.is_stable && std::ranges::find(levels, keys.primary.level) == levels.end()) {
      levels.push_back(keys.primary.level);
    }
  }

  EXPECT_GE(levels.size(), 2u) << "the wall should span a level boundary";
  for (const auto slot : occupied_slots(output.keys)) {
    EXPECT_TRUE(is_shading(output.cells[slot], WALL_A)) << "cell " << slot;
  }

  std::fprintf(
    stderr,
    "flat wall: %u pixels checked, %u blended, %u single level\n",
    check.checked,
    check.blended,
    check.single
  );
}

// below a target cell size of one min cell there is no neighbour level to blend with
TEST_F(RTGIHashGridGPUTest, NearWallUsesOneCascade) {
  const auto input = make_flat_wall(-0.42f);
  const auto output = run(input);
  ASSERT_EQ(output.cells.size(), GPU::RTGI_HASH_GRID_CAPACITY);

  expect_consistent_assignment(input, output);
  const auto check = expect_cpu_keys(input, output);
  EXPECT_GT(check.checked, HALF_PIXELS / 2);
  EXPECT_EQ(check.blended, 0u);
  for (const auto entry : output.pixel_cells) {
    EXPECT_EQ(entry.z, INVALID_CELL);
  }
}

TEST_F(RTGIHashGridGPUTest, CornerWallsStayApart) {
  const auto input = make_corner();
  const auto output = run(input);
  ASSERT_EQ(output.cells.size(), GPU::RTGI_HASH_GRID_CAPACITY);

  expect_consistent_assignment(input, output);
  const auto check = expect_cpu_keys(input, output);
  EXPECT_GT(check.checked, HALF_PIXELS / 2);
  EXPECT_GT(check.blended, 0u);

  const auto cells_a = cells_of_surface(input, output, Surface::WallA);
  const auto cells_b = cells_of_surface(input, output, Surface::WallB);
  EXPECT_GT(cells_a.size(), 4u);
  EXPECT_GT(cells_b.size(), 4u);
  auto shared = std::vector<u32>{};
  std::ranges::set_intersection(cells_a, cells_b, std::back_inserter(shared));
  EXPECT_TRUE(shared.empty()) << shared.size() << " cells hold pixels of both walls";

  auto buckets_a = std::vector<u32>{};
  auto buckets_b = std::vector<u32>{};
  for (auto index = 0_u32; index < HALF_PIXELS; index++) {
    if (input.surface[index] == Surface::Sky) {
      continue;
    }

    const auto keys = pixel_keys(input.position[index], input.normal[index], pixel_width_per_distance);
    auto& buckets = input.surface[index] == Surface::WallA ? buckets_a : buckets_b;
    if (std::ranges::find(buckets, keys.primary.normal_bucket) == buckets.end()) {
      buckets.push_back(keys.primary.normal_bucket);
    }
  }

  EXPECT_EQ(buckets_a, std::vector<u32>{4u});
  EXPECT_EQ(buckets_b, std::vector<u32>{1u});

  for (const auto slot : cells_a) {
    EXPECT_TRUE(is_shading(output.cells[slot], WALL_A)) << "cell " << slot;
  }

  for (const auto slot : cells_b) {
    EXPECT_TRUE(is_shading(output.cells[slot], WALL_B)) << "cell " << slot;
  }

  std::fprintf(
    stderr,
    "corner: %u pixels checked, %u blended, %u single level\n",
    check.checked,
    check.blended,
    check.single
  );
}

TEST_F(RTGIHashGridGPUTest, BlendRegionPixelsCountIntoBothCascades) {
  constexpr auto max_members = 60_u32;
  auto input = make_corner();
  auto members = std::map<u32, u32>{};
  auto blended = 0_u32;
  for (auto index = 0_u32; index < HALF_PIXELS; index++) {
    const auto keys = pixel_keys(input.position[index], input.normal[index], pixel_width_per_distance);
    const auto is_blended = keys.blend.p_other > 0.0f;
    const auto primary = key_checksum(keys.primary);
    const auto other = key_checksum(keys.other);
    const auto is_full = members[primary] >= max_members || (is_blended && members[other] >= max_members);
    if (!keys.is_stable || is_full) {
      clear_pixel(input, index);
      continue;
    }

    members[primary]++;
    if (is_blended) {
      members[other]++;
      blended++;
    }

    // multiples of 1/256 and 1/512 so fp16 holds them exactly and the mean of at most 64 of them sums exactly
    auto shading = WallShading{};
    shading.sh_y = glm::vec4(
      static_cast<f32>((index * 37u) % 509u) / 256.0f,
      static_cast<f32>((index * 59u) % 503u) / 256.0f - 1.0f,
      static_cast<f32>((index * 71u) % 499u) / 256.0f,
      0.5f + static_cast<f32>((index * 83u) % 491u) / 512.0f
    );
    shading.co_cg = glm::vec2(
      static_cast<f32>((index * 13u) % 61u) / 64.0f - 0.5f,
      static_cast<f32>((index * 17u) % 53u) / 64.0f - 0.25f
    );
    set_shading(input, index, shading);
  }

  ASSERT_GE(blended, 20u);

  const auto output = run(input);
  ASSERT_EQ(output.cells.size(), GPU::RTGI_HASH_GRID_CAPACITY);
  expect_consistent_assignment(input, output);
  const auto check = expect_cpu_keys(input, output);
  EXPECT_EQ(check.blended, blended);

  struct Sum {
    glm::dvec4 sh_y = {};
    glm::dvec2 co_cg = {};
    u32 count = 0;
  };

  auto sums = std::map<u32, Sum>{};
  const auto add = [&](u32 slot, u32 index) {
    auto& sum = sums[slot];
    sum.sh_y += glm::dvec4(input.shading[index].sh_y);
    sum.co_cg += glm::dvec2(input.shading[index].co_cg);
    sum.count++;
  };
  for (auto index = 0_u32; index < HALF_PIXELS; index++) {
    if (input.surface[index] == Surface::Sky) {
      continue;
    }

    add(output.pixel_cells[index].x, index);
    if (output.pixel_cells[index].z != INVALID_CELL) {
      add(output.pixel_cells[index].z, index);
    }
  }

  ASSERT_FALSE(sums.empty());
  for (const auto& [slot, sum] : sums) {
    ASSERT_LE(sum.count, GPU::RTGI_HASH_GRID_BLEND_MAX_PIXELS) << "cell " << slot;
    const auto n = static_cast<f64>(sum.count);
    const auto& cell = output.cells[slot];
    for (auto c = 0; c < 4; c++) {
      EXPECT_TRUE(is_close(cell.sh_y[c], static_cast<f32>(sum.sh_y[c] / n), 1.0e-5f))
        << "cell " << slot << " sh_y." << c << " " << cell.sh_y[c] << " expected " << sum.sh_y[c] / n;
    }

    for (auto c = 0; c < 2; c++) {
      EXPECT_TRUE(is_close(cell.co_cg[c], static_cast<f32>(sum.co_cg[c] / n), 1.0e-5f)) << "cell " << slot;
    }

    EXPECT_FLOAT_EQ(cell.sample_count, 1.0f) << "cell " << slot;
  }

  std::fprintf(stderr, "blend region: %u blended pixels, %zu cells\n", blended, sums.size());
}

// a second frame over cells that already hold a screen history of 16 frames and a different mean
TEST_F(RTGIHashGridGPUTest, BlendFollowsTheFrameSignal) {
  auto input = make_flat_wall();
  const auto first = run(input);
  ASSERT_EQ(first.cells.size(), GPU::RTGI_HASH_GRID_CAPACITY);
  const auto live = occupied_slots(first.keys);
  ASSERT_FALSE(live.empty());
  for (const auto slot : live) {
    EXPECT_TRUE(is_shading(first.cells[slot], WALL_A, 1.0f)) << "cell " << slot;
  }

  auto cells = first.cells;
  for (const auto slot : live) {
    cells[slot].sh_y = glm::vec4(1.0f, -0.5f, 2.0f, 3.0f);
    cells[slot].co_cg = glm::vec2(0.5f, 0.25f);
    cells[slot].sample_count = SCREEN_HISTORY;
  }

  const auto second = run(input, {.cells = &cells, .keys = &first.keys});
  ASSERT_EQ(second.cells.size(), GPU::RTGI_HASH_GRID_CAPACITY);
  ASSERT_EQ(occupied_slots(second.keys), live);
  const auto w = 1.0f / (SCREEN_HISTORY + 1.0f);
  for (const auto slot : live) {
    const auto& cell = second.cells[slot];
    EXPECT_FLOAT_EQ(cell.sample_count, SCREEN_HISTORY) << "cell " << slot;
    for (auto c = 0; c < 4; c++) {
      EXPECT_TRUE(is_close(cell.sh_y[c], glm::mix(cells[slot].sh_y[c], WALL_A.sh_y[c], w), 1.0e-5f))
        << "cell " << slot << " sh_y." << c << " " << cell.sh_y[c];
    }

    for (auto c = 0; c < 2; c++) {
      EXPECT_TRUE(is_close(cell.co_cg[c], glm::mix(cells[slot].co_cg[c], WALL_A.co_cg[c], w), 1.0e-5f))
        << "cell " << slot << " co_cg." << c << " " << cell.co_cg[c];
    }
  }

  set_lambda(input, 1.0f);
  const auto changed = run(input, {.cells = &cells, .keys = &first.keys});
  ASSERT_EQ(changed.cells.size(), GPU::RTGI_HASH_GRID_CAPACITY);
  for (const auto slot : live) {
    EXPECT_TRUE(is_shading(changed.cells[slot], WALL_A, 1.0f, 1.0e-4f)) << "cell " << slot;
  }

  // the same signal again keeps the mean and counts up
  const auto repeated = run(make_flat_wall(), {.cells = &first.cells, .keys = &first.keys});
  ASSERT_EQ(repeated.cells.size(), GPU::RTGI_HASH_GRID_CAPACITY);
  for (const auto slot : live) {
    EXPECT_TRUE(is_shading(repeated.cells[slot], WALL_A, 2.0f)) << "cell " << slot;
  }
}

TEST_F(RTGIHashGridGPUTest, BlendIgnoresPixelsWithoutRays) {
  auto input = make_flat_wall();
  auto bogus = 0_u32;
  for (auto y = 0_u32; y < HALF_SIZE; y += 8) {
    for (auto x = 0_u32; x < HALF_SIZE; x += 8) {
      const auto index = y * HALF_SIZE + x;
      set_shading(input, index, WallShading{glm::vec4(100.0f), glm::vec2(50.0f)});
      input.ray_count[index] = 0;
      bogus++;
    }
  }

  const auto output = run(input);
  ASSERT_EQ(output.cells.size(), GPU::RTGI_HASH_GRID_CAPACITY);

  auto valid_members = std::map<u32, u32>{};
  auto bogus_members = std::map<u32, u32>{};
  for (auto index = 0_u32; index < HALF_PIXELS; index++) {
    if (output.pixel_cells[index].x == INVALID_CELL) {
      continue;
    }

    auto& members = input.ray_count[index] > 0 ? valid_members : bogus_members;
    members[output.pixel_cells[index].x]++;
    if (output.pixel_cells[index].z != INVALID_CELL) {
      members[output.pixel_cells[index].z]++;
    }
  }

  auto mixed = 0_u32;
  for (const auto& [slot, count] : bogus_members) {
    if (valid_members.contains(slot)) {
      mixed++;
      EXPECT_TRUE(is_shading(output.cells[slot], WALL_A)) << "cell " << slot;
      continue;
    }

    EXPECT_EQ(output.cells[slot].sample_count, 0.0f) << "cell " << slot << " only has pixels without rays";
    EXPECT_EQ(output.cells[slot].sh_y, glm::vec4(0.0f)) << "cell " << slot;
  }

  EXPECT_GT(mixed, 0u);
  EXPECT_GT(bogus, 0u);
}

// the debug view and the upscale look cells up per full res pixel, the query only inserts at half res pixel centres, so
// a full res pixel on a grazing floor or in a level sliver relies on the lookup chain reaching a parent
TEST_F(RTGIHashGridGPUTest, GrazingFloorCellsCoverEveryFullResPixel) {
  const auto input = make_floor();
  run(input, {.is_reading = false});
  const auto output = run(input);
  ASSERT_EQ(output.cells.size(), GPU::RTGI_HASH_GRID_CAPACITY);

  expect_consistent_assignment(input, output);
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
      if (std::abs(glm::dot(FLOOR_NORMAL, position)) / distance < 1.0f / GPU::RTGI_HASH_GRID_MAX_FOOTPRINT_STRETCH) {
        continue;
      }

      const auto blend = level_blend(footprint_distance(position, FLOOR_NORMAL), pixel_width_per_distance);
      auto is_stable = blend.is_stable;
      const auto last_level = std::min(
        blend.primary + GPU::RTGI_HASH_GRID_LOOKUP_UP_LEVELS,
        GPU::RTGI_HASH_GRID_MAX_LEVEL
      );
      for (auto level = blend.primary; level <= last_level; level++) {
        is_stable = is_stable && is_cell_stable(position, level);
      }

      if (!is_stable) {
        continue;
      }

      checked++;
      max_distance = std::max(max_distance, distance);
      const auto lookup = lookup_exact(output.keys, output.cells, position, FLOOR_NORMAL, pixel_width_per_distance);
      if (lookup.cell == INVALID_CELL) {
        missing++;
      }
    }
  }

  RecordProperty("checked_full_res_pixels", static_cast<i32>(checked));
  std::fprintf(stderr, "grazing floor: %u full res pixels checked, %u missing\n", checked, missing);
  EXPECT_GT(checked, HALF_PIXELS);
  EXPECT_GT(max_distance, 12.0f * std::abs(FLOOR_Y));
  EXPECT_EQ(missing, 0u) << "of " << checked << " full res floor pixels";
}

TEST_F(RTGIHashGridGPUTest, UnseenCellsAreFreedAfterMaxUntouchedFrames) {
  constexpr auto max_untouched = 3_u32;
  const auto seen = run(make_flat_wall(), {.max_untouched = max_untouched});
  const auto live = occupied_slots(seen.keys);
  ASSERT_FALSE(live.empty());

  const auto sky = FrameInput{};
  for (auto frame = 1_u32; frame < max_untouched; frame++) {
    run(sky, {.max_untouched = max_untouched, .is_reading = false});
  }

  const auto last_alive = run(sky, {.max_untouched = max_untouched});
  ASSERT_EQ(last_alive.cells.size(), GPU::RTGI_HASH_GRID_CAPACITY);
  EXPECT_EQ(occupied_slots(last_alive.keys), live);
  for (const auto slot : live) {
    EXPECT_EQ(last_alive.cells[slot].frames_untouched, max_untouched) << "cell " << slot;
    EXPECT_TRUE(is_shading(last_alive.cells[slot], WALL_A)) << "cell " << slot;
  }

  for (const auto entry : last_alive.pixel_cells) {
    EXPECT_EQ(entry.x, INVALID_CELL);
    EXPECT_EQ(entry.z, INVALID_CELL);
  }

  const auto freed = run(sky, {.max_untouched = max_untouched});
  ASSERT_EQ(freed.cells.size(), GPU::RTGI_HASH_GRID_CAPACITY);
  EXPECT_TRUE(occupied_slots(freed.keys).empty());
  const auto zero = GPU::RTGIHashGridCell{};
  for (const auto slot : live) {
    EXPECT_EQ(freed.keys[slot], 0u) << "cell " << slot << " key was not cleared";
    EXPECT_EQ(std::memcmp(&freed.cells[slot], &zero, sizeof(zero)), 0) << "cell " << slot << " was not cleared";
  }
}

TEST_F(RTGIHashGridGPUTest, HitOnlyCellsWithSamplesBecomeCandidates) {
  const auto input = make_flat_wall();
  const auto first = run(input);
  const auto screen_slots = occupied_slots(first.keys);
  ASSERT_GT(screen_slots.size(), 16u);

  auto cells = first.cells;
  auto keys = first.keys;
  for (const auto slot : screen_slots) {
    cells[slot].hit_count = 5;
    cells[slot].flags |= GPU::RTGI_HASH_GRID_CELL_HAS_SAMPLE;
  }

  auto next_free_slot = 400000_u32;
  const auto add_synthetic = [&](const GPU::RTGIHashGridCell& cell) {
    while (keys[next_free_slot] != 0) {
      next_free_slot++;
    }

    keys[next_free_slot] = synthetic_key(next_free_slot);
    cells[next_free_slot] = cell;
    return next_free_slot++;
  };

  constexpr auto has_sample = GPU::RTGI_HASH_GRID_CELL_HAS_SAMPLE;
  constexpr auto claimed = GPU::RTGI_HASH_GRID_CELL_SAMPLE_CLAIMED;
  auto sampled = std::vector<u32>{};
  auto unsampled = std::vector<u32>{};
  for (auto i = 0_u32; i < 6; i++) {
    sampled.push_back(add_synthetic(make_cell(1 + i, has_sample | (i % 2 == 0 ? claimed : 0u), 3.0f)));
  }

  for (auto i = 0_u32; i < 4; i++) {
    unsampled.push_back(add_synthetic(make_cell(2, i % 2 == 0 ? claimed : 0u, 3.0f)));
  }

  const auto idle = add_synthetic(make_cell(0, has_sample, 3.0f));

  const auto second = run(input, {.cells = &cells, .keys = &keys});
  ASSERT_EQ(second.cells.size(), GPU::RTGI_HASH_GRID_CAPACITY);

  EXPECT_EQ(second.counters.candidate_count, static_cast<u32>(sampled.size()));
  auto candidates = second.candidates;
  std::ranges::sort(candidates);
  std::ranges::sort(sampled);
  EXPECT_EQ(candidates, sampled);

  for (const auto slot : occupied_slots(second.keys)) {
    EXPECT_EQ(second.cells[slot].hit_count, 0u) << "cell " << slot;
    EXPECT_EQ(second.cells[slot].flags & claimed, 0u) << "cell " << slot;
  }

  for (const auto slot : screen_slots) {
    EXPECT_EQ(second.cells[slot].frames_untouched, 0u) << "cell " << slot;
    EXPECT_EQ(second.cells[slot].pixel_count, 0u) << "cell " << slot;
  }

  for (const auto slot : sampled) {
    EXPECT_EQ(second.cells[slot].frames_untouched, 0u) << "cell " << slot;
    EXPECT_NE(second.cells[slot].flags & has_sample, 0u) << "cell " << slot;
  }

  for (const auto slot : unsampled) {
    EXPECT_EQ(second.cells[slot].frames_untouched, 0u) << "cell " << slot;
    EXPECT_EQ(second.cells[slot].flags & has_sample, 0u) << "cell " << slot;
  }

  EXPECT_EQ(second.cells[idle].frames_untouched, 1u);
}

TEST_F(RTGIHashGridGPUTest, TraceArgsPicksDistinctCandidates) {
  struct Case {
    u32 candidates = 0;
    u32 budget = 0;
  };

  for (const auto [n, budget] : std::array{
         Case{40, 16},
         Case{100, 33},
         Case{64, 64},
         Case{10, 64},
         Case{7, 0},
         Case{0, 16},
         Case{1, 1},
         Case{300, 1}
       }) {
    auto state = SyntheticState{};
    auto slots = std::vector<u32>{};
    for (auto i = 0_u32; i < n; i++) {
      slots.push_back(1000 + 37 * i);
      add_cell(state, slots.back(), make_cell(1, GPU::RTGI_HASH_GRID_CELL_HAS_SAMPLE, 1.0f));
    }

    const auto output = run(
      FrameInput{},
      {.budget = budget, .is_tracing = true, .cells = &state.cells, .keys = &state.keys}
    );
    ASSERT_EQ(output.cells.size(), GPU::RTGI_HASH_GRID_CAPACITY);
    const auto label = "candidates " + std::to_string(n) + " budget " + std::to_string(budget);

    ASSERT_EQ(output.counters.candidate_count, n) << label;
    const auto count = std::min(n, std::max(budget, 1_u32));
    const auto stride = std::max(n / std::max(count, 1_u32), 1_u32);
    const auto rotation = n > 0 ? lowbias32(output.frame_index) % n : 0_u32;
    EXPECT_EQ(output.counters.trace_count, count) << label;
    EXPECT_EQ(output.counters.trace_stride, stride) << label;
    EXPECT_EQ(output.counters.trace_rotation, rotation) << label;
    if (n > budget && budget > 0) {
      EXPECT_EQ(output.counters.trace_count, budget) << label;
    }

    auto traced = std::vector<u32>{};
    for (auto i = 0_u32; i < output.counters.trace_count; i++) {
      traced.push_back(output.candidates[(i * output.counters.trace_stride + output.counters.trace_rotation) % n]);
    }

    std::ranges::sort(traced);
    EXPECT_EQ(std::ranges::adjacent_find(traced), traced.end()) << label << " traces a candidate twice";
    EXPECT_TRUE(std::ranges::includes(slots, traced)) << label;
    if (n <= std::max(budget, 1_u32)) {
      EXPECT_EQ(traced, slots) << label << " should trace every candidate";
    }
  }
}

TEST_F(RTGIHashGridGPUTest, IntegrateBlendsRaysIntoCells) {
  constexpr auto history = 32.0f;
  constexpr auto nan = std::numeric_limits<f32>::quiet_NaN();
  constexpr auto inf = std::numeric_limits<f32>::infinity();
  const auto direction = glm::normalize(glm::vec3(0.3f, 0.8f, 0.5f));
  const auto bright = glm::vec3(800.0f, 400.0f, 200.0f);

  struct Case {
    std::string_view name = {};
    glm::vec3 radiance = {};
    f32 sample_count = 0.0f;
    glm::vec4 sh_y = glm::vec4(0.2f, 0.1f, -0.1f, 0.5f);
    glm::vec2 co_cg = glm::vec2(0.05f, -0.02f);
    f32 gradient = 0.0f;
  };

  const auto cases = std::array{
    Case{"blend", glm::vec3(0.8f, 0.4f, 0.2f), 10.0f},
    Case{"at history", glm::vec3(0.8f, 0.4f, 0.2f), 32.0f},
    Case{"past history", glm::vec3(0.8f, 0.4f, 0.2f), 50.0f},
    Case{"firefly clamped", bright, 8.0f},
    Case{"firefly clamped at 3 samples", bright, 3.0f},
    Case{"no reference takes the sample whole", bright, 0.0f, glm::vec4(0.0f), glm::vec2(0.0f)},
    Case{"inherited mean is a reference", bright, 0.0f, glm::vec4(0.2f, 0.1f, -0.1f, 0.5f), glm::vec2(0.0f)},
    Case{
      "gradient halves the history",
      glm::vec3(0.8f, 0.4f, 0.2f),
      20.0f,
      glm::vec4(0.2f, 0.1f, -0.1f, 0.5f),
      glm::vec2(0.0f),
      0.27f
    },
    Case{
      "gradient drops the history",
      glm::vec3(0.8f, 0.4f, 0.2f),
      20.0f,
      glm::vec4(0.2f, 0.1f, -0.1f, 0.5f),
      glm::vec2(0.0f),
      1.0f
    },
    Case{
      "gradient inside the dead zone",
      glm::vec3(0.8f, 0.4f, 0.2f),
      20.0f,
      glm::vec4(0.2f, 0.1f, -0.1f, 0.5f),
      glm::vec2(0.0f),
      0.02f
    },
    Case{"nan gradient", glm::vec3(0.8f, 0.4f, 0.2f), 20.0f, glm::vec4(0.2f, 0.1f, -0.1f, 0.5f), glm::vec2(0.0f), nan},
    Case{"nan", glm::vec3(nan, 0.4f, 0.2f), 10.0f},
    Case{"inf", glm::vec3(inf, inf, 0.2f), 10.0f},
  };

  auto state = SyntheticState{};
  auto slots = std::vector<u32>{};
  auto results = std::vector<GPU::RTGIHashGridTraceResult>{};
  for (auto i = 0_u32; i < cases.size(); i++) {
    auto cell = make_cell(1, GPU::RTGI_HASH_GRID_CELL_HAS_SAMPLE, cases[i].sample_count);
    cell.sh_y = cases[i].sh_y;
    cell.co_cg = cases[i].co_cg;
    slots.push_back(2000 + 17 * i);
    add_cell(state, slots.back(), cell);
    results.push_back(
      {.radiance = cases[i].radiance,
       .packed_dir = compress_normal_32(direction),
       .cell = slots.back(),
       .gradient = cases[i].gradient}
    );
  }

  // a candidate no result names, a result outside the grid, and a live cell that nothing touches
  auto filler = make_cell(1, GPU::RTGI_HASH_GRID_CELL_HAS_SAMPLE, 6.0f);
  filler.sh_y = glm::vec4(0.7f, 0.6f, 0.5f, 0.4f);
  const auto filler_slot = 2000_u32 + 17 * static_cast<u32>(cases.size());
  add_cell(state, filler_slot, filler);
  results.push_back(
    {.radiance = glm::vec3(5.0f), .packed_dir = compress_normal_32(direction), .cell = GPU::RTGI_HASH_GRID_CAPACITY}
  );
  auto bystander = make_cell(0, GPU::RTGI_HASH_GRID_CELL_HAS_SAMPLE, 6.0f);
  bystander.sh_y = glm::vec4(0.9f, 0.8f, 0.7f, 0.6f);
  add_cell(state, filler_slot + 17, bystander);

  const auto budget = static_cast<u32>(results.size());
  const auto output = run(
    FrameInput{},
    {.history = history,
     .budget = budget,
     .is_tracing = true,
     .cells = &state.cells,
     .keys = &state.keys,
     .trace_results = results}
  );
  ASSERT_EQ(output.cells.size(), GPU::RTGI_HASH_GRID_CAPACITY);
  ASSERT_EQ(output.counters.candidate_count, budget);
  ASSERT_EQ(output.counters.trace_count, budget);

  for (auto i = 0_u32; i < cases.size(); i++) {
    const auto& before = state.cells[slots[i]];
    const auto& after = output.cells[slots[i]];
    const auto expected = expected_integrate(before, cases[i].radiance, direction, cases[i].gradient, history);
    const auto name = std::string(cases[i].name);
    EXPECT_TRUE(is_finite(after.sh_y) && is_finite(after.co_cg)) << name;
    EXPECT_TRUE(std::isfinite(after.sample_count)) << name;
    EXPECT_TRUE(is_close(after.sample_count, expected.sample_count, 1.0e-5f))
      << name << " count " << after.sample_count;
    for (auto c = 0; c < 4; c++) {
      EXPECT_TRUE(is_close(after.sh_y[c], expected.sh_y[c], 1.0e-4f))
        << name << " sh_y." << c << " " << after.sh_y[c] << " expected " << expected.sh_y[c];
    }

    for (auto c = 0; c < 2; c++) {
      EXPECT_TRUE(is_close(after.co_cg[c], expected.co_cg[c], 1.0e-4f))
        << name << " co_cg." << c << " " << after.co_cg[c] << " expected " << expected.co_cg[c];
    }
  }

  EXPECT_FLOAT_EQ(output.cells[slots[0]].sample_count, 11.0f);
  EXPECT_FLOAT_EQ(output.cells[slots[1]].sample_count, history);
  EXPECT_FLOAT_EQ(output.cells[slots[2]].sample_count, history);
  EXPECT_FLOAT_EQ(output.cells[slots[3]].sample_count, 9.0f);

  // the ray's y is 450, the clamp keeps it at 8 * 0.5
  EXPECT_NEAR(output.cells[slots[3]].sh_y.w, 0.5f + (4.0f - 0.5f) / 9.0f, 1.0e-4f);
  EXPECT_NEAR(output.cells[slots[4]].sh_y.w, 0.5f + (4.0f - 0.5f) / 4.0f, 1.0e-4f);

  // no sample and no mean to compare against, so nothing is clamped
  EXPECT_NEAR(output.cells[slots[5]].sh_y.w, 450.0f, 1.0e-2f);
  EXPECT_FLOAT_EQ(output.cells[slots[5]].sample_count, 1.0f);
  EXPECT_NEAR(output.cells[slots[6]].sh_y.w, 4.0f, 1.0e-4f);

  // a ray luminance of 0.45 against a mean of 0.5
  EXPECT_NEAR(output.cells[slots[7]].sample_count, 11.0f, 1.0e-3f);
  EXPECT_NEAR(output.cells[slots[7]].sh_y.w, 0.5f + (0.45f - 0.5f) / 11.0f, 1.0e-4f);
  EXPECT_FLOAT_EQ(output.cells[slots[8]].sample_count, 1.0f);
  EXPECT_NEAR(output.cells[slots[8]].sh_y.w, 0.45f, 1.0e-4f);
  EXPECT_FLOAT_EQ(output.cells[slots[9]].sample_count, 21.0f);
  EXPECT_FLOAT_EQ(output.cells[slots[10]].sample_count, 21.0f);

  EXPECT_EQ(output.cells[filler_slot].sh_y, filler.sh_y);
  EXPECT_EQ(output.cells[filler_slot].co_cg, filler.co_cg);
  EXPECT_EQ(output.cells[filler_slot].sample_count, filler.sample_count);
  EXPECT_EQ(output.cells[filler_slot + 17].sh_y, bystander.sh_y);
  EXPECT_EQ(output.cells[filler_slot + 17].frames_untouched, 1u);
}

TEST_F(RTGIHashGridGPUTest, IntegrateFollowsLightingChanges) {
  constexpr auto history = 32.0f;
  constexpr auto slot = 3000_u32;
  const auto direction = glm::vec3(0.0f, 1.0f, 0.0f);

  // feeds one grey sample per frame into a converged cell and returns the cell's mean luminance after each one
  const auto follow = [&](f32 start_y, f32 sample_y, f32 gradient, usize frames) {
    auto state = SyntheticState{};
    auto cell = make_cell(1, GPU::RTGI_HASH_GRID_CELL_HAS_SAMPLE, history);
    cell.sh_y = glm::vec4(0.0f, 0.0f, 0.0f, start_y);
    add_cell(state, slot, cell);

    auto trajectory = std::vector<f32>{};
    for (usize frame = 0; frame < frames; frame++) {
      state.cells[slot].hit_count = 1;
      state.cells[slot].flags = GPU::RTGI_HASH_GRID_CELL_HAS_SAMPLE;
      const auto result = GPU::RTGIHashGridTraceResult{
        .radiance = glm::vec3(sample_y),
        .packed_dir = compress_normal_32(direction),
        .cell = slot,
        .gradient = gradient,
      };
      auto output = run(
        FrameInput{},
        {.history = history,
         .budget = 1,
         .is_tracing = true,
         .cells = &state.cells,
         .keys = &state.keys,
         .trace_results = std::span{&result, 1}}
      );
      EXPECT_EQ(output.cells.size(), GPU::RTGI_HASH_GRID_CAPACITY);
      if (output.cells.size() != GPU::RTGI_HASH_GRID_CAPACITY) {
        break;
      }

      EXPECT_EQ(output.counters.trace_count, 1u);
      state.cells = std::move(output.cells);
      state.keys = std::move(output.keys);
      trajectory.push_back(state.cells[slot].sh_y.w);
    }

    return trajectory;
  };

  const auto describe = [](std::span<const f32> trajectory) {
    auto text = std::string{"trajectory"};
    for (const auto value : trajectory) {
      text += " " + std::to_string(value);
    }

    return text;
  };

  // a gradient this large drops the history, so the cell turns into the running mean of the new lighting
  const auto changed = follow(1.0f, 0.05f, 0.95f, 3);
  ASSERT_EQ(changed.size(), 3u);
  EXPECT_NEAR(changed.back(), 0.05f, 0.005f) << describe(changed);

  const auto unchanged = follow(1.0f, 0.05f, 0.0f, 1);
  ASSERT_EQ(unchanged.size(), 1u);
  auto reference = make_cell(1, GPU::RTGI_HASH_GRID_CELL_HAS_SAMPLE, history);
  reference.sh_y = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
  const auto expected = expected_integrate(reference, glm::vec3(0.05f), direction, 0.0f, history);
  EXPECT_NEAR(unchanged.front(), expected.sh_y.w, 1.0e-5f);
  EXPECT_NEAR(unchanged.front(), 1.0f + (0.05f - 1.0f) / (history + 1.0f), 1.0e-5f);
}

// every cell that got pixels has a sample, and its position and normal come from one of its pixels
TEST_F(RTGIHashGridGPUTest, SampleWriterKeepsPositionAndNormalTogether) {
  const auto input = make_bumpy_wall();
  auto distinct_normal_cells = 0_u32;
  for (auto frame = 0_u32; frame < 3; frame++) {
    const auto output = run(input);
    ASSERT_EQ(output.cells.size(), GPU::RTGI_HASH_GRID_CAPACITY);
    expect_consistent_assignment(input, output);

    auto members = std::map<u32, std::vector<u32>>{};
    for (auto index = 0_u32; index < HALF_PIXELS; index++) {
      if (output.pixel_cells[index].x == INVALID_CELL) {
        continue;
      }

      members[output.pixel_cells[index].x].push_back(index);
      if (output.pixel_cells[index].z != INVALID_CELL) {
        members[output.pixel_cells[index].z].push_back(index);
      }
    }

    ASSERT_FALSE(members.empty());
    for (const auto& [slot, pixels] : members) {
      const auto& cell = output.cells[slot];
      ASSERT_NE(cell.flags & GPU::RTGI_HASH_GRID_CELL_HAS_SAMPLE, 0u) << "frame " << frame << " cell " << slot;
      EXPECT_EQ(cell.flags & GPU::RTGI_HASH_GRID_CELL_SAMPLE_CLAIMED, 0u) << "cell " << slot;

      auto matches = std::vector<u32>{};
      auto normal_codes = std::vector<u32>{};
      for (const auto index : pixels) {
        normal_codes.push_back(compress_normal_32(input.normal[index]));
        if (glm::distance(input.position[index], cell.sample_position) < 1.0e-3f) {
          matches.push_back(index);
        }
      }

      ASSERT_EQ(matches.size(), 1u) << "frame " << frame << " cell " << slot << " sample position matches no pixel";
      const auto expected = compress_normal_32(decompress_normal_32(compress_normal_32(input.normal[matches[0]])));
      const auto dx = std::abs(static_cast<i32>(cell.sample_normal & 0xffffu) - static_cast<i32>(expected & 0xffffu));
      const auto dy = std::abs(static_cast<i32>(cell.sample_normal >> 16u) - static_cast<i32>(expected >> 16u));
      EXPECT_LE(dx, 1) << "frame " << frame << " cell " << slot << " normal of another pixel";
      EXPECT_LE(dy, 1) << "frame " << frame << " cell " << slot << " normal of another pixel";

      std::ranges::sort(normal_codes);
      normal_codes.erase(std::ranges::unique(normal_codes).begin(), normal_codes.end());
      if (normal_codes.size() > 1) {
        distinct_normal_cells++;
      }
    }
  }

  EXPECT_GT(distinct_normal_cells, 0u) << "no cell had pixels with different normals, the test proves nothing";
}
} // namespace ox
