#include <SDL3/SDL_filesystem.h>
#include <VkBootstrap.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <basisu/encoder/basisu_enc.h>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <gtest/gtest.h>
#include <memory>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>
#include <vir/Types.hpp>

#ifdef OX_PLATFORM_LINUX
  #include <dlfcn.h>
  #include <link.h>
#endif

#include <vir/RenderGraph.hpp>

#include "Asset/AssetFile.hpp"
#include "Core/Base.hpp"
#include "Memory/SlotMap.hpp"
#include "Render/RenderContext.hpp"
#include "Render/RenderResources.hpp"
#include "Render/RendererInstance.hpp"
#include "Render/Utils/PushConstants.hpp"
#include "Render/Utils/Samplers.hpp"
#include "Scene/Components.hpp"

namespace ox {
constexpr static auto SHAPE_SIZE = 128_u32;
constexpr static auto WEATHER_SIZE = 512_u32;
constexpr static auto DETAIL_SIZE = 64_u32;
constexpr static auto CURL_SIZE = 128_u32;

static VKAPI_ATTR auto VKAPI_CALL validation_message(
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

static auto retain_driver_modules() -> void {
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

static auto engine_pack() -> option<AssetFile> {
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

struct Texels {
  u32 width = 0;
  u32 height = 0;
  u32 depth = 1;
  std::vector<u8> rgba = {};

  auto at(u32 x, u32 y, u32 z, u32 channel) const -> f32 {
    return static_cast<f32>(rgba[((usize(z) * height + y) * width + x) * 4 + channel]) / 255.0f;
  }

  auto size_on(u32 axis) const -> u32 { return axis == 0 ? width : axis == 1 ? height : depth; }
};

struct SeamStats {
  f32 seam = 0.0f;
  f32 interior = 0.0f;
};

static auto seam_stats(const Texels& texels, u32 channel, u32 axis) -> SeamStats {
  const auto count = texels.size_on(axis);
  auto seam_sum = 0.0;
  auto seam_count = 0_u64;
  auto interior_sum = 0.0;
  auto interior_count = 0_u64;
  for (u32 z = 0; z < texels.depth; z++) {
    for (u32 y = 0; y < texels.height; y++) {
      for (u32 x = 0; x < texels.width; x++) {
        const auto coordinate = std::array{x, y, z}[axis];
        if (coordinate + 1 >= count) {
          continue;
        }

        auto next = std::array{x, y, z};
        next[axis] += 1;
        interior_sum += std::abs(texels.at(x, y, z, channel) - texels.at(next[0], next[1], next[2], channel));
        interior_count++;

        if (coordinate == 0) {
          auto last = std::array{x, y, z};
          last[axis] = count - 1;
          seam_sum += std::abs(texels.at(x, y, z, channel) - texels.at(last[0], last[1], last[2], channel));
          seam_count++;
        }
      }
    }
  }

  return {
    .seam = static_cast<f32>(seam_sum / static_cast<f64>(seam_count)),
    .interior = static_cast<f32>(interior_sum / static_cast<f64>(interior_count)),
  };
}

static auto percentile_value(const Texels& texels, u32 channel, f64 fraction) -> f32 {
  auto histogram = std::array<u64, 256>{};
  const auto total = usize(texels.width) * texels.height * texels.depth;
  for (usize index = 0; index < total; index++) {
    histogram[texels.rgba[index * 4 + channel]]++;
  }

  const auto target = static_cast<u64>(fraction * static_cast<f64>(total));
  auto accumulated = 0_u64;
  for (u32 value = 0; value < 256; value++) {
    accumulated += histogram[value];
    if (accumulated >= target) {
      return static_cast<f32>(value) / 255.0f;
    }
  }

  return 1.0f;
}

static auto percentile_span(const Texels& texels, u32 channel) -> f32 {
  return percentile_value(texels, channel, 0.99) - percentile_value(texels, channel, 0.01);
}

static auto write_png(const std::filesystem::path& path, u32 width, u32 height, std::span<const u8> rgba) -> void {
  auto image = basisu::image(width, height);
  std::memcpy(image.get_ptr(), rgba.data(), std::min(rgba.size(), usize(width) * height * 4));
  basisu::save_png(path.string().c_str(), image);
}

// grayscale of `value`, repeated twice on both axes so a bad seam shows
static auto write_tiled_png(const std::filesystem::path& path, u32 size, const std::function<f32(u32, u32)>& value)
  -> void {
  auto pixels = std::vector<u8>(usize(size) * 2 * size * 2 * 4);
  for (u32 y = 0; y < size * 2; y++) {
    for (u32 x = 0; x < size * 2; x++) {
      const auto gray = static_cast<u8>(std::lround(std::clamp(value(x % size, y % size), 0.0f, 1.0f) * 255.0f));
      const auto offset = (usize(y) * size * 2 + x) * 4;
      pixels[offset + 0] = gray;
      pixels[offset + 1] = gray;
      pixels[offset + 2] = gray;
      pixels[offset + 3] = 255;
    }
  }

  write_png(path, size * 2, size * 2, pixels);
}

static auto half_to_float(u16 half) -> f32 {
  const auto sign = (half & 0x8000_u32) << 16;
  const auto exponent = (half >> 10) & 0x1f_u32;
  const auto mantissa = half & 0x3ff_u32;
  if (exponent == 0) {
    const auto magnitude = std::ldexp(static_cast<f32>(mantissa), -24);
    return sign ? -magnitude : magnitude;
  }

  if (exponent == 31) {
    return std::bit_cast<f32>(sign | 0x7f800000_u32 | (mantissa << 13));
  }

  return std::bit_cast<f32>(sign | ((exponent + 112) << 23) | (mantissa << 13));
}

static auto srgb_encode(f32 value) -> f32 {
  value = std::clamp(value, 0.0f, 1.0f);
  return value < 0.0031308f ? 12.92f * value : 1.055f * std::pow(value, 1.0f / 2.4f) - 0.055f;
}

static auto cumulus_layer(u32 seed) -> GPU::CloudLayer {
  auto layer = RendererInstance::cloud_layer_from_component(CloudComponent::cumulus());
  layer.seed = seed;
  return layer;
}

static auto single_layer_clouds() -> GPU::Clouds {
  auto clouds = GPU::Clouds{};
  clouds.layer_count = 1;
  return clouds;
}

struct ViewSetup {
  glm::vec3 position = {};
  glm::vec3 forward = {};
  f32 fov_degrees = 60.0f;
  f32 sun_azimuth_degrees = 30.0f;
  f32 sun_elevation_degrees = 35.0f;
  GPU::Clouds params = single_layer_clouds();
  GPU::Atmosphere atmosphere = {};
  f32 sun_intensity = 10.0f;
  glm::vec3 sky_radiance = {0.6f, 1.0f, 2.0f};
  // dumps only, the furnace and sweep math expects a black background
  bool has_sky_background = false;
};

static auto horizon_view() -> ViewSetup {
  const auto pitch = glm::radians(8.0f);
  return {
    .position = glm::vec3(0.0f, 0.3f / GPU::CAMERA_SCALE_UNIT, 0.0f),
    .forward = glm::vec3(0.0f, std::sin(pitch), -std::cos(pitch)),
    .fov_degrees = 60.0f,
  };
}

static auto sky_layers_view(f32 pitch_degrees) -> ViewSetup {
  auto view = horizon_view();
  const auto pitch = glm::radians(pitch_degrees);
  view.forward = glm::vec3(0.0f, std::sin(pitch), -std::cos(pitch));
  const auto presets = std::array{
    CloudComponent::stratus(),
    CloudComponent::cumulus(),
    CloudComponent::altocumulus(),
    CloudComponent::cirrocumulus(),
    CloudComponent::cirrus(),
  };
  view.params.layer_count = static_cast<u32>(presets.size());
  for (auto slot = 0_u32; slot < presets.size(); slot++) {
    view.params.layers[slot] = RendererInstance::cloud_layer_from_component(presets[slot]);
    view.params.layers[slot].weather_slice = slot;
  }

  return view;
}

// one preset alone, seen from the ground at a pitch that puts most of its layer in frame
static auto preset_view(const CloudComponent& preset, f32 pitch_degrees) -> ViewSetup {
  auto view = horizon_view();
  const auto pitch = glm::radians(pitch_degrees);
  view.forward = glm::vec3(0.0f, std::sin(pitch), -std::cos(pitch));
  view.fov_degrees = 70.0f;
  view.params.layer_count = 1;
  view.params.layers[0] = RendererInstance::cloud_layer_from_component(preset);
  view.params.layers[0].weather_slice = 0;
  return view;
}

static auto with_ms_model(ViewSetup setup, GPU::CloudMsModel model) -> ViewSetup {
  setup.params.ms_model = model;
  return setup;
}

constexpr static auto REFERENCE_CACHE_VERSION = 2_u32;
// cloud_ms_features.slang, 22 features then f_sun, f_sky, f_ground and the group id
constexpr static auto CLOUD_MS_FEATURE_COUNT = 22_u32;
constexpr static auto CLOUD_MS_TARGET_COUNT = 3_u32;
constexpr static auto CLOUD_MS_RECORD_FLOATS = CLOUD_MS_FEATURE_COUNT + CLOUD_MS_TARGET_COUNT + 1_u32;

struct KeyHasher {
  u64 value = 0xcbf29ce484222325_u64;

  template <typename T>
  auto mix(this KeyHasher& self, const T& item) -> void {
    for (const auto byte : std::span<const u8>(reinterpret_cast<const u8*>(&item), sizeof(T))) {
      self.value = (self.value ^ byte) * 0x100000001b3_u64;
    }
  }
};

// everything the path tracer reads and nothing it ignores, so retuning the real-time lighting keeps the cache
static auto reference_cache_key(const ViewSetup& setup, glm::uvec2 render_size, u32 spp) -> u64 {
  auto hasher = KeyHasher{};
  hasher.mix(REFERENCE_CACHE_VERSION);
  hasher.mix(render_size);
  hasher.mix(spp);
  hasher.mix(setup.position);
  hasher.mix(setup.forward);
  hasher.mix(setup.fov_degrees);
  hasher.mix(setup.sun_azimuth_degrees);
  hasher.mix(setup.sun_elevation_degrees);
  hasher.mix(setup.sun_intensity);
  hasher.mix(setup.sky_radiance);
  hasher.mix(setup.atmosphere);
  hasher.mix(setup.params.layer_count);
  for (const auto& layer : setup.params.layers) {
    hasher.mix(layer.form);
    hasher.mix(layer.phase);
    hasher.mix(layer.seed);
    hasher.mix(layer.coverage);
    hasher.mix(layer.coverage_variation);
    hasher.mix(layer.layer_bottom_km);
    hasher.mix(layer.layer_thickness_km);
    hasher.mix(layer.weather_extent_km);
    hasher.mix(layer.cloud_size_km);
    hasher.mix(layer.size_spread);
    hasher.mix(layer.aspect);
    hasher.mix(layer.aspect_spread);
    hasher.mix(layer.base_water_fraction);
    hasher.mix(layer.billow_scale_km);
    hasher.mix(layer.billow_depth_km);
    hasher.mix(layer.detail_scale_km);
    hasher.mix(layer.detail_depth_km);
    hasher.mix(layer.edge_width_km);
    hasher.mix(layer.edge_softness);
    hasher.mix(layer.dome_roundness);
    hasher.mix(layer.curl_scale_km);
    hasher.mix(layer.curl_strength_km);
    hasher.mix(layer.extinction_per_km);
    hasher.mix(layer.max_distance_km);
    hasher.mix(layer.detail_distance_km);
    hasher.mix(layer.droplet_diameter_um);
    hasher.mix(layer.wind_direction);
    hasher.mix(layer.wind_skew_km);
    hasher.mix(layer.wind_stretch);
    hasher.mix(layer.wind_veer);
    hasher.mix(layer.wind_offset_km);
    hasher.mix(layer.weather_offset_km);
    hasher.mix(layer.weather_slice);
  }

  return hasher.value;
}

struct CloudsGPU : testing::Test {
  struct WorkingDirectory {
    std::filesystem::path previous = std::filesystem::current_path();
    std::filesystem::path temporary = std::filesystem::temp_directory_path() /
                                      ("oxylus-clouds-gpu-" +
                                       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

    WorkingDirectory() {
      std::filesystem::create_directories(temporary);
      std::filesystem::current_path(temporary);
    }
    ~WorkingDirectory() {
      std::filesystem::current_path(previous);
      std::filesystem::remove_all(temporary);
    }
  };

  std::atomic<u32> validation_errors{0};
  vkb::Instance instance = {};
  vkb::Device device = {};
  std::unique_ptr<WorkingDirectory> directory = {};
  std::unique_ptr<RenderContext> render = {};
  bool is_device_created = false;

  auto SetUp() -> void override {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    auto builder = vkb::InstanceBuilder{};
    builder.set_headless().require_api_version(1, 3, 0).enable_extension(VK_KHR_SURFACE_EXTENSION_NAME);
    if (std::getenv("OX_CLOUDS_GPU_VALIDATION")) {
      builder.request_validation_layers()
        .set_debug_callback(validation_message)
        .set_debug_callback_user_data_pointer(&validation_errors)
        .add_validation_feature_enable(VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT);
    }

    const auto built_instance = builder.build();
    if (!built_instance) {
      GTEST_SKIP() << "headless Vulkan instance unavailable: " << built_instance.error().message();
    }

    instance = *built_instance;
    auto features = VkPhysicalDeviceFeatures{};
    features.shaderInt64 = VK_TRUE;
    features.shaderInt16 = VK_TRUE;
    features.shaderStorageImageReadWithoutFormat = VK_TRUE;
    features.shaderStorageImageWriteWithoutFormat = VK_TRUE;
    features.shaderStorageImageExtendedFormats = VK_TRUE;
    auto features11 = VkPhysicalDeviceVulkan11Features{};
    features11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
    features11.storageBuffer16BitAccess = VK_TRUE;
    features11.uniformAndStorageBuffer16BitAccess = VK_TRUE;
    features11.storagePushConstant16 = VK_TRUE;
    auto features12 = VkPhysicalDeviceVulkan12Features{};
    features12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
    features12.timelineSemaphore = VK_TRUE;
    features12.bufferDeviceAddress = VK_TRUE;
    features12.scalarBlockLayout = VK_TRUE;
    features12.vulkanMemoryModel = VK_TRUE;
    features12.vulkanMemoryModelDeviceScope = VK_TRUE;
    features12.descriptorIndexing = VK_TRUE;
    features12.runtimeDescriptorArray = VK_TRUE;
    features12.descriptorBindingPartiallyBound = VK_TRUE;
    features12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
    features12.descriptorBindingStorageImageUpdateAfterBind = VK_TRUE;
    features12.descriptorBindingUpdateUnusedWhilePending = VK_TRUE;
    features12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
    features12.shaderStorageBufferArrayNonUniformIndexing = VK_TRUE;
    features12.shaderInt8 = VK_TRUE;
    features12.uniformAndStorageBuffer8BitAccess = VK_TRUE;
    features12.storageBuffer8BitAccess = VK_TRUE;
    auto features13 = VkPhysicalDeviceVulkan13Features{};
    features13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
    features13.synchronization2 = VK_TRUE;
    features13.dynamicRendering = VK_TRUE;
    features13.maintenance4 = VK_TRUE;
    features13.robustImageAccess = VK_TRUE;
    const auto physical = vkb::PhysicalDeviceSelector(instance)
                            .require_present(false)
                            .add_required_extension(VK_KHR_SWAPCHAIN_EXTENSION_NAME)
                            .set_minimum_version(1, 3)
                            .set_required_features(features)
                            .set_required_features_11(features11)
                            .set_required_features_12(features12)
                            .set_required_features_13(features13)
                            .select();
    if (!physical) {
      GTEST_SKIP() << "no Vulkan device supports the cloud bake shaders: " << physical.error().message();
    }

    const auto built_device = vkb::DeviceBuilder(*physical).build();
    ASSERT_TRUE(built_device) << built_device.error().message();
    device = *built_device;
    is_device_created = true;

    auto context = vir::Context::create(
      {.instance = instance.instance,
       .physical_device = physical->physical_device,
       .device = device.device,
       .get_instance_proc_addr = instance.fp_vkGetInstanceProcAddr}
    );
    ASSERT_TRUE(context);
    const auto queue = device.get_queue_index(vkb::QueueType::graphics);
    ASSERT_TRUE(queue);
    ASSERT_TRUE((*context)->create_command_queue(*queue, vir::DomainFlag::Graphics));
    directory = std::make_unique<WorkingDirectory>();
    render = std::make_unique<RenderContext>();
    ASSERT_TRUE(render->initialize_graph(std::move(*context)));

    constexpr auto capacity = 64_u32;
    const auto bindings = std::array{
      VkDescriptorSetLayoutBinding{0, VK_DESCRIPTOR_TYPE_SAMPLER, capacity, VK_SHADER_STAGE_ALL, nullptr},
      VkDescriptorSetLayoutBinding{1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, capacity, VK_SHADER_STAGE_ALL, nullptr},
      VkDescriptorSetLayoutBinding{2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, capacity, VK_SHADER_STAGE_ALL, nullptr},
    };
    constexpr auto binding_flag = VkDescriptorBindingFlags(
      VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT
    );
    auto descriptor_set = render->create_persistent_descriptor_set(
      bindings,
      std::array<VkDescriptorBindingFlags, 3>{binding_flag, binding_flag, binding_flag}
    );
    ASSERT_TRUE(descriptor_set);
    render->resources->descriptor_set = std::move(*descriptor_set);

    const auto pack = engine_pack();
    ASSERT_TRUE(pack) << "engine.oxpack must be built before this test";
    for (const auto& entry : pack->entries) {
      const auto* shader = std::get_if<ShaderPipelineData>(&entry.data);
      const auto is_cloud_shader = shader && std::string_view(shader->module_name).starts_with("cloud");
      if (is_cloud_shader) {
        ASSERT_TRUE(render->create_pipeline(*shader));
      }
    }
    ASSERT_NE(render->pipeline("cloud_shape_noise_bake"), vir::PipelineID::Invalid);
    ASSERT_NE(render->pipeline("cloud_weather_bake"), vir::PipelineID::Invalid);
    ASSERT_NE(render->pipeline("cloud_detail_noise_bake"), vir::PipelineID::Invalid);
    ASSERT_NE(render->pipeline("cloud_curl_noise_bake"), vir::PipelineID::Invalid);
    ASSERT_NE(render->pipeline("clouds_apply"), vir::PipelineID::Invalid);
  }

  auto TearDown() -> void override {
    EXPECT_EQ(validation_errors.load(std::memory_order_relaxed), 0u);
    render.reset();
    directory.reset();
    if (is_device_created) {
      retain_driver_modules();
      vkb::destroy_device(device);
    }

    if (instance.instance != VK_NULL_HANDLE) {
      vkb::destroy_instance(instance);
    }
  }

  auto bake(
    this CloudsGPU& self,
    vir::Extent3D extent,
    bool is_3d,
    const std::function<std::pair<vir::ValueID, std::function<void(vir::Program&)>>(vir::Module&, vir::ValueID)>&
      record,
    u32 layer_count = 1,
    vir::Format format = vir::Format::RGBA8Unorm,
    u32 level_count = 1
  ) -> Texels {
    auto& render_context = *self.render;
    constexpr auto usage = vir::ImageUsageFlags::Sampled | vir::ImageUsageFlags::Storage |
                           vir::ImageUsageFlags::TransferSrc | vir::ImageUsageFlags::TransferDst;
    const auto is_16_bit = format == vir::Format::RGBA16Unorm;
    const auto is_array = layer_count > 1;
    const auto view_type = is_3d      ? vir::ImageViewType::e3D
                           : is_array ? vir::ImageViewType::e2DArray
                                      : vir::ImageViewType::e2D;

    const auto image_id = render_context.allocate_image({
      .extent = extent,
      .format = format,
      .usage = usage,
      .image_type = is_3d ? vir::ImageType::e3D : vir::ImageType::e2D,
      .view_type = view_type,
      .mip_levels = level_count,
      .array_layers = layer_count,
      .name = "test cloud noise",
    });
    EXPECT_TRUE(image_id);
    const auto image = render_context.image(*image_id);
    const auto view_id = render_context.allocate_image_view({
      .image = image.handle,
      .format = format,
      .view_type = view_type,
      .range = image.subresource_range(),
      .usage = usage,
      .name = "test cloud noise view",
    });
    EXPECT_TRUE(view_id);
    auto attachment = vir::ImageAttachment::from_image(image, VK_IMAGE_LAYOUT_UNDEFINED);
    attachment.image_view = render_context.image_view(*view_id).handle;
    attachment.view_type = view_type;
    attachment.subresource_range = image.subresource_range();

    // only the first array layer is read back, which is all the checks look at
    const auto texel_count = usize(extent.width) * extent.height * extent.depth;
    const auto byte_count = texel_count * (is_16_bit ? 8 : 4);
    const auto readback = render_context.persistent->allocate_buffer(
      {.size = byte_count, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .location = vir::MemoryLocation::GpuToCpu}
    );
    EXPECT_TRUE(readback);

    auto module = vir::Module{};
    auto [baked, bind] = record(module, module.import_attachment(attachment, vir::Access::None));
    auto downloaded = module.copy_image_to_buffer_region(
      baked,
      module.import_buffer(*readback, vir::Access::None),
      {.buffer_offset = 0, .image_extent = extent, .mip_level = 0, .base_layer = 0, .layer_count = 1}
    );
    module.export_to(downloaded, vir::Access::HostRead);

    auto program = render_context.compile(std::move(module));
    EXPECT_TRUE(program);
    bind(*program);
    EXPECT_TRUE(render_context.execute_blocking(*program));
    EXPECT_TRUE(render_context.persistent->invalidate_buffer(*readback));

    auto result = Texels{.width = extent.width, .height = extent.height, .depth = extent.depth};
    if (is_16_bit) {
      const auto* halves = reinterpret_cast<const u16*>(readback->mapped);
      result.rgba.resize(texel_count * 4);
      for (usize index = 0; index < result.rgba.size(); index++) {
        result.rgba[index] = static_cast<u8>((halves[index] * 255_u32 + 32767_u32) / 65535_u32);
      }
    } else {
      result.rgba.assign(
        static_cast<const u8*>(readback->mapped),
        static_cast<const u8*>(readback->mapped) + byte_count
      );
    }

    render_context.persistent->deallocate_buffer(*readback);
    render_context.destroy_image_view(*view_id);
    render_context.destroy_image(*image_id);
    render_context.seal_retirements({});
    render_context.collect_retired();

    return result;
  }

  auto bake_shape(this CloudsGPU& self) -> Texels {
    auto& render_context = *self.render;
    return self.bake(
      {SHAPE_SIZE, SHAPE_SIZE, SHAPE_SIZE},
      true,
      [&](vir::Module& module, vir::ValueID target) -> std::pair<vir::ValueID, std::function<void(vir::Program&)>> {
        const auto is_dirty = module.declare_bool_var("cloud shape noise dirty", false);
        const auto baked = RendererInstance::bake_cloud_shape_noise(module, render_context, target, is_dirty);
        return {baked, [is_dirty](vir::Program& program) { program.set(is_dirty, true); }};
      },
      1,
      vir::Format::RGBA8Unorm,
      CloudContext::SHAPE_NOISE_LEVEL_COUNT
    );
  }

  auto bake_weather(this CloudsGPU& self, const GPU::CloudLayer& layer) -> Texels {
    auto& render_context = *self.render;
    auto params = GPU::Clouds{};
    params.layer_count = 1;
    params.layers[0] = layer;
    return self.bake(
      {WEATHER_SIZE, WEATHER_SIZE, 1},
      false,
      [&](vir::Module& module, vir::ValueID target) -> std::pair<vir::ValueID, std::function<void(vir::Program&)>> {
        const auto is_dirty = module.declare_bool_var("cloud weather dirty", false);
        const auto params_var = module.declare_buffer_var("clouds", vir::Access::None);
        const auto [baked, params_out] = RendererInstance::bake_cloud_weather(
          module,
          render_context,
          target,
          is_dirty,
          params_var
        );
        return {baked, [&render_context, is_dirty, params_var, params](vir::Program& program) {
                  program.set(is_dirty, true);
                  const auto staged = render_context.upload_frame_buffer(
                    {reinterpret_cast<const u8*>(&params), sizeof(params)},
                    "clouds"
                  );
                  EXPECT_TRUE(staged);
                  program.set(params_var, *staged);
                }};
      },
      GPU::CLOUD_LAYER_COUNT,
      vir::Format::RGBA16Unorm,
      CloudContext::WEATHER_LEVEL_COUNT
    );
  }

  auto bake_weather(this CloudsGPU& self, u32 seed) -> Texels { return self.bake_weather(cumulus_layer(seed)); }

  auto bake_detail(this CloudsGPU& self) -> Texels {
    auto& render_context = *self.render;
    return self.bake(
      {DETAIL_SIZE, DETAIL_SIZE, DETAIL_SIZE},
      true,
      [&](vir::Module& module, vir::ValueID target) -> std::pair<vir::ValueID, std::function<void(vir::Program&)>> {
        const auto is_dirty = module.declare_bool_var("cloud shape noise dirty", false);
        const auto baked = RendererInstance::bake_cloud_detail_noise(module, render_context, target, is_dirty);
        return {baked, [is_dirty](vir::Program& program) { program.set(is_dirty, true); }};
      }
    );
  }

  auto bake_curl(this CloudsGPU& self) -> Texels {
    auto& render_context = *self.render;
    return self.bake(
      {CURL_SIZE, CURL_SIZE, 1},
      false,
      [&](vir::Module& module, vir::ValueID target) -> std::pair<vir::ValueID, std::function<void(vir::Program&)>> {
        const auto is_dirty = module.declare_bool_var("cloud shape noise dirty", false);
        const auto baked = RendererInstance::bake_cloud_curl_noise(module, render_context, target, is_dirty);
        return {baked, [is_dirty](vir::Program& program) { program.set(is_dirty, true); }};
      }
    );
  }

  struct TestImage {
    ImageID image = {};
    ImageViewID view = {};
    vir::ImageAttachment attachment = {};
  };

  auto make_image(
    this CloudsGPU& self,
    vir::Extent3D extent,
    vir::Format format,
    vir::ImageType image_type,
    vir::ImageViewType view_type,
    u32 layer_count = 1,
    vir::ImageCreateFlags flags = vir::ImageCreateFlags::None,
    u32 level_count = 1
  ) -> TestImage {
    auto& render_context = *self.render;
    constexpr auto usage = vir::ImageUsageFlags::Sampled | vir::ImageUsageFlags::Storage |
                           vir::ImageUsageFlags::TransferSrc | vir::ImageUsageFlags::TransferDst;
    auto result = TestImage{};
    const auto image_id = render_context.allocate_image({
      .extent = extent,
      .format = format,
      .usage = usage,
      .image_type = image_type,
      .view_type = view_type,
      .flags = flags,
      .mip_levels = level_count,
      .array_layers = layer_count,
      .name = "test cloud input",
    });
    EXPECT_TRUE(image_id);
    result.image = *image_id;
    const auto image = render_context.image(*image_id);
    const auto view_id = render_context.allocate_image_view({
      .image = image.handle,
      .format = format,
      .view_type = view_type,
      .range = image.subresource_range(),
      .usage = usage,
      .name = "test cloud input view",
    });
    EXPECT_TRUE(view_id);
    result.view = *view_id;
    result.attachment = vir::ImageAttachment::from_image(image, VK_IMAGE_LAYOUT_UNDEFINED);
    result.attachment.image_view = render_context.image_view(*view_id).handle;
    result.attachment.view_type = view_type;
    result.attachment.subresource_range = image.subresource_range();
    return result;
  }

  auto destroy_image(this CloudsGPU& self, const TestImage& image) -> void {
    self.render->destroy_image_view(image.view);
    self.render->destroy_image(image.image);
  }

  struct Rig {
    glm::uvec2 size = {};
    glm::uvec2 reference_size = {};
    TestImage final_image = {};
    TestImage depth_image = {};
    TestImage cube_image = {};
    TestImage lut_image = {};
    TestImage view_lut_image = {};
    TestImage shape_image = {};
    TestImage detail_image = {};
    TestImage curl_image = {};
    TestImage weather_image = {};
    TestImage reference_radiance_image = {};
    TestImage reference_distance_image = {};
    GPU::Camera camera = {};
    GPU::Atmosphere atmosphere = {};
    GPU::Clouds params = {};

    CloudContext context = {};
    vir::ValueID is_shape_dirty = vir::ValueID::Invalid;
    vir::ValueID is_weather_dirty = vir::ValueID::Invalid;
    vir::ValueID camera_var = vir::ValueID::Invalid;
    vir::ValueID atmosphere_var = vir::ValueID::Invalid;
    vir::ValueID params_var = vir::ValueID::Invalid;
    vir::ValueID reference_radiance = vir::ValueID::Invalid;
    vir::ValueID reference_distance = vir::ValueID::Invalid;
    vir::ValueID reference_push = vir::ValueID::Invalid;
  };

  auto make_rig(this CloudsGPU& self, const ViewSetup& setup, glm::uvec2 size, glm::uvec2 reference_size) -> Rig {
    auto rig = Rig{.size = size, .reference_size = reference_size};
    const auto image_2d = [&](vir::Extent3D extent, vir::Format format) -> TestImage {
      return self.make_image(extent, format, vir::ImageType::e2D, vir::ImageViewType::e2D);
    };
    rig.final_image = image_2d({size.x, size.y, 1}, vir::Format::RGBA16Sfloat);
    rig.depth_image = image_2d({size.x, size.y, 1}, vir::Format::R32Sfloat);
    rig.cube_image = self.make_image(
      {32, 32, 1},
      vir::Format::RGBA16Sfloat,
      vir::ImageType::e2D,
      vir::ImageViewType::Cube,
      6,
      vir::ImageCreateFlags::CubeCompatible
    );
    rig.lut_image = image_2d({256, 64, 1}, vir::Format::RGBA16Sfloat);
    rig.view_lut_image = image_2d({64, 64, 1}, vir::Format::RGBA16Sfloat);
    rig.shape_image = self.make_image(
      {SHAPE_SIZE, SHAPE_SIZE, SHAPE_SIZE},
      vir::Format::RGBA8Unorm,
      vir::ImageType::e3D,
      vir::ImageViewType::e3D,
      1,
      vir::ImageCreateFlags::None,
      CloudContext::SHAPE_NOISE_LEVEL_COUNT
    );
    rig.detail_image = self.make_image(
      {DETAIL_SIZE, DETAIL_SIZE, DETAIL_SIZE},
      vir::Format::RGBA8Unorm,
      vir::ImageType::e3D,
      vir::ImageViewType::e3D
    );
    rig.curl_image = image_2d({CURL_SIZE, CURL_SIZE, 1}, vir::Format::RGBA8Unorm);
    rig.weather_image = self.make_image(
      {WEATHER_SIZE, WEATHER_SIZE, 1},
      vir::Format::RGBA16Unorm,
      vir::ImageType::e2D,
      vir::ImageViewType::e2DArray,
      GPU::CLOUD_LAYER_COUNT,
      vir::ImageCreateFlags::None,
      CloudContext::WEATHER_LEVEL_COUNT
    );
    rig.reference_radiance_image = image_2d({reference_size.x, reference_size.y, 1}, vir::Format::RGBA32Sfloat);
    rig.reference_distance_image = image_2d({reference_size.x, reference_size.y, 1}, vir::Format::RG32Sfloat);

    const auto camera_position = setup.position;
    const auto forward = glm::normalize(setup.forward);
    const auto aspect = static_cast<f32>(size.x) / static_cast<f32>(size.y);
    auto projection = glm::perspective(glm::radians(setup.fov_degrees), aspect, 1000.0f, 0.1f);
    projection[1][1] *= -1.0f;
    const auto view = glm::lookAt(camera_position, camera_position + forward, glm::vec3(0.0f, 1.0f, 0.0f));
    rig.camera = GPU::Camera{
      .position = glm::vec4(camera_position, 0.0f),
      .projection = projection,
      .inv_projection = glm::inverse(projection),
      .view = view,
      .inv_view = glm::inverse(view),
      .projection_view = projection * view,
      .inv_projection_view = glm::inverse(projection * view),
      .resolution = {size.x, size.y},
    };

    rig.atmosphere = setup.atmosphere;
    rig.params = setup.params;
    const auto sun_elevation = glm::radians(setup.sun_elevation_degrees);
    const auto sun_azimuth = glm::radians(setup.sun_azimuth_degrees);
    const auto heading = glm::normalize(glm::vec2(forward.x, forward.z));
    const auto sun_heading = glm::vec2(
      heading.x * std::cos(sun_azimuth) - heading.y * std::sin(sun_azimuth),
      heading.x * std::sin(sun_azimuth) + heading.y * std::cos(sun_azimuth)
    );
    rig.params.sun_direction = glm::vec3(
      std::cos(sun_elevation) * sun_heading.x,
      std::sin(sun_elevation),
      std::cos(sun_elevation) * sun_heading.y
    );
    rig.params.sun_intensity = setup.sun_intensity;
    return rig;
  }

  auto destroy_rig(this CloudsGPU& self, const Rig& rig) -> void {
    for (const auto& image :
         {rig.final_image,
          rig.depth_image,
          rig.cube_image,
          rig.lut_image,
          rig.view_lut_image,
          rig.shape_image,
          rig.detail_image,
          rig.curl_image,
          rig.weather_image,
          rig.reference_radiance_image,
          rig.reference_distance_image}) {
      self.destroy_image(image);
    }

    self.render->seal_retirements({});
    self.render->collect_retired();
  }

  auto record_rig(this CloudsGPU& self, vir::Module& module, Rig& rig, const ViewSetup& setup) -> void {
    auto& render_context = *self.render;
    const auto width = rig.size.x;
    const auto height = rig.size.y;
    const auto black = vir::ClearValue::rgba_f32(0.0f, 0.0f, 0.0f, 1.0f);
    const auto sky = vir::ClearValue::rgba_f32(setup.sky_radiance.x, setup.sky_radiance.y, setup.sky_radiance.z, 1.0f);
    auto& context = rig.context;
    context = CloudContext{};
    context.final_attachment = module.clear(
      module.import_attachment(rig.final_image.attachment, vir::Access::None),
      setup.has_sky_background ? sky : black
    );
    context.depth_attachment = module.clear(
      module.import_attachment(rig.depth_image.attachment, vir::Access::None),
      black
    );
    context.velocity_attachment = module.clear(
      module.transient_image({.extent = {width, height, 1}, .format = vir::Format::RG16Sfloat, .name = "velocity"}),
      black
    );
    context.sky_cubemap_attachment = module.clear(
      module.import_attachment(rig.cube_image.attachment, vir::Access::None),
      sky
    );
    context.sky_view_lut_attachment = module.clear(
      module.import_attachment(rig.view_lut_image.attachment, vir::Access::None),
      sky
    );
    context.sky_transmittance_lut_attachment = module.clear(
      module.import_attachment(rig.lut_image.attachment, vir::Access::None),
      vir::ClearValue::rgba_f32(1.0f, 1.0f, 1.0f, 1.0f)
    );
    context.sky_multiscatter_lut_attachment = module.clear(
      module.transient_image({.extent = {32, 32, 1}, .format = vir::Format::RGBA16Sfloat, .name = "multiscatter"}),
      vir::ClearValue::rgba_f32(0.0f, 0.0f, 0.0f, 0.0f)
    );

    rig.is_shape_dirty = module.declare_bool_var("cloud shape noise dirty", false);
    rig.is_weather_dirty = module.declare_bool_var("cloud weather dirty", false);
    rig.params_var = module.declare_buffer_var("clouds", vir::Access::None);
    context.params_buffer = rig.params_var;
    context.shape_noise_attachment = RendererInstance::bake_cloud_shape_noise(
      module,
      render_context,
      module.import_attachment(rig.shape_image.attachment, vir::Access::None),
      rig.is_shape_dirty
    );
    context.detail_noise_attachment = RendererInstance::bake_cloud_detail_noise(
      module,
      render_context,
      module.import_attachment(rig.detail_image.attachment, vir::Access::None),
      rig.is_shape_dirty
    );
    context.curl_noise_attachment = RendererInstance::bake_cloud_curl_noise(
      module,
      render_context,
      module.import_attachment(rig.curl_image.attachment, vir::Access::None),
      rig.is_shape_dirty
    );
    std::tie(context.weather_attachment, context.params_buffer) = std::tuple_cat(
      RendererInstance::bake_cloud_weather(
        module,
        render_context,
        module.import_attachment(rig.weather_image.attachment, vir::Access::None),
        rig.is_weather_dirty,
        context.params_buffer
      )
    );

    rig.camera_var = module.declare_buffer_var("camera", vir::Access::None);
    rig.atmosphere_var = module.declare_buffer_var("atmosphere", vir::Access::None);
    context.camera_buffer = rig.camera_var;
    context.atmosphere_buffer = rig.atmosphere_var;

    rig.reference_push = module.declare_bytes_var("cloud reference push", sizeof(u32));
    rig.reference_radiance = module.declare_image_var(
      "cloud reference radiance",
      vir::Format::RGBA32Sfloat,
      vir::Access::ComputeSampled
    );
    rig.reference_distance = module.declare_image_var(
      "cloud reference distance",
      vir::Format::RG32Sfloat,
      vir::Access::ComputeSampled
    );
    context.reference_push = rig.reference_push;
    context.reference_radiance_attachment = rig.reference_radiance;
    context.reference_distance_attachment = rig.reference_distance;
  }

  auto bind_rig(
    this CloudsGPU& self,
    vir::Program& program,
    const Rig& rig,
    const ViewSetup& setup,
    u32 sample_index,
    bool is_baking = true
  ) -> void {
    auto& render_context = *self.render;
    program.set(rig.is_shape_dirty, is_baking);
    program.set(rig.is_weather_dirty, is_baking);
    program.set_bytes(rig.reference_push, PushConstants(sample_index));
    program.set(rig.reference_radiance, rig.reference_radiance_image.attachment);
    program.set(rig.reference_distance, rig.reference_distance_image.attachment);
    const auto stage = [&](vir::ValueID variable, const auto& value, std::string_view name) -> void {
      const auto staged = render_context.upload_frame_buffer(
        {reinterpret_cast<const u8*>(&value), sizeof(value)},
        name
      );
      EXPECT_TRUE(staged);
      program.set(variable, *staged);
    };
    stage(rig.camera_var, rig.camera, "camera");
    stage(rig.atmosphere_var, rig.atmosphere, "atmosphere");
    stage(rig.params_var, rig.params, "clouds");
  }

  struct Composite {
    std::vector<f32> rgba = {};
    std::vector<f32> radiance = {};
    std::vector<f32> distance = {};
  };

  // the real clouds_apply pass over synthetic inputs, plus the reference accumulation when asked for
  auto composite(
    this CloudsGPU& self,
    Rig& rig,
    GPU::DebugView debug_view,
    const ViewSetup& setup,
    bool is_reading_reference,
    u32 last_sample_index = 0
  ) -> Composite {
    auto& render_context = *self.render;
    const auto width = rig.size.x;
    const auto height = rig.size.y;
    const auto reference_texels = usize(rig.reference_size.x) * rig.reference_size.y;
    const auto final_bytes = usize(width) * height * 4 * sizeof(u16);
    const auto radiance_bytes = reference_texels * 4 * sizeof(f32);
    const auto distance_bytes = reference_texels * 2 * sizeof(f32);
    const auto readback = render_context.persistent->allocate_buffer(
      {.size = final_bytes + radiance_bytes + distance_bytes,
       .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
       .location = vir::MemoryLocation::GpuToCpu}
    );
    EXPECT_TRUE(readback);

    auto module = vir::Module{};
    self.record_rig(module, rig, setup);
    auto& context = rig.context;
    std::tie(
      context.shadow_volume_attachment,
      context.near_shadow_volume_attachment
    ) = RendererInstance::bake_cloud_shadow_volume(module, render_context, context);
    RendererInstance::apply_clouds(module, render_context, context, debug_view);

    const auto readback_buffer = module.import_buffer(*readback, vir::Access::None);
    auto downloaded = module.copy_image_to_buffer_region(
      context.final_attachment,
      readback_buffer,
      {.buffer_offset = 0, .image_extent = {width, height, 1}, .mip_level = 0}
    );
    if (is_reading_reference) {
      downloaded = module.copy_image_to_buffer_region(
        context.reference_radiance_attachment,
        downloaded,
        {.buffer_offset = final_bytes, .image_extent = {rig.reference_size.x, rig.reference_size.y, 1}, .mip_level = 0}
      );
      downloaded = module.copy_image_to_buffer_region(
        context.reference_distance_attachment,
        downloaded,
        {.buffer_offset = final_bytes + radiance_bytes,
         .image_extent = {rig.reference_size.x, rig.reference_size.y, 1},
         .mip_level = 0}
      );
    }
    module.export_to(downloaded, vir::Access::HostRead);

    auto program = render_context.compile(std::move(module));
    EXPECT_TRUE(program);
    self.bind_rig(*program, rig, setup, last_sample_index);
    EXPECT_TRUE(render_context.execute_blocking(*program));
    EXPECT_TRUE(render_context.persistent->invalidate_buffer(*readback));

    auto result = Composite{};
    result.rgba.resize(usize(width) * height * 4);
    const auto* bytes = static_cast<const u8*>(readback->mapped);
    const auto* halves = reinterpret_cast<const u16*>(bytes);
    for (usize index = 0; index < result.rgba.size(); index++) {
      result.rgba[index] = half_to_float(halves[index]);
    }

    if (is_reading_reference) {
      result.radiance.resize(reference_texels * 4);
      result.distance.resize(reference_texels * 2);
      std::memcpy(result.radiance.data(), bytes + final_bytes, radiance_bytes);
      std::memcpy(result.distance.data(), bytes + final_bytes + radiance_bytes, distance_bytes);
    }

    render_context.persistent->deallocate_buffer(*readback);
    render_context.seal_retirements({});
    render_context.collect_retired();
    return result;
  }

  // one compiled program run once per variant, so a parameter sweep pays for the noise bakes only once
  auto render_variants(
    this CloudsGPU& self,
    const ViewSetup& setup,
    glm::uvec2 render_size,
    u32 variant_count,
    const std::function<void(GPU::Clouds&, u32)>& configure,
    const std::function<void(u32, std::span<const f32>)>& consume,
    std::span<f64> execute_milliseconds = {}
  ) -> void {
    auto& render_context = *self.render;
    auto rig = self.make_rig(setup, render_size, {4_u32, 4_u32});
    const auto pixel_count = usize(render_size.x) * render_size.y * 4;
    const auto readback = render_context.persistent->allocate_buffer(
      {.size = pixel_count * sizeof(u16),
       .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
       .location = vir::MemoryLocation::GpuToCpu}
    );
    EXPECT_TRUE(readback);

    auto module = vir::Module{};
    self.record_rig(module, rig, setup);
    auto& context = rig.context;
    std::tie(
      context.shadow_volume_attachment,
      context.near_shadow_volume_attachment
    ) = RendererInstance::bake_cloud_shadow_volume(module, render_context, context);
    RendererInstance::apply_clouds(module, render_context, context, GPU::DebugView::None);
    const auto readback_buffer = module.import_buffer(*readback, vir::Access::None);
    const auto downloaded = module.copy_image_to_buffer_region(
      context.final_attachment,
      readback_buffer,
      {.buffer_offset = 0, .image_extent = {render_size.x, render_size.y, 1}, .mip_level = 0}
    );
    module.export_to(downloaded, vir::Access::HostRead);

    auto program = render_context.compile(std::move(module));
    EXPECT_TRUE(program);

    const auto base_params = rig.params;
    auto pixels = std::vector<f32>(pixel_count);
    for (u32 variant = 0; variant < variant_count; variant++) {
      rig.params = base_params;
      configure(rig.params, variant);
      self.bind_rig(*program, rig, setup, 0, variant == 0);
      const auto start = std::chrono::steady_clock::now();
      EXPECT_TRUE(render_context.execute_blocking(*program));
      if (variant < execute_milliseconds.size()) {
        execute_milliseconds[variant] = std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - start)
                                          .count();
      }

      EXPECT_TRUE(render_context.persistent->invalidate_buffer(*readback));
      const auto* halves = reinterpret_cast<const u16*>(readback->mapped);
      for (usize index = 0; index < pixel_count; index++) {
        pixels[index] = half_to_float(halves[index]);
      }

      consume(variant, pixels);
    }

    program = std::unexpected(VK_ERROR_UNKNOWN);
    render_context.persistent->deallocate_buffer(*readback);
    self.destroy_rig(rig);
  }

  auto render_view(
    this CloudsGPU& self, GPU::DebugView debug_view, const ViewSetup& setup, glm::uvec2 render_size = {640_u32, 360_u32}
  ) -> std::vector<f32> {
    auto rig = self.make_rig(setup, render_size, {4_u32, 4_u32});
    auto result = self.composite(rig, debug_view, setup, false);
    self.destroy_rig(rig);
    return std::move(result.rgba);
  }

  // the real-time sun transmittance against a fine march at random points inside the first layer's clouds,
  // (real-time, exact, distance km, found)
  auto probe_sun_transmittance(this CloudsGPU& self, const ViewSetup& setup, f32 min_km, f32 max_km)
    -> std::vector<glm::vec4> {
    auto& render_context = *self.render;
    constexpr auto size = 128_u32;
    auto rig = self.make_rig(setup, {64_u32, 64_u32}, {4_u32, 4_u32});
    const auto output = self.make_image(
      {size, size, 1},
      vir::Format::RGBA32Sfloat,
      vir::ImageType::e2D,
      vir::ImageViewType::e2D
    );
    const auto byte_count = usize(size) * size * sizeof(glm::vec4);
    const auto readback = render_context.persistent->allocate_buffer(
      {.size = byte_count, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .location = vir::MemoryLocation::GpuToCpu}
    );
    EXPECT_TRUE(readback);

    auto module = vir::Module{};
    self.record_rig(module, rig, setup);
    auto& context = rig.context;
    std::tie(
      context.shadow_volume_attachment,
      context.near_shadow_volume_attachment
    ) = RendererInstance::bake_cloud_shadow_volume(module, render_context, context);
    auto probe = module.import_attachment(output.attachment, vir::Access::None);
    std::tie(
      probe,
      context.camera_buffer,
      context.atmosphere_buffer,
      context.params_buffer,
      context.weather_attachment,
      context.shape_noise_attachment,
      context.detail_noise_attachment,
      context.curl_noise_attachment,
      context.shadow_volume_attachment,
      context.near_shadow_volume_attachment
    ) = std::tuple_cat( //
      module
        .begin_compute(
          {{probe, vir::Access::ComputeWrite},
           {context.camera_buffer, vir::Access::ComputeUniformRead},
           {context.atmosphere_buffer, vir::Access::ComputeUniformRead},
           {context.params_buffer, vir::Access::ComputeUniformRead},
           {context.weather_attachment, vir::Access::ComputeSampled},
           {context.shape_noise_attachment, vir::Access::ComputeSampled},
           {context.detail_noise_attachment, vir::Access::ComputeSampled},
           {context.curl_noise_attachment, vir::Access::ComputeSampled},
           {context.shadow_volume_attachment, vir::Access::ComputeSampled},
           {context.near_shadow_volume_attachment, vir::Access::ComputeSampled}}
        )
        .with_name("cloud sun probe")
        .bind_compute_pipeline(render_context.pipeline("cloud_sun_probe"))
        .bind_sampler(0, 0, render_context.cached_sampler_handle(LinearSamplerRepeated))
        .bind_sampler(0, 1, render_context.cached_sampler_handle(LinearSamplerClamped))
        .bind_buffer(0, 2, context.camera_buffer)
        .bind_buffer(0, 3, context.atmosphere_buffer)
        .bind_buffer(0, 4, context.params_buffer)
        .bind_image(0, 5, context.weather_attachment)
        .bind_image(0, 6, context.shape_noise_attachment)
        .bind_image(0, 7, context.detail_noise_attachment)
        .bind_image(0, 8, context.curl_noise_attachment)
        .bind_image(0, 9, context.shadow_volume_attachment)
        .bind_image(0, 10, probe)
        .bind_image(0, 11, context.near_shadow_volume_attachment)
        .push_constants(PushConstants(1_u32, min_km, max_km))
        .dispatch_invocations(size, size, 1)
        .end_compute()
    );
    const auto downloaded = module.copy_image_to_buffer_region(
      probe,
      module.import_buffer(*readback, vir::Access::None),
      {.buffer_offset = 0, .image_extent = {size, size, 1}, .mip_level = 0}
    );
    module.export_to(downloaded, vir::Access::HostRead);

    auto program = render_context.compile(std::move(module));
    EXPECT_TRUE(program);
    self.bind_rig(*program, rig, setup, 0);
    EXPECT_TRUE(render_context.execute_blocking(*program));
    EXPECT_TRUE(render_context.persistent->invalidate_buffer(*readback));

    auto result = std::vector<glm::vec4>(usize(size) * size);
    std::memcpy(result.data(), readback->mapped, byte_count);
    program = std::unexpected(VK_ERROR_UNKNOWN);
    render_context.persistent->deallocate_buffer(*readback);
    self.destroy_image(output);
    self.destroy_rig(rig);
    return result;
  }

  // density with and without detail at random points inside the first layer, (detailed, bound, h01, 1)
  auto probe_density(this CloudsGPU& self, const ViewSetup& setup, u32 salt) -> std::vector<glm::vec4> {
    auto& render_context = *self.render;
    constexpr auto size = 256_u32;
    auto rig = self.make_rig(setup, {64_u32, 64_u32}, {4_u32, 4_u32});
    const auto output = self.make_image(
      {size, size, 1},
      vir::Format::RGBA32Sfloat,
      vir::ImageType::e2D,
      vir::ImageViewType::e2D
    );
    const auto byte_count = usize(size) * size * sizeof(glm::vec4);
    const auto readback = render_context.persistent->allocate_buffer(
      {.size = byte_count, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .location = vir::MemoryLocation::GpuToCpu}
    );
    EXPECT_TRUE(readback);

    auto module = vir::Module{};
    self.record_rig(module, rig, setup);
    auto& context = rig.context;
    auto probe = module.import_attachment(output.attachment, vir::Access::None);
    std::tie(
      probe,
      context.weather_attachment,
      context.shape_noise_attachment,
      context.detail_noise_attachment,
      context.curl_noise_attachment,
      context.params_buffer
    ) = std::tuple_cat( //
      module
        .begin_compute(
          {{probe, vir::Access::ComputeWrite},
           {context.weather_attachment, vir::Access::ComputeSampled},
           {context.shape_noise_attachment, vir::Access::ComputeSampled},
           {context.detail_noise_attachment, vir::Access::ComputeSampled},
           {context.curl_noise_attachment, vir::Access::ComputeSampled},
           {context.params_buffer, vir::Access::ComputeUniformRead}}
        )
        .with_name("cloud density probe")
        .bind_compute_pipeline(render_context.pipeline("cloud_density_probe"))
        .bind_sampler(0, 0, render_context.cached_sampler_handle(LinearSamplerRepeated))
        .bind_buffer(0, 1, context.params_buffer)
        .bind_image(0, 2, context.weather_attachment)
        .bind_image(0, 3, context.shape_noise_attachment)
        .bind_image(0, 4, context.detail_noise_attachment)
        .bind_image(0, 5, context.curl_noise_attachment)
        .bind_image(0, 6, probe)
        .push_constants(PushConstants(salt))
        .dispatch_invocations(size, size, 1)
        .end_compute()
    );
    const auto downloaded = module.copy_image_to_buffer_region(
      probe,
      module.import_buffer(*readback, vir::Access::None),
      {.buffer_offset = 0, .image_extent = {size, size, 1}, .mip_level = 0}
    );
    module.export_to(downloaded, vir::Access::HostRead);

    auto program = render_context.compile(std::move(module));
    EXPECT_TRUE(program);
    self.bind_rig(*program, rig, setup, 0);
    EXPECT_TRUE(render_context.execute_blocking(*program));
    EXPECT_TRUE(render_context.persistent->invalidate_buffer(*readback));

    auto result = std::vector<glm::vec4>(usize(size) * size);
    std::memcpy(result.data(), readback->mapped, byte_count);
    program = std::unexpected(VK_ERROR_UNKNOWN);
    render_context.persistent->deallocate_buffer(*readback);
    self.destroy_image(output);
    self.destroy_rig(rig);
    return result;
  }

  // training records for the neural multiple scattering, a batch of records per dispatch with one thread per path.
  // every record is CLOUD_MS_RECORD_FLOATS floats with its targets averaged over the paths, rays that saw no cloud are
  // dropped
  struct MsCapture {
    std::vector<f32> records = {};
    usize truncated_paths = 0;
    bool is_failed = false;
  };

  auto capture_ms_records(
    this CloudsGPU& self, const ViewSetup& setup, u32 group_id, u32 record_count, u32 path_count, u32 batch_size
  ) -> MsCapture {
    auto& render_context = *self.render;
    auto rig = self.make_rig(setup, {64_u32, 64_u32}, {4_u32, 4_u32});
    const auto feature_floats = CLOUD_MS_FEATURE_COUNT + 1_u32;
    const auto path_floats = CLOUD_MS_TARGET_COUNT + 1_u32;
    const auto batch_bytes = usize(batch_size) * (feature_floats + path_count * path_floats) * sizeof(f32);
    const auto records = render_context.persistent->allocate_buffer(
      {.size = batch_bytes,
       .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
       .location = vir::MemoryLocation::GpuToCpu}
    );
    EXPECT_TRUE(records);

    auto module = vir::Module{};
    self.record_rig(module, rig, setup);
    auto& context = rig.context;
    std::tie(
      context.shadow_volume_attachment,
      context.near_shadow_volume_attachment
    ) = RendererInstance::bake_cloud_shadow_volume(module, render_context, context);
    const auto push = module.declare_bytes_var("cloud ms capture push", 5 * sizeof(u32));
    auto record_buffer = module.import_buffer(*records, vir::Access::None);
    std::tie(
      record_buffer,
      context.camera_buffer,
      context.params_buffer,
      context.atmosphere_buffer,
      context.weather_attachment,
      context.shape_noise_attachment,
      context.detail_noise_attachment,
      context.curl_noise_attachment,
      context.sky_transmittance_lut_attachment,
      context.sky_view_lut_attachment,
      context.shadow_volume_attachment,
      context.near_shadow_volume_attachment
    ) = std::tuple_cat( //
      module
        .begin_compute(
          {{record_buffer, vir::Access::ComputeWrite},
           {context.camera_buffer, vir::Access::ComputeUniformRead},
           {context.params_buffer, vir::Access::ComputeUniformRead},
           {context.atmosphere_buffer, vir::Access::ComputeRead},
           {context.weather_attachment, vir::Access::ComputeSampled},
           {context.shape_noise_attachment, vir::Access::ComputeSampled},
           {context.detail_noise_attachment, vir::Access::ComputeSampled},
           {context.curl_noise_attachment, vir::Access::ComputeSampled},
           {context.sky_transmittance_lut_attachment, vir::Access::ComputeSampled},
           {context.sky_view_lut_attachment, vir::Access::ComputeSampled},
           {context.shadow_volume_attachment, vir::Access::ComputeSampled},
           {context.near_shadow_volume_attachment, vir::Access::ComputeSampled}}
        )
        .with_name("cloud ms capture")
        .bind_compute_pipeline(render_context.pipeline("cloud_ms_capture"))
        .bind_sampler(0, 0, render_context.cached_sampler_handle(LinearSamplerRepeated))
        .bind_sampler(0, 1, render_context.cached_sampler_handle(LinearSamplerClamped))
        .bind_buffer(0, 2, context.camera_buffer)
        .bind_buffer(0, 3, context.params_buffer)
        .bind_image(0, 4, context.weather_attachment)
        .bind_image(0, 5, context.shape_noise_attachment)
        .bind_image(0, 6, context.detail_noise_attachment)
        .bind_image(0, 7, context.curl_noise_attachment)
        .bind_image(0, 8, context.sky_transmittance_lut_attachment)
        .bind_image(0, 9, context.sky_view_lut_attachment)
        .bind_image(0, 10, context.shadow_volume_attachment)
        .bind_buffer(0, 11, record_buffer)
        .bind_image(0, 12, context.near_shadow_volume_attachment)
        .push_constant_address(0, context.atmosphere_buffer)
        .push_constants_from_at(8, push)
        .dispatch_invocations(batch_size * path_count, 1, 1)
        .end_compute()
    );
    module.export_to(record_buffer, vir::Access::HostRead);

    auto program = render_context.compile(std::move(module));
    EXPECT_TRUE(program);

    auto result = MsCapture{};
    result.records.reserve(usize(record_count) * CLOUD_MS_RECORD_FLOATS);
    for (u32 offset = 0; offset < record_count; offset += batch_size) {
      const auto count = std::min(batch_size, record_count - offset);
      self.bind_rig(*program, rig, setup, 0, offset == 0);
      program->set_bytes(push, PushConstants(offset, count, group_id, path_count, group_id * 0x9E3779B9_u32));
      const auto executed = render_context.execute_blocking(*program);
      EXPECT_TRUE(executed) << "capture failed with " << static_cast<i32>(executed.error());
      if (!executed) {
        result.is_failed = true;
        break;
      }

      EXPECT_TRUE(render_context.persistent->invalidate_buffer(*records));
      const auto* values = reinterpret_cast<const f32*>(records->mapped);
      const auto* path_targets = values + usize(count) * feature_floats;
      for (u32 index = 0; index < count; index++) {
        const auto* features = values + usize(index) * feature_floats;
        const auto group = features[CLOUD_MS_FEATURE_COUNT];
        if (group < 0.0f) {
          continue;
        }

        auto targets = std::array<f64, CLOUD_MS_TARGET_COUNT>{};
        for (u32 path = 0; path < path_count; path++) {
          const auto* path_values = path_targets + (usize(index) * path_count + path) * path_floats;
          for (u32 target = 0; target < CLOUD_MS_TARGET_COUNT; target++) {
            targets[target] += path_values[target];
          }

          result.truncated_paths += path_values[CLOUD_MS_TARGET_COUNT] > 0.5f ? 1 : 0;
        }

        result.records.insert(result.records.end(), features, features + CLOUD_MS_FEATURE_COUNT);
        for (const auto sum : targets) {
          result.records.push_back(static_cast<f32>(sum / static_cast<f64>(path_count)));
        }

        result.records.push_back(group);
      }
    }

    program = std::unexpected(VK_ERROR_UNKNOWN);
    render_context.persistent->deallocate_buffer(*records);
    self.destroy_rig(rig);
    return result;
  }

  struct Reference {
    std::vector<f32> rgba = {};
    glm::uvec2 size = {};
    std::vector<glm::vec3> radiance = {};
    std::vector<f32> transmittance = {};
    std::vector<f32> distance = {};
    f64 milliseconds_per_sample = 0.0;
  };

  auto render_reference(this CloudsGPU& self, const ViewSetup& setup, u32 spp, glm::uvec2 render_size) -> Reference {
    auto& render_context = *self.render;
    const auto reference_size = glm::uvec2((render_size.x + 3_u32) / 4_u32, (render_size.y + 3_u32) / 4_u32);
    auto rig = self.make_rig(setup, render_size, reference_size);

    auto module = vir::Module{};
    self.record_rig(module, rig, setup);
    RendererInstance::trace_cloud_reference(module, render_context, rig.context, render_size);
    module.export_to(rig.context.reference_radiance_attachment, vir::Access::ComputeSampled);
    module.export_to(rig.context.reference_distance_attachment, vir::Access::ComputeSampled);
    auto program = render_context.compile(std::move(module));
    EXPECT_TRUE(program);

    const auto start = std::chrono::steady_clock::now();
    for (u32 sample_index = 0; sample_index < spp; sample_index++) {
      self.bind_rig(*program, rig, setup, sample_index);
      EXPECT_TRUE(render_context.execute_blocking(*program));
    }

    const auto elapsed = std::chrono::duration<f64, std::milli>(std::chrono::steady_clock::now() - start).count();
    program = std::unexpected(VK_ERROR_UNKNOWN);

    auto composited = self.composite(rig, GPU::DebugView::CloudReference, setup, true, spp - 1);
    self.destroy_rig(rig);

    auto result = Reference{.rgba = std::move(composited.rgba), .size = reference_size};
    result.milliseconds_per_sample = elapsed / std::max(spp, 1_u32);
    const auto texels = usize(reference_size.x) * reference_size.y;
    const auto inverse_spp = 1.0f / static_cast<f32>(std::max(spp, 1_u32));
    result.radiance.resize(texels);
    result.transmittance.resize(texels);
    result.distance.resize(texels);
    for (usize index = 0; index < texels; index++) {
      result.radiance[index] = glm::vec3(
                                 composited.radiance[index * 4 + 0],
                                 composited.radiance[index * 4 + 1],
                                 composited.radiance[index * 4 + 2]
                               ) *
                               inverse_spp;
      result.transmittance[index] = composited.radiance[index * 4 + 3] * inverse_spp;
      const auto count = composited.distance[index * 2 + 1];
      result.distance[index] = count > 0.0f ? composited.distance[index * 2] / count : 0.0f;
    }

    return result;
  }

  static auto reference_cache_path(const ViewSetup& setup, glm::uvec2 render_size, u32 spp)
    -> option<std::filesystem::path> {
    const auto* directory_name = std::getenv("OX_CLOUDS_REFERENCE_DIR");
    if (directory_name == nullptr || *directory_name == '\0') {
      return nullopt;
    }

    auto name = std::string(16, '0');
    std::snprintf(
      name.data(),
      name.size() + 1,
      "%016llx",
      static_cast<unsigned long long>(reference_cache_key(setup, render_size, spp))
    );
    return std::filesystem::path(directory_name) / "cache" / (name + ".bin");
  }

  static auto read_reference_cache(const std::filesystem::path& path, glm::uvec2 reference_size, usize rgba_count)
    -> option<Reference> {
    auto* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
      return nullopt;
    }

    const auto texels = usize(reference_size.x) * reference_size.y;
    auto result = Reference{.size = reference_size};
    result.rgba.resize(rgba_count);
    result.radiance.resize(texels);
    result.transmittance.resize(texels);
    result.distance.resize(texels);
    const auto is_complete = std::fread(result.rgba.data(), sizeof(f32), rgba_count, file) == rgba_count &&
                             std::fread(result.radiance.data(), sizeof(glm::vec3), texels, file) == texels &&
                             std::fread(result.transmittance.data(), sizeof(f32), texels, file) == texels &&
                             std::fread(result.distance.data(), sizeof(f32), texels, file) == texels &&
                             std::fread(&result.milliseconds_per_sample, sizeof(f64), 1, file) == 1;
    std::fclose(file);
    if (!is_complete) {
      return nullopt;
    }

    return result;
  }

  static auto write_reference_cache(const std::filesystem::path& path, const Reference& reference) -> void {
    auto error = std::error_code{};
    std::filesystem::create_directories(path.parent_path(), error);
    auto* file = std::fopen(path.c_str(), "wb");
    if (file == nullptr) {
      return;
    }

    std::fwrite(reference.rgba.data(), sizeof(f32), reference.rgba.size(), file);
    std::fwrite(reference.radiance.data(), sizeof(glm::vec3), reference.radiance.size(), file);
    std::fwrite(reference.transmittance.data(), sizeof(f32), reference.transmittance.size(), file);
    std::fwrite(reference.distance.data(), sizeof(f32), reference.distance.size(), file);
    std::fwrite(&reference.milliseconds_per_sample, sizeof(f64), 1, file);
    std::fclose(file);
  }

  auto cached_reference(this CloudsGPU& self, const ViewSetup& setup, u32 spp, glm::uvec2 render_size) -> Reference {
    const auto path = reference_cache_path(setup, render_size, spp);
    const auto reference_size = glm::uvec2((render_size.x + 3_u32) / 4_u32, (render_size.y + 3_u32) / 4_u32);
    if (path) {
      if (auto cached = read_reference_cache(*path, reference_size, usize(render_size.x) * render_size.y * 4)) {
        return std::move(*cached);
      }
    }

    auto reference = self.render_reference(setup, spp, render_size);
    if (path) {
      write_reference_cache(*path, reference);
    }

    return reference;
  }
};

static auto check_tiling(const Texels& texels, u32 channel_count, u32 axis_count, std::string_view name) -> void {
  for (u32 channel = 0; channel < channel_count; channel++) {
    for (u32 axis = 0; axis < axis_count; axis++) {
      const auto stats = seam_stats(texels, channel, axis);
      std::printf(
        "%s channel %u axis %u: seam %.5f interior %.5f ratio %.3f\n",
        std::string(name).c_str(),
        channel,
        axis,
        stats.seam,
        stats.interior,
        stats.seam / stats.interior
      );
      EXPECT_LE(stats.seam, std::max(stats.interior * 1.5f, 1.0f / 255.0f))
        << name << " channel " << channel << " axis " << axis << ": seam diff " << stats.seam << ", interior diff "
        << stats.interior;
    }
  }
}

static auto dump_directory() -> option<std::filesystem::path> {
  const auto* directory = std::getenv("OX_CLOUDS_DUMP_DIR");
  if (directory == nullptr || *directory == '\0') {
    return nullopt;
  }

  auto path = std::filesystem::path(directory);
  std::filesystem::create_directories(path);
  return path;
}

TEST_F(CloudsGPU, ShapeNoiseTiles) {
  const auto shape = bake_shape();
  check_tiling(shape, 4, 3, "shape noise");
}

TEST_F(CloudsGPU, WeatherMapTiles) {
  const auto weather = bake_weather(1);
  check_tiling(weather, 2, 2, "weather map");
}

TEST_F(CloudsGPU, ChannelsUseTheirRange) {
  const auto shape = bake_shape();
  for (u32 channel = 0; channel < 4; channel++) {
    const auto span = percentile_span(shape, channel);
    std::printf("shape channel %u span %.4f\n", channel, span);
    EXPECT_GE(span, 0.5f) << "shape noise channel " << channel << " span " << span;
  }

  const auto weather = bake_weather(1);
  const auto region_span = percentile_span(weather, 2);
  std::printf("weather region span %.4f\n", region_span);
  EXPECT_GE(region_span, 0.5f) << "weather region span " << region_span;

  // r is the height field surface, a the owning cloud's top, the tallest towers must reach well into the layer
  auto highest_surface = 0.0f;
  auto tallest = 0.0f;
  for (u32 y = 0; y < WEATHER_SIZE; y++) {
    for (u32 x = 0; x < WEATHER_SIZE; x++) {
      highest_surface = std::max(highest_surface, weather.at(x, y, 0, 0));
      tallest = std::max(tallest, weather.at(x, y, 0, 3));
    }
  }

  std::printf("height field reaches %.3f, tallest cloud top %.3f\n", highest_surface, tallest);
  EXPECT_GE(highest_surface, 0.3f);
  EXPECT_GE(tallest, 0.3f);
  EXPECT_LE(highest_surface, tallest + 1.0f / 64.0f);
}

TEST_F(CloudsGPU, DetailNoiseTilesAndUsesItsRange) {
  const auto detail = bake_detail();
  check_tiling(detail, 4, 3, "detail noise");
  for (u32 channel = 0; channel < 4; channel++) {
    std::printf(
      "detail channel %u p1 %.4f p99 %.4f\n",
      channel,
      percentile_value(detail, channel, 0.01),
      percentile_value(detail, channel, 0.99)
    );
    EXPECT_GE(percentile_span(detail, channel), 0.5f) << "detail channel " << channel;
  }
}

TEST_F(CloudsGPU, CurlNoiseTilesAndUsesItsRange) {
  const auto curl = bake_curl();
  check_tiling(curl, 4, 2, "curl noise");
  for (u32 channel = 0; channel < 4; channel++) {
    std::printf(
      "curl channel %u p1 %.4f p99 %.4f\n",
      channel,
      percentile_value(curl, channel, 0.01),
      percentile_value(curl, channel, 0.99)
    );
    EXPECT_GE(percentile_span(curl, channel), 0.5f) << "curl channel " << channel;
  }

  auto magnitudes = std::vector<f32>();
  for (usize index = 0; index < usize(CURL_SIZE) * CURL_SIZE; index++) {
    for (u32 channel = 0; channel < 4; channel++) {
      magnitudes.push_back(std::abs(curl.at(index % CURL_SIZE, index / CURL_SIZE, 0, channel) * 2.0f - 1.0f));
    }
  }

  std::sort(magnitudes.begin(), magnitudes.end());
  std::printf("curl |v| p99 %.4f max %.4f\n", magnitudes[magnitudes.size() * 99 / 100], magnitudes.back());
}

TEST_F(CloudsGPU, WeatherSeedIsDeterministicAndMatters) {
  const auto first = bake_weather(1);
  const auto repeated = bake_weather(1);
  EXPECT_EQ(first.rgba, repeated.rgba);

  const auto other = bake_weather(2);
  auto difference = 0.0;
  const auto texel_count = usize(WEATHER_SIZE) * WEATHER_SIZE;
  for (usize index = 0; index < texel_count; index++) {
    for (u32 channel = 0; channel < 2; channel++) {
      difference += std::abs(static_cast<f64>(first.rgba[index * 4 + channel]) - other.rgba[index * 4 + channel]) /
                    255.0;
    }
  }

  EXPECT_GT(difference / static_cast<f64>(texel_count * 2), 0.05);
}

TEST_F(CloudsGPU, DumpPngs) {
  const auto directory = dump_directory();
  if (!directory) {
    GTEST_SKIP() << "OX_CLOUDS_DUMP_DIR is not set";
  }

  constexpr auto channel_names = std::array{"r", "g", "b", "a"};
  const auto shape = bake_shape();
  for (const auto z : {0_u32, 64_u32}) {
    for (u32 channel = 0; channel < 4; channel++) {
      write_tiled_png(
        *directory / ("shape_" + std::string(channel_names[channel]) + "_z" + std::to_string(z) + ".png"),
        SHAPE_SIZE,
        [&](u32 x, u32 y) -> f32 { return shape.at(x, y, z, channel); }
      );
    }
  }

  const auto weather = bake_weather(1);
  for (u32 channel = 0; channel < 4; channel++) {
    write_tiled_png(
      *directory / ("weather_" + std::string(channel_names[channel]) + ".png"),
      WEATHER_SIZE,
      [&](u32 x, u32 y) -> f32 { return weather.at(x, y, 0, channel); }
    );
  }
}

TEST_F(CloudsGPU, WeatherCoverageMatchesSetting) {
  for (const auto coverage : {0.15f, 0.25f, 0.4f}) {
    auto layer = cumulus_layer(3);
    layer.coverage = coverage;
    layer.coverage_variation = 0.0f;
    const auto weather = bake_weather(layer);
    auto covered = 0_u64;
    for (u32 y = 0; y < WEATHER_SIZE; y++) {
      for (u32 x = 0; x < WEATHER_SIZE; x++) {
        covered += weather.at(x, y, 0, 0) > 0.0f;
      }
    }

    const auto fraction = static_cast<f64>(covered) / static_cast<f64>(usize(WEATHER_SIZE) * WEATHER_SIZE);
    std::printf("requested coverage %.2f baked %.4f\n", coverage, fraction);
    EXPECT_NEAR(fraction, coverage, 0.07);
  }
}

TEST_F(CloudsGPU, ThresholdFormsBakeTheirField) {
  for (const auto form : {GPU::CloudForm::Stratiform, GPU::CloudForm::Cirriform}) {
    auto layer = cumulus_layer(5);
    layer.form = form;
    const auto weather = bake_weather(layer);
    EXPECT_GE(percentile_span(weather, 0), 0.3f) << "form " << std::to_underlying(form);
    EXPECT_EQ(percentile_value(weather, 1, 0.99), 0.0f);
    EXPECT_EQ(percentile_value(weather, 3, 0.99), 0.0f);
    EXPECT_GE(percentile_span(weather, 2), 0.5f);
  }
}

TEST_F(CloudsGPU, DensityStaysInRangeAndDetailOnlyErodes) {
  for (const auto form : {GPU::CloudForm::Cumuliform, GPU::CloudForm::Stratiform, GPU::CloudForm::Cirriform}) {
    auto setup = ViewSetup{};
    setup.params.layers[0] = cumulus_layer(7);
    setup.params.layers[0].form = form;
    setup.params.layers[0].wind_veer = 0.4f;
    setup.params.layers[0].wind_skew_km = 1.0f;
    setup.params.layers[0].wind_stretch = 2.0f;

    auto positive = 0_u64;
    auto eroded = 0_u64;
    auto total = 0_u64;
    auto peak = 0.0f;
    for (const auto salt : {1_u32, 2_u32, 3_u32}) {
      for (const auto& sample : probe_density(setup, salt)) {
        total++;
        positive += sample.y > 0.0f;
        eroded += sample.x < sample.y - 1.0e-4f;
        peak = std::max(peak, sample.y);
        ASSERT_GE(sample.x, 0.0f);
        ASSERT_LE(sample.x, 1.0f);
        ASSERT_GE(sample.y, 0.0f);
        ASSERT_LE(sample.y, 1.0f);
        ASSERT_LE(sample.x, sample.y + 1.0e-5f) << "detail added density at h01 " << sample.z;
      }
    }

    std::printf(
      "form %u: %.3f of points have density, %.3f are eroded by detail, peak %.3f\n",
      std::to_underlying(form),
      static_cast<f64>(positive) / static_cast<f64>(total),
      static_cast<f64>(eroded) / static_cast<f64>(total),
      peak
    );
    EXPECT_GT(positive, total / 500);
    EXPECT_GT(eroded, 0u);
  }
}

// the shadow volume sliced along height ended up kilometres apart along a low sun and banded, and switched off below
// 1.7 degrees. every elevation has to stay close to a fine march inside the volume. past it the coarse march runs
// bright at a low sun, that only has to stay sane
TEST_F(CloudsGPU, SunTransmittanceMatchesFineMarch) {
  auto setup = ViewSetup{};
  setup.params.layers[0] = cumulus_layer(1);
  setup.position = glm::vec3(0.0f, 0.5f / GPU::CAMERA_SCALE_UNIT, 0.0f);
  setup.forward = glm::vec3(0.0f, 0.0f, -1.0f);
  // limits for a low sun then a high one, (mean |dT|, share above 0.25)
  for (const auto& [min_km, max_km, low_limits, high_limits] :
       {std::tuple{0.0f, 40.0f, glm::vec2(0.15f, 0.22f), glm::vec2(0.05f, 0.04f)},
        std::tuple{60.0f, 120.0f, glm::vec2(0.4f, 0.5f), glm::vec2(0.06f, 0.05f)}}) {
    for (const auto elevation : {0.5f, 1.0f, 2.0f, 4.0f, 8.0f, 20.0f, 45.0f, 89.9f}) {
      const auto limits = elevation < 10.0f ? low_limits : high_limits;
      setup.sun_elevation_degrees = elevation;
      const auto points = probe_sun_transmittance(setup, min_km, max_km);
      auto error_sum = 0.0;
      auto bias_sum = 0.0;
      auto bad_count = 0_u32;
      auto count = 0_u32;
      for (const auto& point : points) {
        if (point.w == 0.0f || std::max(point.x, point.y) < 0.01f) {
          continue;
        }

        const auto error = std::abs(point.x - point.y);
        error_sum += error;
        bias_sum += point.x - point.y;
        bad_count += error > 0.25f ? 1 : 0;
        count++;
      }

      const auto mean_error = error_sum / std::max(count, 1_u32);
      const auto bias = bias_sum / std::max(count, 1_u32);
      const auto bad_fraction = static_cast<f64>(bad_count) / std::max(count, 1_u32);
      std::printf(
        "%5.1f-%5.1f km, sun %4.1f: %4u lit points, mean |dT| %.4f, mean dT %+.4f, |dT| > 0.25 %.4f\n",
        min_km,
        max_km,
        elevation,
        count,
        mean_error,
        bias,
        bad_fraction
      );
      EXPECT_GT(count, 50_u32) << "sun " << elevation;
      EXPECT_LT(mean_error, limits.x) << min_km << "-" << max_km << " km, sun " << elevation;
      EXPECT_LT(bad_fraction, limits.y) << min_km << "-" << max_km << " km, sun " << elevation;
    }
  }
}

TEST_F(CloudsGPU, HorizonRendersClouds) {
  const auto lit = render_view(GPU::DebugView::None, horizon_view());
  auto lit_sum = 0.0;
  for (usize index = 0; index < lit.size(); index += 4) {
    lit_sum += lit[index] + lit[index + 1] + lit[index + 2];
  }

  std::printf("horizon radiance sum %.2f\n", lit_sum);
  EXPECT_GT(lit_sum, 1.0);

  const auto optical = render_view(GPU::DebugView::CloudOpticalDepth, horizon_view());
  auto covered = 0_u64;
  for (usize index = 0; index < optical.size(); index += 4) {
    covered += optical[index] > 0.01f;
  }

  const auto fraction = static_cast<f64>(covered) / static_cast<f64>(optical.size() / 4);
  std::printf("horizon pixels with optical depth: %.4f\n", fraction);
  EXPECT_GT(fraction, 0.01);
}

struct CellTarget {
  glm::vec2 xz = {};
  f32 top_fraction = 0.0f;
  f32 profile = 0.0f;
};

// a cloud core between `min_km` and `max_km` from the camera at the origin, either the tallest one or the one nearest
// `preferred_km` among clouds whose top reaches at least a sixth of the layer
static auto find_cell(
  const Texels& weather, const GPU::CloudLayer& layer, f32 min_km, f32 max_km, f32 preferred_km, bool is_tallest
) -> CellTarget {
  auto best = CellTarget{};
  auto best_score = -1.0e9f;
  for (u32 y = 0; y < WEATHER_SIZE; y++) {
    for (u32 x = 0; x < WEATHER_SIZE; x++) {
      // a core is where the height field stands near its cloud's top
      const auto top_fraction = weather.at(x, y, 0, 3);
      const auto profile = weather.at(x, y, 0, 0) / std::max(top_fraction, 1.0e-4f);
      const auto xz = (glm::vec2(x, y) + 0.5f) / static_cast<f32>(WEATHER_SIZE) * layer.weather_extent_km;
      const auto distance = glm::length(xz);
      const auto is_candidate = profile > 0.9f && distance >= min_km && distance <= max_km &&
                                (is_tallest || top_fraction >= 1.0f / 6.0f);
      if (!is_candidate) {
        continue;
      }

      const auto offset = std::abs(distance - preferred_km) * 1.0e-3f;
      const auto score = (is_tallest ? top_fraction : 0.0f) + profile * 1.0e-2f - offset;
      if (score > best_score) {
        best_score = score;
        best = {.xz = xz, .top_fraction = top_fraction, .profile = profile};
      }
    }
  }

  return best;
}

static auto cell_view(const GPU::CloudLayer& layer, const CellTarget& cell, f32 fov_degrees) -> ViewSetup {
  const auto camera_altitude_km = 0.5f;
  const auto target_altitude = layer.layer_bottom_km + 0.55f * cell.top_fraction * layer.layer_thickness_km;
  auto view = ViewSetup{};
  view.params.layers[0] = layer;
  view.position = glm::vec3(0.0f, camera_altitude_km / GPU::CAMERA_SCALE_UNIT, 0.0f);
  view.forward = glm::vec3(cell.xz.x, target_altitude - camera_altitude_km, cell.xz.y);
  view.fov_degrees = fov_degrees;
  return view;
}

static auto ground_wide_view(const GPU::CloudLayer& layer) -> ViewSetup {
  auto view = ViewSetup{};
  view.params.layers[0] = layer;
  const auto pitch = glm::radians(8.0f);
  view.position = glm::vec3(0.0f, 0.002f / GPU::CAMERA_SCALE_UNIT, 0.0f);
  view.forward = glm::vec3(0.0f, std::sin(pitch), -std::cos(pitch));
  view.fov_degrees = 70.0f;
  return view;
}

static auto with_sky_background(ViewSetup setup) -> ViewSetup {
  setup.has_sky_background = true;
  return setup;
}

TEST_F(CloudsGPU, DumpCloudPngs) {
  const auto directory = dump_directory();
  if (!directory) {
    GTEST_SKIP() << "OX_CLOUDS_DUMP_DIR is not set";
  }

  const auto layer = cumulus_layer(1);
  const auto weather = bake_weather(layer);

  const auto write_plane = [&](const std::filesystem::path& path, const std::function<f32(u32, u32)>& value) -> void {
    auto pixels = std::vector<u8>(usize(WEATHER_SIZE) * WEATHER_SIZE * 4);
    for (u32 y = 0; y < WEATHER_SIZE; y++) {
      for (u32 x = 0; x < WEATHER_SIZE; x++) {
        const auto gray = static_cast<u8>(std::lround(std::clamp(value(x, y), 0.0f, 1.0f) * 255.0f));
        const auto offset = (usize(y) * WEATHER_SIZE + x) * 4;
        pixels[offset + 0] = gray;
        pixels[offset + 1] = gray;
        pixels[offset + 2] = gray;
        pixels[offset + 3] = 255;
      }
    }

    write_png(path, WEATHER_SIZE, WEATHER_SIZE, pixels);
  };

  write_plane(*directory / "cells_profile.png", [&](u32 x, u32 y) -> f32 { return weather.at(x, y, 0, 0); });
  write_plane(*directory / "cells_slope.png", [&](u32 x, u32 y) -> f32 { return weather.at(x, y, 0, 1); });
  write_plane(*directory / "cells_cloud_top.png", [&](u32 x, u32 y) -> f32 { return weather.at(x, y, 0, 3); });

  constexpr auto width = 640_u32;
  constexpr auto height = 360_u32;
  const auto write_horizon =
    [&](const std::filesystem::path& path, const std::vector<f32>& pixels, bool is_tonemapped) -> void {
    auto rgba = std::vector<u8>(pixels.size());
    for (usize index = 0; index < pixels.size(); index++) {
      const auto value = pixels[index];
      const auto mapped = is_tonemapped ? srgb_encode(value / (1.0f + value)) : std::clamp(value, 0.0f, 1.0f);
      rgba[index] = index % 4 == 3 ? 255 : static_cast<u8>(std::lround(mapped * 255.0f));
    }

    write_png(path, width, height, rgba);
  };

  const auto detail = bake_detail();
  for (u32 channel = 0; channel < 4; channel++) {
    write_tiled_png(
      *directory / ("detail_" + std::string(1, "rgba"[channel]) + "_z0.png"),
      DETAIL_SIZE,
      [&](u32 x, u32 y) -> f32 { return detail.at(x, y, 0, channel); }
    );
  }

  const auto curl = bake_curl();
  auto curl_pixels = std::vector<u8>(usize(CURL_SIZE) * 2 * CURL_SIZE * 2 * 4);
  for (u32 y = 0; y < CURL_SIZE * 2; y++) {
    for (u32 x = 0; x < CURL_SIZE * 2; x++) {
      const auto offset = (usize(y) * CURL_SIZE * 2 + x) * 4;
      curl_pixels[offset + 0] = static_cast<u8>(std::lround(curl.at(x % CURL_SIZE, y % CURL_SIZE, 0, 0) * 255.0f));
      curl_pixels[offset + 1] = static_cast<u8>(std::lround(curl.at(x % CURL_SIZE, y % CURL_SIZE, 0, 1) * 255.0f));
      curl_pixels[offset + 2] = 128;
      curl_pixels[offset + 3] = 255;
    }
  }

  write_png(*directory / "curl_rg.png", CURL_SIZE * 2, CURL_SIZE * 2, curl_pixels);

  const auto cell = find_cell(weather, layer, 8.0f, 14.0f, 11.0f, false);
  const auto tower = find_cell(weather, layer, 6.0f, 14.0f, 10.0f, true);
  std::printf(
    "closeup target xz (%.3f, %.3f) km top %.3f, tower xz (%.3f, %.3f) km top %.3f\n",
    cell.xz.x,
    cell.xz.y,
    cell.top_fraction,
    tower.xz.x,
    tower.xz.y,
    tower.top_fraction
  );

  write_horizon(
    *directory / "ground_wide.png",
    render_view(GPU::DebugView::None, with_sky_background(ground_wide_view(layer))),
    true
  );
  write_horizon(
    *directory / "ground_wide_optical_depth.png",
    render_view(GPU::DebugView::CloudOpticalDepth, ground_wide_view(layer)),
    false
  );
  auto tower_view = cell_view(layer, tower, 50.0f);
  write_horizon(*directory / "tower.png", render_view(GPU::DebugView::None, with_sky_background(tower_view)), true);
  tower_view.sun_azimuth_degrees = 160.0f;
  write_horizon(
    *directory / "tower_sun_behind.png",
    render_view(GPU::DebugView::None, with_sky_background(tower_view)),
    true
  );

  auto closeup = cell_view(layer, cell, 25.0f);
  write_horizon(*directory / "closeup.png", render_view(GPU::DebugView::None, with_sky_background(closeup)), true);
  closeup.params.layers[0].detail_depth_km = 0.0f;
  write_horizon(
    *directory / "closeup_no_detail.png",
    render_view(GPU::DebugView::None, with_sky_background(closeup)),
    true
  );
  closeup.params.layers[0].billow_depth_km = 0.0f;
  write_horizon(
    *directory / "closeup_plain_dome.png",
    render_view(GPU::DebugView::None, with_sky_background(closeup)),
    true
  );

  closeup.params.layers[0].detail_depth_km = layer.detail_depth_km;
  closeup.params.layers[0].billow_depth_km = layer.billow_depth_km;
  closeup.sun_azimuth_degrees = 160.0f;
  write_horizon(
    *directory / "closeup_sun_behind.png",
    render_view(GPU::DebugView::None, with_sky_background(closeup)),
    true
  );

  closeup.sun_elevation_degrees = 88.0f;
  write_horizon(
    *directory / "closeup_sun_overhead.png",
    render_view(GPU::DebugView::None, with_sky_background(closeup)),
    true
  );

  // fine stepped references, so lighting can be judged apart from the march's aliasing
  closeup.params.layers[0].step_scale = 0.2f;
  closeup.params.layers[0].max_steps = 2048;
  closeup.sun_elevation_degrees = 35.0f;
  write_horizon(
    *directory / "reference_sun_behind.png",
    render_view(GPU::DebugView::None, with_sky_background(closeup)),
    true
  );
  closeup.sun_azimuth_degrees = 30.0f;
  write_horizon(
    *directory / "reference_sun_ahead.png",
    render_view(GPU::DebugView::None, with_sky_background(closeup)),
    true
  );
  closeup.sun_elevation_degrees = 4.0f;
  closeup.sun_azimuth_degrees = 8.0f;
  write_horizon(
    *directory / "reference_sunset_ahead.png",
    render_view(GPU::DebugView::None, with_sky_background(closeup)),
    true
  );
  closeup.sun_elevation_degrees = 35.0f;
  closeup.sun_azimuth_degrees = 30.0f;

  // wind across the view, so the lean and the stretch both show
  const auto heading = glm::normalize(cell.xz);
  closeup.params.layers[0].wind_direction = glm::vec2(-heading.y, heading.x);
  closeup.params.layers[0].wind_skew_km = 1.5f;
  closeup.params.layers[0].wind_stretch = 2.5f;
  closeup.params.layers[0].wind_veer = glm::radians(30.0f);
  write_horizon(
    *directory / "reference_windy.png",
    render_view(GPU::DebugView::None, with_sky_background(closeup)),
    true
  );

  write_horizon(
    *directory / "horizon.png",
    render_view(GPU::DebugView::None, with_sky_background(horizon_view())),
    true
  );
  write_horizon(
    *directory / "horizon_optical_depth.png",
    render_view(GPU::DebugView::CloudOpticalDepth, horizon_view()),
    false
  );

  write_horizon(
    *directory / "sky_layers.png",
    render_view(GPU::DebugView::None, with_sky_background(sky_layers_view(20.0f))),
    true
  );
  write_horizon(
    *directory / "sky_layers_up.png",
    render_view(GPU::DebugView::None, with_sky_background(sky_layers_view(60.0f))),
    true
  );

  const auto presets = std::array{
    std::pair{"stratus", CloudComponent::stratus()},
    std::pair{"cumulus", CloudComponent::cumulus()},
    std::pair{"altocumulus", CloudComponent::altocumulus()},
    std::pair{"cirrocumulus", CloudComponent::cirrocumulus()},
    std::pair{"cirrus", CloudComponent::cirrus()},
  };
  for (const auto& [name, preset] : presets) {
    write_horizon(
      *directory / ("preset_" + std::string(name) + ".png"),
      render_view(GPU::DebugView::None, with_sky_background(preset_view(preset, 25.0f))),
      true
    );
  }
}

struct CloudReference : CloudsGPU {};

static auto sorted_percentile(std::vector<f32>& values, f64 fraction) -> f32 {
  if (values.empty()) {
    return 0.0f;
  }

  std::sort(values.begin(), values.end());
  return values[std::min(values.size() - 1, static_cast<usize>(fraction * static_cast<f64>(values.size())))];
}

static auto luminance(const f32* rgba) -> f32 { return 0.2126f * rgba[0] + 0.7152f * rgba[1] + 0.0722f * rgba[2]; }

static auto write_tonemapped(const std::filesystem::path& path, std::span<const f32> pixels, u32 width, u32 height)
  -> void {
  auto rgba = std::vector<u8>(pixels.size());
  for (usize index = 0; index < pixels.size(); index++) {
    const auto value = pixels[index];
    const auto mapped = srgb_encode(value / (1.0f + value));
    rgba[index] = index % 4 == 3 ? 255 : static_cast<u8>(std::lround(std::clamp(mapped, 0.0f, 1.0f) * 255.0f));
  }

  write_png(path, width, height, rgba);
}

// aims at a cumulus 8 to 14 km out, like the closeup in DumpCloudPngs
static auto cumulus_view(const Texels& weather, u32 seed) -> ViewSetup {
  const auto layer = cumulus_layer(seed);
  const auto cell = find_cell(weather, layer, 8.0f, 14.0f, 10.0f, false);
  std::printf(
    "cumulus target xz (%.3f, %.3f) km, top fraction %.3f, profile %.3f\n",
    cell.xz.x,
    cell.xz.y,
    cell.top_fraction,
    cell.profile
  );
  return cell_view(layer, cell, 40.0f);
}

// the thin medium also bounds the pixel spread, which is the noise of ratio tracking over 64 samples. the full
// density preset only gets the aggregate, its per pixel spread is mostly the noise of that many bounces
TEST_F(CloudReference, WhiteFurnace) {
  const auto seed = CloudComponent::cumulus().seed;
  const auto weather = bake_weather(seed);
  const auto* spp_text = std::getenv("OX_CLOUDS_FURNACE_SPP");
  const auto spp = spp_text != nullptr && *spp_text != '\0' ? static_cast<u32>(std::atoi(spp_text)) : 64_u32;

  for (const auto density_scale : {0.05f, 1.0f}) {
    const auto is_asserting = density_scale < 1.0f;
    auto setup = cumulus_view(weather, seed);
    setup.sun_intensity = 0.0f;
    setup.params.layers[0].extinction_per_km *= density_scale;
    setup.atmosphere.terrain_albedo = glm::vec3(1.0f);

    const auto reference = render_reference(setup, spp, {160_u32, 90_u32});
    std::printf("white furnace density x%.2f: %.2f ms per spp\n", density_scale, reference.milliseconds_per_sample);

    auto ratios = std::array<std::vector<f32>, 3>{};
    auto radiance_sum = glm::dvec3(0.0);
    auto expected_sum = glm::dvec3(0.0);
    for (usize index = 0; index < reference.transmittance.size(); index++) {
      const auto transmittance = reference.transmittance[index];
      if (transmittance >= 0.95f) {
        continue;
      }

      radiance_sum += glm::dvec3(reference.radiance[index]);
      expected_sum += glm::dvec3(setup.sky_radiance) * static_cast<f64>(1.0f - transmittance);

      for (u32 channel = 0; channel < 3; channel++) {
        ratios[channel].push_back(
          reference.radiance[index][channel] / (1.0f - transmittance) / setup.sky_radiance[channel]
        );
      }
    }

    std::printf("  pixels with T < 0.95: %zu of %zu\n", ratios[0].size(), reference.transmittance.size());
    ASSERT_GE(ratios[0].size(), 100u) << "too few cloud pixels to judge";
    for (u32 channel = 0; channel < 3; channel++) {
      const auto p5 = sorted_percentile(ratios[channel], 0.05);
      const auto median = sorted_percentile(ratios[channel], 0.5);
      const auto p95 = sorted_percentile(ratios[channel], 0.95);
      const auto aggregate = radiance_sum[channel] / expected_sum[channel];
      std::printf("  channel %u aggregate %.4f\n", channel, aggregate);
      std::printf("  channel %u ratio p5 %.4f median %.4f p95 %.4f\n", channel, p5, median, p95);
      if (!is_asserting) {
        EXPECT_NEAR(aggregate, 1.0, 0.02) << "channel " << channel;
      }

      if (is_asserting) {
        EXPECT_NEAR(median, 1.0f, 0.03f) << "channel " << channel;
        EXPECT_NEAR(p5, 1.0f, 0.40f) << "channel " << channel;
        EXPECT_NEAR(p95, 1.0f, 0.40f) << "channel " << channel;
      }
    }
  }
}

struct SweepCase {
  std::string view = {};
  f32 elevation = 0.0f;
  f32 azimuth = 0.0f;
  ViewSetup setup = {};
};

static auto horizon_cumulus_view(u32 seed) -> ViewSetup {
  auto view = ViewSetup{};
  view.params.layers[0] = cumulus_layer(seed);
  const auto pitch = glm::radians(10.0f);
  view.position = glm::vec3(0.0f, 0.1f / GPU::CAMERA_SCALE_UNIT, 0.0f);
  view.forward = glm::vec3(0.0f, std::sin(pitch), -std::cos(pitch));
  view.fov_degrees = 60.0f;
  return view;
}

static auto env_list(const c8* name, std::vector<std::string> fallback) -> std::vector<std::string> {
  const auto* text = std::getenv(name);
  if (text == nullptr || *text == '\0') {
    return fallback;
  }

  auto result = std::vector<std::string>();
  auto item = std::string();
  for (const auto character : std::string_view(text)) {
    if (character == ',') {
      result.push_back(std::move(item));
      item.clear();
    } else {
      item += character;
    }
  }

  result.push_back(std::move(item));
  return result;
}

static auto sweep_cases(const Texels& weather, u32 seed) -> std::vector<SweepCase> {
  auto cases = std::vector<SweepCase>();
  const auto views = std::array{
    std::pair{std::string("closeup"), cumulus_view(weather, seed)},
    std::pair{std::string("horizon"), horizon_cumulus_view(seed)},
    std::pair{std::string("ground"), ground_wide_view(cumulus_layer(seed))},
  };
  const auto selected_views = env_list("OX_CLOUDS_SWEEP_VIEWS", {"closeup", "horizon"});
  const auto selected_elevations = env_list("OX_CLOUDS_SWEEP_ELEVATIONS", {"4", "10", "45", "80"});
  for (const auto& [name, view] : views) {
    if (std::ranges::find(selected_views, name) == selected_views.end()) {
      continue;
    }

    for (const auto& elevation_text : selected_elevations) {
      const auto elevation = std::stof(elevation_text);
      for (const auto azimuth : {0.0f, 45.0f, 90.0f, 135.0f, 180.0f}) {
        auto setup = view;
        setup.sun_elevation_degrees = elevation;
        setup.sun_azimuth_degrees = azimuth;
        cases.push_back({.view = name, .elevation = elevation, .azimuth = azimuth, .setup = setup});
      }
    }
  }

  return cases;
}

static auto reference_spp() -> u32 {
  const auto* spp_text = std::getenv("OX_CLOUDS_REFERENCE_SPP");
  return spp_text != nullptr && *spp_text != '\0' ? static_cast<u32>(std::atoi(spp_text)) : 512_u32;
}

constexpr static auto SWEEP_RENDER_SIZE = glm::uvec2(1280_u32, 720_u32);
constexpr static auto SWEEP_REFERENCE_SIZE = glm::uvec2(320_u32, 180_u32);

// box filtered down to the reference resolution, so the comparison sees the reference's own sampling and the
// real-time march's detail averaged over the same footprint
static auto downsample(std::span<const f32> pixels, glm::uvec2 size) -> std::vector<f32> {
  const auto factor = size.x / SWEEP_REFERENCE_SIZE.x;
  const auto weight = 1.0f / static_cast<f32>(factor * factor);
  auto result = std::vector<f32>(usize(SWEEP_REFERENCE_SIZE.x) * SWEEP_REFERENCE_SIZE.y * 4, 0.0f);
  for (u32 y = 0; y < size.y; y++) {
    for (u32 x = 0; x < size.x; x++) {
      for (u32 channel = 0; channel < 4; channel++) {
        result[(usize(y / factor) * SWEEP_REFERENCE_SIZE.x + x / factor) * 4 + channel] +=
          pixels[(usize(y) * size.x + x) * 4 + channel] * weight;
      }
    }
  }

  return result;
}

struct Comparison {
  f64 realtime_mean = 0.0;
  f64 reference_mean = 0.0;
  f64 ratio = 0.0;
  f64 log_rmse = 0.0;
  f32 p10 = 0.0f;
  f32 p50 = 0.0f;
  f32 p90 = 0.0f;
  usize pixels = 0;
};

static auto compare_cloud_pixels(
  std::span<const f32> realtime_small, std::span<const f32> optical_small, std::span<const f32> reference_small
) -> Comparison {
  auto realtime_sum = 0.0;
  auto reference_sum = 0.0;
  auto squared_error = 0.0;
  auto ratios = std::vector<f32>();
  for (usize index = 0; index < usize(SWEEP_REFERENCE_SIZE.x) * SWEEP_REFERENCE_SIZE.y; index++) {
    if (optical_small[index * 4] <= 0.1f) {
      continue;
    }

    const auto realtime_luminance = luminance(&realtime_small[index * 4]);
    const auto reference_luminance = luminance(&reference_small[index * 4]);
    realtime_sum += realtime_luminance;
    reference_sum += reference_luminance;
    const auto log_difference = std::log(realtime_luminance + 1.0e-3f) - std::log(reference_luminance + 1.0e-3f);
    squared_error += static_cast<f64>(log_difference) * log_difference;
    ratios.push_back((realtime_luminance + 1.0e-3f) / (reference_luminance + 1.0e-3f));
  }

  const auto count = static_cast<f64>(std::max<usize>(ratios.size(), 1));
  auto result = Comparison{};
  result.realtime_mean = realtime_sum / count;
  result.reference_mean = reference_sum / count;
  result.ratio = realtime_sum / std::max(reference_sum, 1.0e-9);
  result.log_rmse = std::sqrt(squared_error / count);
  result.pixels = ratios.size();
  result.p10 = sorted_percentile(ratios, 0.1);
  result.p50 = sorted_percentile(ratios, 0.5);
  result.p90 = sorted_percentile(ratios, 0.9);
  return result;
}

static auto sun_label(f32 azimuth) -> const char* {
  return azimuth < 90.0f ? "backlit" : (azimuth > 135.0f ? "front-lit" : "side");
}

static auto print_sweep_header() -> void {
  std::printf(
    "view     elev  az(rel)  sun       lum_rt   lum_ref  rt/ref   logRMSE  p10     p50     p90     pixels  ms/spp\n"
  );
}

static auto print_sweep_row(const SweepCase& item, const Comparison& comparison, f64 milliseconds_per_sample) -> void {
  std::printf(
    "%-8s %4.0f  %7.0f  %-9s %7.4f  %7.4f  %6.3f  %7.4f  %6.3f  %6.3f  %6.3f  %6zu  %6.1f\n",
    item.view.c_str(),
    item.elevation,
    item.azimuth,
    sun_label(item.azimuth),
    comparison.realtime_mean,
    comparison.reference_mean,
    comparison.ratio,
    comparison.log_rmse,
    comparison.p10,
    comparison.p50,
    comparison.p90,
    comparison.pixels,
    milliseconds_per_sample
  );
}

// both lighting models against one reference, the table Grassi's comparison reads off
TEST_F(CloudReference, Sweep) {
  const auto* directory_name = std::getenv("OX_CLOUDS_REFERENCE_DIR");
  if (directory_name == nullptr || *directory_name == '\0') {
    GTEST_SKIP() << "OX_CLOUDS_REFERENCE_DIR is not set";
  }

  const auto directory = std::filesystem::path(directory_name);
  std::filesystem::create_directories(directory);
  const auto spp = reference_spp();

  const auto seed = CloudComponent::cumulus().seed;
  const auto cases = sweep_cases(bake_weather(seed), seed);

  std::printf(
    "sweep: %u spp, real-time vs reference over cloud pixels (opacity > 0.1) at %ux%u\n",
    spp,
    SWEEP_REFERENCE_SIZE.x,
    SWEEP_REFERENCE_SIZE.y
  );
  std::printf(
    "view     elev  az(rel)  sun        octaves rt/ref  logRMSE   neural rt/ref  logRMSE   p10    p50    p90\n"
  );
  struct Totals {
    f64 ratio = 0.0;
    f64 rmse = 0.0;
    f64 worst = 0.0;
  };
  auto totals = std::array<Totals, 2>{};
  for (const auto& item : cases) {
    const auto octaves = render_view(
      GPU::DebugView::None,
      with_ms_model(item.setup, GPU::CloudMsModel::Octaves),
      SWEEP_RENDER_SIZE
    );
    const auto neural = render_view(
      GPU::DebugView::None,
      with_ms_model(item.setup, GPU::CloudMsModel::Neural),
      SWEEP_RENDER_SIZE
    );
    const auto optical = downsample(
      render_view(GPU::DebugView::CloudOpticalDepth, item.setup, SWEEP_RENDER_SIZE),
      SWEEP_RENDER_SIZE
    );
    const auto reference = cached_reference(item.setup, spp, SWEEP_RENDER_SIZE);
    const auto reference_small = downsample(reference.rgba, SWEEP_RENDER_SIZE);

    const auto comparisons = std::array{
      compare_cloud_pixels(downsample(octaves, SWEEP_RENDER_SIZE), optical, reference_small),
      compare_cloud_pixels(downsample(neural, SWEEP_RENDER_SIZE), optical, reference_small),
    };
    for (usize model = 0; model < comparisons.size(); model++) {
      totals[model].ratio += comparisons[model].ratio;
      totals[model].rmse += comparisons[model].log_rmse;
      totals[model].worst = std::max(
        totals[model].worst,
        std::abs(std::log(std::max(comparisons[model].ratio, 1.0e-6)))
      );
    }

    std::printf(
      "%-8s %4.0f  %7.0f  %-9s  %6.3f          %7.4f   %6.3f         %7.4f   %5.2f  %5.2f  %5.2f\n",
      item.view.c_str(),
      item.elevation,
      item.azimuth,
      sun_label(item.azimuth),
      comparisons[0].ratio,
      comparisons[0].log_rmse,
      comparisons[1].ratio,
      comparisons[1].log_rmse,
      comparisons[1].p10,
      comparisons[1].p50,
      comparisons[1].p90
    );

    const auto tag = item.view + "_" + std::to_string(static_cast<i32>(item.elevation)) + "_" +
                     std::to_string(static_cast<i32>(item.azimuth));
    // octaves, neural and the reference side by side
    const auto width = SWEEP_RENDER_SIZE.x;
    auto side_by_side = std::vector<f32>(usize(width) * 3 * SWEEP_RENDER_SIZE.y * 4);
    for (u32 y = 0; y < SWEEP_RENDER_SIZE.y; y++) {
      const auto row = usize(y) * width * 4;
      const auto out_row = usize(y) * width * 3 * 4;
      const auto row_bytes = usize(width) * 4 * sizeof(f32);
      std::memcpy(&side_by_side[out_row], &octaves[row], row_bytes);
      std::memcpy(&side_by_side[out_row + usize(width) * 4], &neural[row], row_bytes);
      std::memcpy(&side_by_side[out_row + usize(width) * 8], &reference.rgba[row], row_bytes);
    }

    write_tonemapped(directory / ("side_" + tag + ".png"), side_by_side, width * 3, SWEEP_RENDER_SIZE.y);
  }

  const auto count = static_cast<f64>(cases.size());
  for (const auto& [name, model] : {std::pair{"octaves", 0_u32}, std::pair{"neural", 1_u32}}) {
    std::printf(
      "%-8s mean rt/ref %.3f  mean logRMSE %.4f  worst |ln ratio| %.3f\n",
      name,
      totals[model].ratio / count,
      totals[model].rmse / count,
      totals[model].worst
    );
  }
}
struct OctaveConfig {
  f32 occlusion = 0.5f;
  f32 contribution = 0.5f;
  f32 eccentricity = 0.5f;
  u32 octaves = 8;
  f32 extrapolation = 0.7104f;
};

static auto apply_octaves(GPU::CloudLayer& layer, const OctaveConfig& config) -> void {
  layer.ms_occlusion = config.occlusion;
  layer.ms_contribution = config.contribution;
  layer.ms_eccentricity = config.eccentricity;
  layer.ms_octave_count = config.octaves;
  layer.ms_extrapolation = config.extrapolation;
}

static auto evaluate_case(CloudsGPU& fixture, const SweepCase& item, u32 spp) -> std::pair<Comparison, f64> {
  const auto realtime = fixture.render_view(GPU::DebugView::None, item.setup, SWEEP_RENDER_SIZE);
  const auto optical = fixture.render_view(GPU::DebugView::CloudOpticalDepth, item.setup, SWEEP_RENDER_SIZE);
  const auto reference = fixture.cached_reference(item.setup, spp, SWEEP_RENDER_SIZE);
  return {
    compare_cloud_pixels(
      downsample(realtime, SWEEP_RENDER_SIZE),
      downsample(optical, SWEEP_RENDER_SIZE),
      downsample(reference.rgba, SWEEP_RENDER_SIZE)
    ),
    reference.milliseconds_per_sample
  };
}

// uniform sky, albedo 1 ground, no sun and no air to dim the clouds, so every point must see exactly the sky
TEST_F(CloudsGPU, RealtimeWhiteFurnace) {
  const auto seed = CloudComponent::cumulus().seed;
  auto setup = cumulus_view(bake_weather(seed), seed);
  setup.sun_intensity = 0.0f;
  setup.atmosphere.terrain_albedo = glm::vec3(1.0f);
  setup.atmosphere.rayleigh_scatter = glm::vec3(0.0f);
  setup.atmosphere.mie_scatter = glm::vec3(0.0f);
  setup.atmosphere.mie_extinction = 0.0f;
  setup.atmosphere.ozone_absorption = glm::vec3(0.0f);
  setup.params.sky_cube_sun_ambient = 0.0f;

  constexpr auto size = glm::uvec2(640_u32, 360_u32);
  const auto optical = render_view(GPU::DebugView::CloudOpticalDepth, setup, size);
  for (const auto& [name, model] :
       {std::pair{"octaves", GPU::CloudMsModel::Octaves}, std::pair{"neural", GPU::CloudMsModel::Neural}}) {
    const auto radiance = render_view(GPU::DebugView::None, with_ms_model(setup, model), size);

    auto ratios = std::array<std::vector<f32>, 3>{};
    auto radiance_sum = glm::dvec3(0.0);
    auto expected_sum = glm::dvec3(0.0);
    for (usize index = 0; index < usize(size.x) * size.y; index++) {
      const auto opacity = optical[index * 4];
      if (opacity < 0.05f) {
        continue;
      }

      for (u32 channel = 0; channel < 3; channel++) {
        radiance_sum[channel] += radiance[index * 4 + channel];
        expected_sum[channel] += static_cast<f64>(setup.sky_radiance[channel]) * opacity;
        ratios[channel].push_back(radiance[index * 4 + channel] / (opacity * setup.sky_radiance[channel]));
      }
    }

    std::printf("real-time white furnace, %s: %zu cloud pixels of %u\n", name, ratios[0].size(), size.x * size.y);
    ASSERT_GE(ratios[0].size(), 1000u) << "too few cloud pixels to judge";
    for (u32 channel = 0; channel < 3; channel++) {
      const auto aggregate = radiance_sum[channel] / expected_sum[channel];
      std::printf(
        "  channel %u aggregate %.4f ratio p5 %.4f median %.4f p95 %.4f\n",
        channel,
        aggregate,
        sorted_percentile(ratios[channel], 0.05),
        sorted_percentile(ratios[channel], 0.5),
        sorted_percentile(ratios[channel], 0.95)
      );
      EXPECT_NEAR(aggregate, 1.0, 0.05) << name << " channel " << channel;
    }
  }
}

TEST_F(CloudsGPU, RealtimeCost) {
  const auto seed = CloudComponent::cumulus().seed;
  const auto weather = bake_weather(seed);
  for (const auto& [name, elevation, model] :
       {std::tuple{"octaves, sun 35", 35.0f, GPU::CloudMsModel::Octaves},
        std::tuple{"octaves, sun 4", 4.0f, GPU::CloudMsModel::Octaves},
        std::tuple{"neural, sun 35", 35.0f, GPU::CloudMsModel::Neural},
        std::tuple{"neural, sun 4", 4.0f, GPU::CloudMsModel::Neural}}) {
    auto setup = with_ms_model(cumulus_view(weather, seed), model);
    setup.sun_elevation_degrees = elevation;
    constexpr auto variant_count = 12_u32;
    auto milliseconds = std::array<f64, variant_count>{};
    auto sums = std::array<f64, variant_count>{};
    render_variants(
      setup,
      SWEEP_RENDER_SIZE,
      variant_count,
      [](GPU::Clouds&, u32) {},
      [&](u32 variant, std::span<const f32> pixels) {
        for (usize index = 0; index < pixels.size(); index += 4) {
          sums[variant] += pixels[index] + pixels[index + 1] + pixels[index + 2];
        }
      },
      milliseconds
    );

    EXPECT_NEAR(sums[1], sums[0], sums[0] * 1.0e-3) << "a run without the noise bakes must match the first";
    auto steady = std::vector<f32>(milliseconds.begin() + 2, milliseconds.end());
    std::printf(
      "%s: first run %.2f ms, steady median %.2f ms (min %.2f, max %.2f)\n",
      name,
      milliseconds[0],
      sorted_percentile(steady, 0.5),
      steady.front(),
      steady.back()
    );
  }
}

// scores a grid of octave settings against cached references, rendered at half size to keep the grid affordable
TEST_F(CloudsGPU, CalibrateOctaves) {
  if (std::getenv("OX_CLOUDS_CALIBRATE") == nullptr) {
    GTEST_SKIP() << "OX_CLOUDS_CALIBRATE is not set";
  }

  if (std::getenv("OX_CLOUDS_REFERENCE_DIR") == nullptr) {
    GTEST_SKIP() << "OX_CLOUDS_REFERENCE_DIR is not set";
  }

  const auto spp = reference_spp();
  const auto seed = CloudComponent::cumulus().seed;
  const auto cases = sweep_cases(bake_weather(seed), seed);

  // OX_CLOUDS_CALIBRATE=coarse runs a few dozen configs, anything else the full grid
  const auto is_coarse = std::string_view(std::getenv("OX_CLOUDS_CALIBRATE")) == "coarse";
  const auto occlusions = is_coarse ? std::vector{0.5f, 0.7f, 0.9f}
                                    : std::vector{0.3f, 0.4f, 0.5f, 0.6f, 0.7f, 0.8f, 0.9f};
  const auto contributions = is_coarse ? std::vector{0.5f, 0.7f, 0.9f}
                                       : std::vector{0.3f, 0.4f, 0.5f, 0.6f, 0.7f, 0.8f, 0.9f};
  const auto eccentricities = is_coarse ? std::vector{0.35f, 0.65f} : std::vector{0.2f, 0.35f, 0.5f, 0.65f, 0.8f};
  const auto octave_counts = is_coarse ? std::vector{8_u32} : std::vector{4_u32, 8_u32};
  const auto extrapolations = is_coarse ? std::vector{0.5f, 1.0f} : std::vector{0.5f, 0.71f, 1.0f};
  auto configs = std::vector<OctaveConfig>();
  for (const auto occlusion : occlusions) {
    for (const auto contribution : contributions) {
      if (contribution > occlusion + 1.0e-4f) {
        continue;
      }

      for (const auto eccentricity : eccentricities) {
        for (const auto octaves : octave_counts) {
          for (const auto extrapolation : extrapolations) {
            configs.push_back({occlusion, contribution, eccentricity, octaves, extrapolation});
          }
        }
      }
    }
  }

  constexpr auto size = glm::uvec2(640_u32, 360_u32);
  auto log_ratios = std::vector<std::vector<f64>>(configs.size(), std::vector<f64>(cases.size(), 0.0));
  auto log_rmses = log_ratios;
  for (usize case_index = 0; case_index < cases.size(); case_index++) {
    const auto& item = cases[case_index];
    const auto reference = downsample(cached_reference(item.setup, spp, SWEEP_RENDER_SIZE).rgba, SWEEP_RENDER_SIZE);
    const auto optical = downsample(render_view(GPU::DebugView::CloudOpticalDepth, item.setup, size), size);
    render_variants(
      item.setup,
      size,
      static_cast<u32>(configs.size()),
      [&](GPU::Clouds& params, u32 variant) { apply_octaves(params.layers[0], configs[variant]); },
      [&](u32 variant, std::span<const f32> pixels) {
        const auto comparison = compare_cloud_pixels(downsample(pixels, size), optical, reference);
        log_ratios[variant][case_index] = std::log(std::max(comparison.ratio, 1.0e-6));
        log_rmses[variant][case_index] = comparison.log_rmse;
      }
    );
    std::fprintf(stderr, "calibrated view %zu of %zu\n", case_index + 1, cases.size());
  }

  struct Score {
    usize config = 0;
    f64 worst_ratio = 0.0;
    f64 mean_rmse = 0.0;
    f64 total = 0.0;
  };
  auto scores = std::vector<Score>();
  for (usize config = 0; config < configs.size(); config++) {
    auto score = Score{.config = config};
    for (usize case_index = 0; case_index < cases.size(); case_index++) {
      score.worst_ratio = std::max(score.worst_ratio, std::abs(log_ratios[config][case_index]));
      score.mean_rmse += log_rmses[config][case_index] / static_cast<f64>(cases.size());
    }

    score.total = score.worst_ratio + score.mean_rmse;
    scores.push_back(score);
  }

  std::sort(scores.begin(), scores.end(), [](const Score& lhs, const Score& rhs) { return lhs.total < rhs.total; });
  std::printf(
    "calibration over %zu configs x %zu views, score = max |ln rt/ref| + mean logRMSE\n",
    configs.size(),
    cases.size()
  );
  std::printf("rank  a(occl)  b(contrib)  c(ecc)  N  z_e    worst|ln|  mean logRMSE  score\n");
  for (usize rank = 0; rank < std::min<usize>(10, scores.size()); rank++) {
    const auto& config = configs[scores[rank].config];
    std::printf(
      "%4zu  %6.2f  %9.2f  %7.2f  %u  %4.2f  %9.4f  %12.4f  %6.4f\n",
      rank + 1,
      config.occlusion,
      config.contribution,
      config.eccentricity,
      config.octaves,
      config.extrapolation,
      scores[rank].worst_ratio,
      scores[rank].mean_rmse,
      scores[rank].total
    );
  }

  const auto& best = configs[scores.front().config];
  std::printf("full sweep for the best set\n");
  print_sweep_header();
  for (auto item : cases) {
    apply_octaves(item.setup.params.layers[0], best);
    const auto [comparison, milliseconds] = evaluate_case(*this, item, spp);
    print_sweep_row(item, comparison, milliseconds);
  }
}

static auto env_u32(const c8* name, u32 fallback) -> u32 {
  const auto* text = std::getenv(name);
  return text != nullptr && *text != '\0' ? static_cast<u32>(std::atoi(text)) : fallback;
}

// a random preset, seed, density, sun and camera. half the groups are cumulus since that is where multiple
// scattering carries the look, the camera sits under the layer most of the time like a player does
static auto training_view(std::mt19937& rng) -> ViewSetup {
  const auto uniform = [&rng](f32 low, f32 high) {
    return std::uniform_real_distribution<f32>(low, high)(rng);
  };
  const auto preset_pick = uniform(0.0f, 1.0f);
  const auto preset = preset_pick < 0.5f    ? CloudComponent::cumulus()
                      : preset_pick < 0.65f ? CloudComponent::stratus()
                      : preset_pick < 0.8f  ? CloudComponent::altocumulus()
                      : preset_pick < 0.9f  ? CloudComponent::cirrocumulus()
                                            : CloudComponent::cirrus();

  auto view = ViewSetup{};
  auto& layer = view.params.layers[0];
  layer = RendererInstance::cloud_layer_from_component(preset);
  layer.seed = std::uniform_int_distribution<u32>(1_u32, 1_u32 << 20)(rng);
  layer.coverage = std::clamp(layer.coverage * uniform(0.6f, 1.8f), 0.05f, 0.95f);
  layer.extinction_per_km *= std::exp(uniform(std::log(0.4f), std::log(2.0f)));

  const auto bottom = layer.layer_bottom_km;
  const auto top = bottom + layer.layer_thickness_km;
  const auto placement = uniform(0.0f, 1.0f);
  auto altitude = 0.0f;
  auto pitch = 0.0f;
  if (placement < 0.6f) {
    altitude = uniform(0.02f, std::max(0.03f, std::min(1.0f, 0.8f * bottom)));
    pitch = uniform(0.0f, 70.0f);
  } else if (placement < 0.85f) {
    altitude = top + uniform(0.2f, 3.0f);
    pitch = uniform(-70.0f, 0.0f);
  } else {
    altitude = uniform(bottom, top);
    pitch = uniform(-30.0f, 30.0f);
  }

  const auto heading = glm::radians(uniform(0.0f, 360.0f));
  const auto pitch_radians = glm::radians(pitch);
  const auto xz = glm::vec2(uniform(0.0f, layer.weather_extent_km), uniform(0.0f, layer.weather_extent_km));
  view.position = glm::vec3(xz.x, altitude, xz.y) / GPU::CAMERA_SCALE_UNIT;
  view.forward = glm::vec3(
    std::cos(pitch_radians) * std::cos(heading),
    std::sin(pitch_radians),
    std::cos(pitch_radians) * std::sin(heading)
  );
  view.fov_degrees = uniform(40.0f, 80.0f);
  // the sine of the elevation is uniform, so high suns get their share without starving sunsets
  view.sun_elevation_degrees = glm::degrees(std::asin(uniform(0.02f, 1.0f)));
  view.sun_azimuth_degrees = uniform(0.0f, 360.0f);
  return view;
}

// OX_CLOUDS_TRAIN_FILE=path writes an OXMS capture for tools/clouds/train_ms.py
TEST_F(CloudReference, CaptureMsTraining) {
  const auto* path_text = std::getenv("OX_CLOUDS_TRAIN_FILE");
  if (path_text == nullptr || *path_text == '\0') {
    GTEST_SKIP() << "OX_CLOUDS_TRAIN_FILE is not set";
  }

  const auto group_count = env_u32("OX_CLOUDS_TRAIN_GROUPS", 160_u32);
  const auto records_per_group = env_u32("OX_CLOUDS_TRAIN_RECORDS", 2048_u32);
  const auto path_count = env_u32("OX_CLOUDS_TRAIN_PATHS", 64_u32);
  const auto batch_size = env_u32("OX_CLOUDS_TRAIN_BATCH", 128_u32);
  const auto first_group = env_u32("OX_CLOUDS_TRAIN_FIRST_GROUP", 0_u32);

  auto* file = std::fopen(path_text, "wb");
  ASSERT_NE(file, nullptr);
  auto header = std::array<u32, 4>{1_u32, CLOUD_MS_FEATURE_COUNT, CLOUD_MS_TARGET_COUNT, 0_u32};
  std::fwrite("OXMS", 1, 4, file);
  std::fwrite(header.data(), sizeof(u32), header.size(), file);
  std::fflush(file);

  auto rng = std::mt19937(0x5EED_u32 + first_group);
  auto record_count = 0_u32;
  const auto start = std::chrono::steady_clock::now();
  for (u32 group = first_group; group < first_group + group_count; group++) {
    const auto setup = training_view(rng);
    const auto captured = capture_ms_records(setup, group, records_per_group, path_count, batch_size);
    if (captured.is_failed) {
      std::fprintf(
        stderr,
        "capture failed in group %u, OX_CLOUDS_TRAIN_FIRST_GROUP=%u resumes\n",
        group,
        group + 1_u32
      );
      std::fclose(file);
      ADD_FAILURE() << "capture failed in group " << group;
      return;
    }

    const auto group_records = static_cast<u32>(captured.records.size() / CLOUD_MS_RECORD_FLOATS);
    record_count += group_records;
    std::fseek(file, 0, SEEK_END);
    std::fwrite(captured.records.data(), sizeof(f32), captured.records.size(), file);
    header[3] = record_count;
    std::fseek(file, 4 + 3 * sizeof(u32), SEEK_SET);
    std::fwrite(&header[3], sizeof(u32), 1, file);
    std::fflush(file);

    const auto seconds = std::chrono::duration<f64>(std::chrono::steady_clock::now() - start).count();
    std::fprintf(
      stderr,
      "group %u: form %u, %u of %u rays hit, %u records, %zu truncated paths, %.0f s\n",
      group,
      std::to_underlying(setup.params.layers[0].form),
      group_records,
      records_per_group,
      record_count,
      captured.truncated_paths,
      seconds
    );
  }

  std::fclose(file);
  ASSERT_GT(record_count, 0_u32);
  std::printf("wrote %u records to %s\n", record_count, path_text);
}

// light through the rim of a tower with the sun just behind it, summed over a band across the edge and averaged over
// the middle columns, (rim, body). the real-time march had the rim at a twentieth of the path tracer's, because its sun
// taps past 80 m skipped the detail that thins the edge and the diffraction peak counted as lost light
static auto silver_lining_light(std::span<const f32> edge_finder, std::span<const f32> pixels) -> glm::vec2 {
  const auto width = SWEEP_REFERENCE_SIZE.x;
  const auto at = [&](std::span<const f32> image, u32 x, u32 y) -> f32 {
    return luminance(&image[(usize(y) * width + x) * 4]);
  };

  auto rim = 0.0;
  auto body = 0.0;
  auto count = 0_u32;
  for (u32 x = width * 3 / 8; x <= width * 5 / 8; x++) {
    auto edge = 0_u32;
    while (edge < SWEEP_REFERENCE_SIZE.y && at(edge_finder, x, edge) <= 0.05f) {
      edge++;
    }

    if (edge < 3 || edge + 45 >= SWEEP_REFERENCE_SIZE.y) {
      continue;
    }

    for (u32 y = edge - 3; y < edge + 9; y++) {
      rim += at(pixels, x, y);
    }

    auto inside = std::vector<f32>();
    for (u32 y = edge + 15; y < edge + 45; y++) {
      inside.push_back(at(pixels, x, y));
    }

    body += sorted_percentile(inside, 0.5);
    count++;
  }

  return glm::vec2(rim, body) / static_cast<f32>(std::max(count, 1_u32));
}

TEST_F(CloudReference, SilverLiningMatchesReference) {
  const auto layer = cumulus_layer(1);
  const auto weather = bake_weather(layer);
  const auto tower = find_cell(weather, layer, 5.0f, 9.0f, 7.0f, true);
  const auto camera_altitude_km = 0.3f;
  const auto top_km = layer.layer_bottom_km + tower.top_fraction * layer.layer_thickness_km;
  const auto top_elevation = glm::degrees(std::atan2(top_km - camera_altitude_km, glm::length(tower.xz)));

  auto setup = ViewSetup{};
  setup.params.layers[0] = layer;
  setup.position = glm::vec3(0.0f, camera_altitude_km / GPU::CAMERA_SCALE_UNIT, 0.0f);
  setup.forward = glm::vec3(tower.xz.x, top_km - camera_altitude_km, tower.xz.y);
  setup.fov_degrees = 10.0f;
  setup.sun_azimuth_degrees = 0.0f;
  const auto directory = dump_directory();
  for (const auto offset : {-1.5f, -0.5f}) {
    setup.sun_elevation_degrees = top_elevation + offset;
    const auto panels = std::array{
      downsample(
        render_view(GPU::DebugView::None, with_ms_model(setup, GPU::CloudMsModel::Octaves), SWEEP_RENDER_SIZE),
        SWEEP_RENDER_SIZE
      ),
      downsample(
        render_view(GPU::DebugView::None, with_ms_model(setup, GPU::CloudMsModel::Neural), SWEEP_RENDER_SIZE),
        SWEEP_RENDER_SIZE
      ),
      downsample(render_reference(setup, 128, SWEEP_RENDER_SIZE).rgba, SWEEP_RENDER_SIZE),
    };

    const auto reference = silver_lining_light(panels[1], panels[2]);
    for (const auto& [name, index] : {std::pair{"octaves", 0_u32}, std::pair{"neural", 1_u32}}) {
      const auto light = silver_lining_light(panels[1], panels[index]);
      std::printf(
        "sun %+.1f deg from the top, %s: rim %.1f vs %.1f (%.2f), body %.2f vs %.2f (%.2f)\n",
        offset,
        name,
        light.x,
        reference.x,
        light.x / reference.x,
        light.y,
        reference.y,
        light.y / reference.y
      );
      EXPECT_GT(light.x / reference.x, 0.7f) << name << ", sun " << offset;
      EXPECT_LT(light.x / reference.x, 1.5f) << name << ", sun " << offset;
      EXPECT_NEAR(light.y / reference.y, 1.0f, 0.15f) << name << ", sun " << offset;
    }

    if (!directory) {
      continue;
    }

    const auto width = SWEEP_REFERENCE_SIZE.x;
    const auto row_floats = usize(width) * 4;
    auto side_by_side = std::vector<f32>(row_floats * panels.size() * SWEEP_REFERENCE_SIZE.y);
    for (u32 y = 0; y < SWEEP_REFERENCE_SIZE.y; y++) {
      for (usize panel = 0; panel < panels.size(); panel++) {
        std::memcpy(
          &side_by_side[(usize(y) * panels.size() + panel) * row_floats],
          &panels[panel][usize(y) * row_floats],
          row_floats * sizeof(f32)
        );
      }
    }

    const auto name = "silver_lining_" + std::to_string(static_cast<i32>(std::lround(offset * 10.0f))) + ".png";
    write_tonemapped(*directory / name, side_by_side, width * static_cast<u32>(panels.size()), SWEEP_REFERENCE_SIZE.y);
  }
}

TEST_F(CloudsGPU, DumpLowSunPngs) {
  const auto directory = dump_directory();
  if (!directory) {
    GTEST_SKIP() << "OX_CLOUDS_DUMP_DIR is not set";
  }

  const auto layer = cumulus_layer(1);
  const auto weather = bake_weather(layer);
  const auto cell = find_cell(weather, layer, 8.0f, 14.0f, 11.0f, false);
  auto field = cell_view(layer, cell, 50.0f);
  auto above = ViewSetup{};
  above.params.layers[0] = layer;
  above.position = glm::vec3(
    0.0f,
    (layer.layer_bottom_km + layer.layer_thickness_km + 1.5f) / GPU::CAMERA_SCALE_UNIT,
    0.0f
  );
  above.forward = glm::vec3(cell.xz.x, -0.6f * glm::length(cell.xz), cell.xz.y);
  above.fov_degrees = 60.0f;
  const auto target_altitude = layer.layer_bottom_km + 0.5f * cell.top_fraction * layer.layer_thickness_km;
  auto near = ViewSetup{};
  near.params.layers[0] = layer;
  const auto near_xz = cell.xz * (1.0f - 2.5f / glm::length(cell.xz));
  near.position = glm::vec3(near_xz.x, target_altitude, near_xz.y) / GPU::CAMERA_SCALE_UNIT;
  near.forward = glm::vec3(cell.xz.x - near_xz.x, 0.0f, cell.xz.y - near_xz.y);
  near.fov_degrees = 50.0f;
  // the default scene, every preset at once seen from just over the cumulus
  auto stack = sky_layers_view(-25.0f);
  stack.position = glm::vec3(0.0f, 3.7f / GPU::CAMERA_SCALE_UNIT, 0.0f);
  stack.fov_degrees = 60.0f;
  auto close = ViewSetup{};
  close.params.layers[0] = layer;
  const auto close_xz = cell.xz * (1.0f - 4.0f / glm::length(cell.xz));
  const auto close_altitude = layer.layer_bottom_km + cell.top_fraction * layer.layer_thickness_km + 1.0f;
  close.position = glm::vec3(close_xz.x, close_altitude, close_xz.y) / GPU::CAMERA_SCALE_UNIT;
  close.forward = glm::vec3(cell.xz.x - close_xz.x, -2.0f, cell.xz.y - close_xz.y);
  close.fov_degrees = 60.0f;
  const auto views = std::array{
    std::pair{"close", close},
    std::pair{"near", near},
    std::pair{"field", field},
    std::pair{"ground", ground_wide_view(layer)},
    std::pair{"above", above},
    std::pair{"horizon", horizon_cumulus_view(1)},
    std::pair{"stack", stack},
  };

  constexpr auto size = glm::uvec2(640_u32, 360_u32);
  for (const auto& [name, view] : views) {
    for (const auto& elevation : env_list("OX_CLOUDS_LOW_SUN_ELEVATIONS", {"2", "4", "8", "15", "30"})) {
      for (const auto azimuth : {0.0f, 45.0f, 90.0f, 135.0f, 180.0f, 225.0f, 270.0f, 315.0f}) {
        auto setup = view;
        setup.sun_elevation_degrees = std::stof(elevation);
        setup.sun_azimuth_degrees = azimuth;
        const auto stem = std::string(name) + "_e" + elevation + "_a" + std::to_string(static_cast<i32>(azimuth));
        write_tonemapped(
          *directory / (stem + ".png"),
          render_view(GPU::DebugView::None, with_sky_background(setup), size),
          size.x,
          size.y
        );
        const auto visibility = render_view(GPU::DebugView::CloudOpticalDepth, setup, size);
        auto rgba = std::vector<u8>(visibility.size());
        for (usize index = 0; index < visibility.size(); index++) {
          const auto mapped = srgb_encode(std::clamp(visibility[index], 0.0f, 1.0f));
          rgba[index] = index % 4 == 3 ? 255 : static_cast<u8>(std::lround(mapped * 255.0f));
        }

        write_png(*directory / (stem + "_od.png"), size.x, size.y, rgba);
      }
    }
  }
}
} // namespace ox
