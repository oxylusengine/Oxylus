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
#include <span>
#include <string>
#include <string_view>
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

static auto smoothstep(f32 low, f32 high, f32 value) -> f32 {
  const auto t = std::clamp((value - low) / (high - low), 0.0f, 1.0f);
  return t * t * (3.0f - 2.0f * t);
}

struct EnvelopeSample {
  f32 envelope = 0.0f;
  f32 height_over_top = 0.0f;
};

static auto cpu_envelope(const GPU::CloudLayer& params, f32 weather_r, f32 weather_g, f32 h01) -> EnvelopeSample {
  const auto type = std::clamp(params.cloud_type + (weather_g - 0.5f) * params.type_variation, 0.0f, 1.0f);
  const auto top = glm::mix(0.2f, 1.0f, type);
  const auto x = h01 / top;
  const auto threshold = (1.0f - params.coverage) + params.coverage * x * x;
  return {
    .envelope = smoothstep(threshold, threshold + params.edge_softness, weather_r) *
                std::clamp(h01 / 0.05f, 0.0f, 1.0f),
    .height_over_top = x,
  };
}

static auto wrap_index(i32 value, u32 size) -> u32 {
  const auto count = static_cast<i32>(size);
  return static_cast<u32>(((value % count) + count) % count);
}

static auto cpu_density(
  const GPU::CloudLayer& params, const Texels& weather, const Texels& shape, glm::vec3 p_km, f32 h01
) -> f32 {
  if (h01 < 0.0f || h01 > 1.0f) {
    return 0.0f;
  }

  const auto weather_uv = glm::vec2(p_km.x, p_km.z) / params.weather_extent_km;
  const auto weather_x = wrap_index(static_cast<i32>(std::floor(weather_uv.x * WEATHER_SIZE)), WEATHER_SIZE);
  const auto weather_y = wrap_index(static_cast<i32>(std::floor(weather_uv.y * WEATHER_SIZE)), WEATHER_SIZE);
  const auto envelope = cpu_envelope(
    params,
    weather.at(weather_x, weather_y, 0, 0),
    weather.at(weather_x, weather_y, 0, 1),
    h01
  );
  if (envelope.height_over_top > 1.0f || envelope.envelope <= 0.0f) {
    return 0.0f;
  }

  const auto noise_uv = p_km / params.shape_noise_scale_km * static_cast<f32>(SHAPE_SIZE);
  const auto base = shape.at(
    wrap_index(static_cast<i32>(std::floor(noise_uv.x)), SHAPE_SIZE),
    wrap_index(static_cast<i32>(std::floor(noise_uv.y)), SHAPE_SIZE),
    wrap_index(static_cast<i32>(std::floor(noise_uv.z)), SHAPE_SIZE),
    0
  );
  const auto carved = std::clamp((base - (1.0f - envelope.envelope)) / envelope.envelope, 0.0f, 1.0f);
  return carved * envelope.envelope;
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
  std::array<u32, GPU::CLOUD_LAYER_COUNT> weather_seeds = {1, 2, 3, 4, 5};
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
    view.weather_seeds[slot] = presets[slot].seed;
  }

  return view;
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
    u32 layer_count = 1
  ) -> Texels {
    auto& render_context = *self.render;
    constexpr auto usage = vir::ImageUsageFlags::Sampled | vir::ImageUsageFlags::Storage |
                           vir::ImageUsageFlags::TransferSrc;
    const auto is_array = layer_count > 1;
    const auto view_type = is_3d      ? vir::ImageViewType::e3D
                           : is_array ? vir::ImageViewType::e2DArray
                                      : vir::ImageViewType::e2D;

    const auto image_id = render_context.allocate_image({
      .extent = extent,
      .format = vir::Format::RGBA8Unorm,
      .usage = usage,
      .image_type = is_3d ? vir::ImageType::e3D : vir::ImageType::e2D,
      .view_type = view_type,
      .array_layers = layer_count,
      .name = "test cloud noise",
    });
    EXPECT_TRUE(image_id);
    const auto image = render_context.image(*image_id);
    const auto view_id = render_context.allocate_image_view({
      .image = image.handle,
      .format = vir::Format::RGBA8Unorm,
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
    const auto byte_count = usize(extent.width) * extent.height * extent.depth * 4;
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
    result.rgba.assign(static_cast<const u8*>(readback->mapped), static_cast<const u8*>(readback->mapped) + byte_count);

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
      }
    );
  }

  auto bake_weather(this CloudsGPU& self, u32 seed) -> Texels {
    auto& render_context = *self.render;
    return self.bake(
      {WEATHER_SIZE, WEATHER_SIZE, 1},
      false,
      [&](vir::Module& module, vir::ValueID target) -> std::pair<vir::ValueID, std::function<void(vir::Program&)>> {
        const auto is_dirty = module.declare_bool_var("cloud weather dirty", false);
        const auto push = module.declare_bytes_var("cloud weather push", sizeof(glm::uvec4) * 2);
        const auto baked = RendererInstance::bake_cloud_weather(module, render_context, target, is_dirty, push);
        return {baked, [is_dirty, push, seed](vir::Program& program) {
                  program.set(is_dirty, true);
                  program.set_bytes(
                    push,
                    PushConstants(glm::uvec4(seed, seed + 100, seed + 200, seed + 300), glm::uvec4(seed + 400, 0, 0, 0))
                  );
                }};
      },
      GPU::CLOUD_LAYER_COUNT
    );
  }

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
    vir::ImageCreateFlags flags = vir::ImageCreateFlags::None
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

  // rgba floats of the real clouds_apply pass over synthetic inputs, see the camera and sun below
  auto render_view(this CloudsGPU& self, GPU::DebugView debug_view, const ViewSetup& setup) -> std::vector<f32> {
    auto& render_context = *self.render;
    constexpr auto width = 640_u32;
    constexpr auto height = 360_u32;

    const auto final_image = self.make_image(
      {width, height, 1},
      vir::Format::RGBA16Sfloat,
      vir::ImageType::e2D,
      vir::ImageViewType::e2D
    );
    const auto depth_image = self.make_image(
      {width, height, 1},
      vir::Format::R32Sfloat,
      vir::ImageType::e2D,
      vir::ImageViewType::e2D
    );
    const auto cube_image = self.make_image(
      {32, 32, 1},
      vir::Format::RGBA16Sfloat,
      vir::ImageType::e2D,
      vir::ImageViewType::Cube,
      6,
      vir::ImageCreateFlags::CubeCompatible
    );
    const auto lut_image = self.make_image(
      {256, 64, 1},
      vir::Format::RGBA16Sfloat,
      vir::ImageType::e2D,
      vir::ImageViewType::e2D
    );
    const auto shape_image = self.make_image(
      {SHAPE_SIZE, SHAPE_SIZE, SHAPE_SIZE},
      vir::Format::RGBA8Unorm,
      vir::ImageType::e3D,
      vir::ImageViewType::e3D
    );
    const auto detail_image = self.make_image(
      {DETAIL_SIZE, DETAIL_SIZE, DETAIL_SIZE},
      vir::Format::RGBA8Unorm,
      vir::ImageType::e3D,
      vir::ImageViewType::e3D
    );
    const auto curl_image = self.make_image(
      {CURL_SIZE, CURL_SIZE, 1},
      vir::Format::RGBA8Unorm,
      vir::ImageType::e2D,
      vir::ImageViewType::e2D
    );
    const auto weather_image = self.make_image(
      {WEATHER_SIZE, WEATHER_SIZE, 1},
      vir::Format::RGBA8Unorm,
      vir::ImageType::e2D,
      vir::ImageViewType::e2DArray,
      GPU::CLOUD_LAYER_COUNT
    );

    const auto byte_count = usize(width) * height * 4 * sizeof(u16);
    const auto readback = render_context.persistent->allocate_buffer(
      {.size = byte_count, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .location = vir::MemoryLocation::GpuToCpu}
    );
    EXPECT_TRUE(readback);

    const auto camera_position = setup.position;
    const auto forward = glm::normalize(setup.forward);
    const auto aspect = static_cast<f32>(width) / static_cast<f32>(height);
    auto projection = glm::perspective(glm::radians(setup.fov_degrees), aspect, 1000.0f, 0.1f);
    projection[1][1] *= -1.0f;
    const auto view = glm::lookAt(camera_position, camera_position + forward, glm::vec3(0.0f, 1.0f, 0.0f));
    const auto camera = GPU::Camera{
      .position = glm::vec4(camera_position, 0.0f),
      .projection = projection,
      .inv_projection = glm::inverse(projection),
      .view = view,
      .inv_view = glm::inverse(view),
      .projection_view = projection * view,
      .inv_projection_view = glm::inverse(projection * view),
      .resolution = {width, height},
    };

    const auto atmosphere = GPU::Atmosphere{};
    auto params = setup.params;
    const auto sun_elevation = glm::radians(setup.sun_elevation_degrees);
    const auto sun_azimuth = glm::radians(setup.sun_azimuth_degrees);
    const auto heading = glm::normalize(glm::vec2(forward.x, forward.z));
    const auto sun_heading = glm::vec2(
      heading.x * std::cos(sun_azimuth) - heading.y * std::sin(sun_azimuth),
      heading.x * std::sin(sun_azimuth) + heading.y * std::cos(sun_azimuth)
    );
    params.sun_direction = glm::vec3(
      std::cos(sun_elevation) * sun_heading.x,
      std::sin(sun_elevation),
      std::cos(sun_elevation) * sun_heading.y
    );
    params.sun_intensity = 10.0f;

    auto module = vir::Module{};
    const auto black = vir::ClearValue::rgba_f32(0.0f, 0.0f, 0.0f, 1.0f);
    auto context = CloudContext{};
    context.final_attachment = module.clear(module.import_attachment(final_image.attachment, vir::Access::None), black);
    context.depth_attachment = module.clear(module.import_attachment(depth_image.attachment, vir::Access::None), black);
    context.velocity_attachment = module.clear(
      module.transient_image({.extent = {width, height, 1}, .format = vir::Format::RG16Sfloat, .name = "velocity"}),
      black
    );
    context.sky_cubemap_attachment = module.clear(
      module.import_attachment(cube_image.attachment, vir::Access::None),
      vir::ClearValue::rgba_f32(0.6f, 1.0f, 2.0f, 1.0f)
    );
    context.sky_transmittance_lut_attachment = module.clear(
      module.import_attachment(lut_image.attachment, vir::Access::None),
      vir::ClearValue::rgba_f32(1.0f, 1.0f, 1.0f, 1.0f)
    );
    context.sky_multiscatter_lut_attachment = module.clear(
      module.transient_image({.extent = {32, 32, 1}, .format = vir::Format::RGBA16Sfloat, .name = "multiscatter"}),
      vir::ClearValue::rgba_f32(0.0f, 0.0f, 0.0f, 0.0f)
    );

    const auto is_shape_dirty = module.declare_bool_var("cloud shape noise dirty", false);
    const auto is_weather_dirty = module.declare_bool_var("cloud weather dirty", false);
    const auto weather_push = module.declare_bytes_var("cloud weather push", sizeof(glm::uvec4) * 2);
    context.shape_noise_attachment = RendererInstance::bake_cloud_shape_noise(
      module,
      render_context,
      module.import_attachment(shape_image.attachment, vir::Access::None),
      is_shape_dirty
    );
    context.detail_noise_attachment = RendererInstance::bake_cloud_detail_noise(
      module,
      render_context,
      module.import_attachment(detail_image.attachment, vir::Access::None),
      is_shape_dirty
    );
    context.curl_noise_attachment = RendererInstance::bake_cloud_curl_noise(
      module,
      render_context,
      module.import_attachment(curl_image.attachment, vir::Access::None),
      is_shape_dirty
    );
    context.weather_attachment = RendererInstance::bake_cloud_weather(
      module,
      render_context,
      module.import_attachment(weather_image.attachment, vir::Access::None),
      is_weather_dirty,
      weather_push
    );

    const auto camera_var = module.declare_buffer_var("camera", vir::Access::None);
    const auto atmosphere_var = module.declare_buffer_var("atmosphere", vir::Access::None);
    const auto params_var = module.declare_buffer_var("clouds", vir::Access::None);
    context.camera_buffer = camera_var;
    context.atmosphere_buffer = atmosphere_var;
    context.params_buffer = params_var;

    RendererInstance::apply_clouds(module, render_context, context, debug_view);

    auto downloaded = module.copy_image_to_buffer_region(
      context.final_attachment,
      module.import_buffer(*readback, vir::Access::None),
      {.buffer_offset = 0, .image_extent = {width, height, 1}, .mip_level = 0}
    );
    module.export_to(downloaded, vir::Access::HostRead);

    auto program = render_context.compile(std::move(module));
    EXPECT_TRUE(program);
    program->set(is_shape_dirty, true);
    program->set(is_weather_dirty, true);
    program->set_bytes(
      weather_push,
      PushConstants(
        glm::uvec4(setup.weather_seeds[0], setup.weather_seeds[1], setup.weather_seeds[2], setup.weather_seeds[3]),
        glm::uvec4(setup.weather_seeds[4], 0_u32, 0_u32, 0_u32)
      )
    );
    const auto stage = [&](vir::ValueID variable, const auto& value, std::string_view name) -> void {
      const auto staged = render_context.upload_frame_buffer(
        {reinterpret_cast<const u8*>(&value), sizeof(value)},
        name
      );
      EXPECT_TRUE(staged);
      program->set(variable, *staged);
    };
    stage(camera_var, camera, "camera");
    stage(atmosphere_var, atmosphere, "atmosphere");
    stage(params_var, params, "clouds");
    EXPECT_TRUE(render_context.execute_blocking(*program));
    EXPECT_TRUE(render_context.persistent->invalidate_buffer(*readback));

    auto result = std::vector<f32>(usize(width) * height * 4);
    const auto* halves = reinterpret_cast<const u16*>(readback->mapped);
    for (usize index = 0; index < result.size(); index++) {
      result[index] = half_to_float(halves[index]);
    }

    render_context.persistent->deallocate_buffer(*readback);
    for (const auto& image :
         {final_image, depth_image, cube_image, lut_image, shape_image, detail_image, curl_image, weather_image}) {
      self.destroy_image(image);
    }

    render_context.seal_retirements({});
    render_context.collect_retired();
    return result;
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
  for (u32 channel = 0; channel < 2; channel++) {
    const auto span = percentile_span(weather, channel);
    std::printf("weather channel %u span %.4f\n", channel, span);
    EXPECT_GE(span, 0.5f) << "weather channel " << channel << " span " << span;
  }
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
  for (u32 channel = 0; channel < 2; channel++) {
    write_tiled_png(
      *directory / ("weather_" + std::string(channel_names[channel]) + ".png"),
      WEATHER_SIZE,
      [&](u32 x, u32 y) -> f32 { return weather.at(x, y, 0, channel); }
    );
  }
}

TEST_F(CloudsGPU, WeatherCoverageIsPlausible) {
  const auto weather = bake_weather(1);
  const auto params = GPU::CloudLayer{};
  auto covered = 0_u64;
  for (u32 y = 0; y < WEATHER_SIZE; y++) {
    for (u32 x = 0; x < WEATHER_SIZE; x++) {
      covered += cpu_envelope(params, weather.at(x, y, 0, 0), weather.at(x, y, 0, 1), 0.3f).envelope > 0.0f;
    }
  }

  const auto fraction = static_cast<f64>(covered) / static_cast<f64>(usize(WEATHER_SIZE) * WEATHER_SIZE);
  std::printf("envelope coverage at h01 0.3: %.4f\n", fraction);
  EXPECT_GE(fraction, 0.2);
  EXPECT_LE(fraction, 0.7);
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

TEST_F(CloudsGPU, DumpCloudPngs) {
  const auto directory = dump_directory();
  if (!directory) {
    GTEST_SKIP() << "OX_CLOUDS_DUMP_DIR is not set";
  }

  const auto shape = bake_shape();
  const auto weather = bake_weather(1);
  const auto params = GPU::CloudLayer{};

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

  for (const auto h01 : {0.1f, 0.4f, 0.8f}) {
    write_plane(*directory / ("envelope_h" + std::to_string(h01).substr(0, 3) + ".png"), [&](u32 x, u32 y) -> f32 {
      return cpu_envelope(params, weather.at(x, y, 0, 0), weather.at(x, y, 0, 1), h01).envelope;
    });
  }

  constexpr auto vertical_samples = 32_u32;
  write_plane(*directory / "topdown_optical_depth.png", [&](u32 x, u32 y) -> f32 {
    const auto xz = (glm::vec2(x, y) + 0.5f) / static_cast<f32>(WEATHER_SIZE) * params.weather_extent_km;
    auto tau = 0.0f;
    for (u32 sample = 0; sample < vertical_samples; sample++) {
      const auto h01 = (static_cast<f32>(sample) + 0.5f) / static_cast<f32>(vertical_samples);
      const auto altitude = params.layer_bottom_km + h01 * params.layer_thickness_km;
      tau += cpu_density(params, weather, shape, {xz.x, altitude, xz.y}, h01) * params.extinction_per_km *
             (params.layer_thickness_km / static_cast<f32>(vertical_samples));
    }

    return 1.0f - std::exp(-tau);
  });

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
  write_tiled_png(*directory / "detail_r_z0.png", DETAIL_SIZE, [&](u32 x, u32 y) -> f32 {
    return detail.at(x, y, 0, 0);
  });
  write_tiled_png(*directory / "detail_g_z0.png", DETAIL_SIZE, [&](u32 x, u32 y) -> f32 {
    return detail.at(x, y, 0, 1);
  });
  write_tiled_png(*directory / "detail_b_z0.png", DETAIL_SIZE, [&](u32 x, u32 y) -> f32 {
    return detail.at(x, y, 0, 2);
  });
  write_tiled_png(*directory / "detail_a_z0.png", DETAIL_SIZE, [&](u32 x, u32 y) -> f32 {
    return detail.at(x, y, 0, 3);
  });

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

  // aim at the top of the strongest envelope texel 9 to 14 km out, so its silhouette sits against the sky
  auto target_xz = glm::vec2(0.0f);
  auto best_envelope = -1.0f;
  auto best_offset = 1.0e9f;
  for (u32 y = 0; y < WEATHER_SIZE; y++) {
    for (u32 x = 0; x < WEATHER_SIZE; x++) {
      const auto xz = (glm::vec2(x, y) + 0.5f) / static_cast<f32>(WEATHER_SIZE) * params.weather_extent_km;
      const auto distance = glm::length(xz);
      if (distance < 9.0f || distance > 14.0f) {
        continue;
      }

      const auto envelope = cpu_envelope(params, weather.at(x, y, 0, 0), weather.at(x, y, 0, 1), 0.3f).envelope;
      const auto offset = std::abs(distance - 11.0f);
      if (envelope > best_envelope || (envelope == best_envelope && offset < best_offset)) {
        best_envelope = envelope;
        best_offset = offset;
        target_xz = xz;
      }
    }
  }

  const auto target_altitude = params.layer_bottom_km + 0.6f * params.layer_thickness_km;
  std::printf(
    "closeup target xz (%.3f, %.3f) km, altitude %.3f km, envelope %.3f\n",
    target_xz.x,
    target_xz.y,
    target_altitude,
    best_envelope
  );

  const auto camera_altitude_km = 0.5f;
  auto closeup = ViewSetup{
    .position = glm::vec3(0.0f, camera_altitude_km / GPU::CAMERA_SCALE_UNIT, 0.0f),
    .forward = glm::vec3(target_xz.x, target_altitude - camera_altitude_km, target_xz.y),
    .fov_degrees = 25.0f,
  };
  write_horizon(*directory / "closeup.png", render_view(GPU::DebugView::None, closeup), true);
  closeup.params.layers[0].detail_strength = 0.0f;
  write_horizon(*directory / "closeup_no_detail.png", render_view(GPU::DebugView::None, closeup), true);

  closeup.params.layers[0].detail_strength = GPU::CloudLayer{}.detail_strength;
  closeup.sun_azimuth_degrees = 160.0f;
  write_horizon(*directory / "closeup_sun_behind.png", render_view(GPU::DebugView::None, closeup), true);
  closeup.params.layers[0].powder_strength = 0.0f;
  write_horizon(*directory / "closeup_sun_behind_no_powder.png", render_view(GPU::DebugView::None, closeup), true);

  closeup.params.layers[0].powder_strength = GPU::CloudLayer{}.powder_strength;
  closeup.sun_elevation_degrees = 88.0f;
  write_horizon(*directory / "closeup_sun_overhead.png", render_view(GPU::DebugView::None, closeup), true);
  closeup.params.layers[0].powder_strength = 0.0f;
  write_horizon(*directory / "closeup_sun_overhead_no_powder.png", render_view(GPU::DebugView::None, closeup), true);

  // fine stepped references, so lighting can be judged apart from the march's aliasing
  closeup.params.layers[0].powder_strength = GPU::CloudLayer{}.powder_strength;
  closeup.params.layers[0].step_scale = 0.2f;
  closeup.params.layers[0].max_steps = 2048;
  write_horizon(*directory / "reference_sun_overhead.png", render_view(GPU::DebugView::None, closeup), true);
  closeup.sun_elevation_degrees = 35.0f;
  write_horizon(*directory / "reference_sun_behind.png", render_view(GPU::DebugView::None, closeup), true);
  closeup.sun_azimuth_degrees = 30.0f;
  write_horizon(*directory / "reference_sun_ahead.png", render_view(GPU::DebugView::None, closeup), true);
  closeup.sun_elevation_degrees = 4.0f;
  closeup.sun_azimuth_degrees = 8.0f;
  write_horizon(*directory / "reference_sunset_ahead.png", render_view(GPU::DebugView::None, closeup), true);
  closeup.sun_elevation_degrees = 35.0f;
  closeup.sun_azimuth_degrees = 30.0f;

  // wind across the view, so the lean and the stretch both show
  const auto heading = glm::normalize(target_xz);
  closeup.params.layers[0].wind_direction = glm::vec2(-heading.y, heading.x);
  closeup.params.layers[0].wind_skew_km = 1.5f;
  closeup.params.layers[0].wind_stretch = 2.5f;
  closeup.params.layers[0].wind_veer = glm::radians(30.0f);
  closeup.params.layers[0].wispiness = 1.0f;
  write_horizon(*directory / "reference_windy.png", render_view(GPU::DebugView::None, closeup), true);

  // near a cloud's base edge, where the wisps are big enough to read
  const auto near_position_km = target_xz - heading * 3.0f;
  auto near_view = ViewSetup{
    .position = glm::vec3(near_position_km.x, 0.8f, near_position_km.y) / GPU::CAMERA_SCALE_UNIT,
    .forward = glm::vec3(heading.x * 3.0f, GPU::CloudLayer{}.layer_bottom_km + 0.3f - 0.8f, heading.y * 3.0f),
    .fov_degrees = 50.0f,
  };
  near_view.params.layers[0].step_scale = 0.2f;
  near_view.params.layers[0].max_steps = 2048;
  write_horizon(*directory / "near_wispy.png", render_view(GPU::DebugView::None, near_view), true);
  near_view.params.layers[0].wispiness = 0.0f;
  write_horizon(*directory / "near_billowy.png", render_view(GPU::DebugView::None, near_view), true);

  write_horizon(*directory / "horizon.png", render_view(GPU::DebugView::None, horizon_view()), true);

  write_horizon(
    *directory / "horizon_optical_depth.png",
    render_view(GPU::DebugView::CloudOpticalDepth, horizon_view()),
    false
  );

  write_horizon(*directory / "sky_layers.png", render_view(GPU::DebugView::None, sky_layers_view(20.0f)), true);
  write_horizon(*directory / "sky_layers_up.png", render_view(GPU::DebugView::None, sky_layers_view(60.0f)), true);
}
} // namespace ox
