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
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/packing.hpp>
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
#include "Render/LensOptics.hpp"
#include "Render/RenderContext.hpp"
#include "Render/RenderResources.hpp"
#include "Render/RendererInstance.hpp"
#include "Render/Utils/PushConstants.hpp"

namespace ox {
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
  std::vector<f32> rgb = {};

  auto at(u32 x, u32 y, u32 channel) const -> f32 { return rgb[(usize(y) * width + x) * 3 + channel]; }
};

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

static auto write_png(const std::filesystem::path& path, u32 width, u32 height, std::span<const u8> rgba) -> void {
  auto image = basisu::image(width, height);
  std::memcpy(image.get_ptr(), rgba.data(), std::min(rgba.size(), usize(width) * height * 4));
  basisu::save_png(path.string().c_str(), image);
}

constexpr static auto WIDTH = 640_u32;
constexpr static auto HEIGHT = 360_u32;
constexpr static auto HALO_WIDTH = 320_u32;
constexpr static auto HALO_HEIGHT = 180_u32;
// mirrors the halo push in RendererInstance.cpp and the uniforms of lens_flare_halo.slang
using HaloPush = PushConstants<glm::uvec2, f32, f32, f32, f32, f32>;

struct View {
  f32 fov_degrees = 60.0f;
  glm::vec3 position = glm::vec3(0.0f);
};

struct Scenario {
  GPU::LensFlareParams params = {};
  std::vector<GPU::LensFlareGhost> ghosts = {};
  View view = {};
  f32 background = 0.0f;
  f32 sun_disk_scale = 1.0f;
  std::function<f32(u32, u32)> disk_mask = {};
  std::function<f32(u32, u32)> depth = {};
  std::vector<f32> psf = std::vector<f32>(1, 1.0f);
  u32 psf_size = 1;
};

struct Projection {
  glm::mat4 projection = {};
  glm::mat4 view = {};
};

static auto make_projection(const View& view) -> Projection {
  const auto aspect = static_cast<f32>(WIDTH) / static_cast<f32>(HEIGHT);
  auto projection = glm::perspective(glm::radians(view.fov_degrees), aspect, 1000.0f, 0.1f);
  projection[1][1] *= -1.0f;
  return {
    projection,
    glm::lookAt(view.position, view.position + glm::vec3(0.0f, 0.0f, -1.0f), glm::vec3(0.0f, 1.0f, 0.0f))
  };
}

static auto sun_direction_at(f32 yaw, f32 pitch) -> glm::vec3 {
  return glm::normalize(glm::vec3(std::sin(yaw) * std::cos(pitch), std::sin(pitch), -std::cos(yaw) * std::cos(pitch)));
}

static auto project_direction(const View& view, const glm::vec3& direction) -> glm::vec2 {
  const auto matrices = make_projection(view);
  const auto clip = matrices.projection * matrices.view * glm::vec4(direction, 0.0f);
  const auto ndc = glm::vec2(clip.x, clip.y) / clip.w;
  return (ndc * 0.5f + 0.5f) * glm::vec2(static_cast<f32>(WIDTH), static_cast<f32>(HEIGHT));
}

static auto tan_half_fov(const View& view) -> glm::vec2 {
  const auto tan_y = std::tan(glm::radians(view.fov_degrees) * 0.5f);
  return {tan_y * static_cast<f32>(WIDTH) / static_cast<f32>(HEIGHT), tan_y};
}

static auto pixel_direction(const Projection& matrices, u32 x, u32 y) -> glm::vec3 {
  const auto ndc = glm::vec2(
    (static_cast<f32>(x) + 0.5f) / static_cast<f32>(WIDTH) * 2.0f - 1.0f,
    (static_cast<f32>(y) + 0.5f) / static_cast<f32>(HEIGHT) * 2.0f - 1.0f
  );
  const auto world = glm::inverse(matrices.projection * matrices.view) * glm::vec4(ndc, 0.5f, 1.0f);
  return glm::normalize(glm::vec3(world) / world.w);
}

static auto make_params(const View& view) -> GPU::LensFlareParams {
  auto params = GPU::LensFlareParams{};
  params.tan_half_fov = tan_half_fov(view);
  params.focal_length_mm = 50.0f;
  params.front_radius_mm = 1000.0f;
  params.stop_radius_mm = 2.0f;
  params.entrance_pupil_mm = 4.0f;
  params.blade_count = 6;
  params.sun_intensity = 2.0f;
  params.has_sun = 1;
  return params;
}

static auto synthetic_ghost(f32 scale, f32 offset, f32 reflectance) -> GPU::LensFlareGhost {
  auto ghost = GPU::LensFlareGhost{};
  ghost.sensor_a = glm::vec3(scale);
  ghost.sensor_b = glm::vec3(offset);
  ghost.crossing_count = 1;
  ghost.crossing_a[0] = glm::vec3(1.0f);
  ghost.crossing_b[0] = glm::vec3(0.0f);
  ghost.reflectance = glm::vec3(reflectance);
  return ghost;
}

struct LensFlareGPU : testing::Test {
  struct WorkingDirectory {
    std::filesystem::path previous = std::filesystem::current_path();
    std::filesystem::path temporary = std::filesystem::temp_directory_path() /
                                      ("oxylus-lens-flare-gpu-" +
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
  std::vector<vir::Buffer> buffers = {};
  bool is_device_created = false;

  auto SetUp() -> void override {
    auto builder = vkb::InstanceBuilder{};
    builder.set_headless().require_api_version(1, 3, 0).enable_extension(VK_KHR_SURFACE_EXTENSION_NAME);
    if (std::getenv("OX_LENS_FLARE_GPU_VALIDATION")) {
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
      GTEST_SKIP() << "no Vulkan device supports the lens flare shaders: " << physical.error().message();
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
      const auto is_lens_flare_shader = shader && std::string_view(shader->module_name).starts_with("lens_flare");
      if (is_lens_flare_shader) {
        ASSERT_TRUE(render->create_pipeline(*shader));
      }
    }
    ASSERT_NE(render->pipeline("lens_flare_sources"), vir::PipelineID::Invalid);
    ASSERT_NE(render->pipeline("lens_flare_ghosts"), vir::PipelineID::Invalid);
    ASSERT_NE(render->pipeline("lens_flare_starburst"), vir::PipelineID::Invalid);
    ASSERT_NE(render->pipeline("lens_flare_halo"), vir::PipelineID::Invalid);
  }

  auto TearDown() -> void override {
    EXPECT_EQ(validation_errors.load(std::memory_order_relaxed), 0u);
    if (render) {
      for (const auto& buffer : buffers) {
        render->persistent->deallocate_buffer(buffer);
      }
    }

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

  auto upload_bytes(this LensFlareGPU& self, const void* data, u64 size) -> vir::Buffer {
    const auto buffer = self.render->persistent->allocate_buffer(
      {.size = size, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT, .location = vir::MemoryLocation::CpuToGpu}
    );
    EXPECT_TRUE(buffer);
    if (!buffer) {
      return {};
    }

    self.buffers.push_back(*buffer);
    EXPECT_TRUE(buffer->write<u8>(0, std::span(static_cast<const u8*>(data), size)));
    EXPECT_TRUE(self.render->persistent->flush_buffer(*buffer));
    return *buffer;
  }

  auto readback_buffer(this LensFlareGPU& self, u64 size) -> vir::Buffer {
    const auto buffer = self.render->persistent->allocate_buffer(
      {.size = size, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .location = vir::MemoryLocation::GpuToCpu}
    );
    EXPECT_TRUE(buffer);
    if (!buffer) {
      return {};
    }

    self.buffers.push_back(*buffer);
    return *buffer;
  }

  struct HaloSettings {
    f32 intensity = 1.0f;
    f32 width = 0.3f;
    f32 mask = 0.5f;
    f32 compression = 0.65f;
    f32 chroma_shift = 0.0f;
  };

  // `bright` is the second bloom mip, half the halo extent on each axis
  auto render_halo(this LensFlareGPU& self, std::span<const f32> bright, const HaloSettings& settings)
    -> std::vector<glm::vec3> {
    auto& render_context = *self.render;
    auto packed = std::vector<u16>(bright.size() * 4);
    for (usize index = 0; index < bright.size(); index++) {
      for (usize channel = 0; channel < 3; channel++) {
        packed[index * 4 + channel] = glm::packHalf1x16(bright[index]);
      }

      packed[index * 4 + 3] = glm::packHalf1x16(1.0f);
    }

    const auto upload = self.upload_bytes(packed.data(), packed.size() * sizeof(u16));
    const auto readback = self.readback_buffer(usize(HALO_WIDTH) * HALO_HEIGHT * sizeof(u32));

    auto module = vir::Module{};
    auto source = module.transient_image(
      {.extent = {HALO_WIDTH, HALO_HEIGHT, 1}, .format = vir::Format::RGBA16Sfloat, .mip_levels = 2, .name = "bloom"}
    );
    source = module.clear(source, vir::ClearValue::rgba_f32(0.0f, 0.0f, 0.0f, 1.0f));
    source = module.whole(
      module.copy_buffer_to_image(module.import_buffer(upload, vir::Access::HostWrite), module.mip(source, 1))
    );

    const auto push = module.declare_bytes_var("halo push", sizeof(HaloPush));
    auto halo = vir::ValueID::Invalid;
    std::tie(halo, std::ignore) = RendererInstance::apply_lens_flare_halo(module, render_context, source, push);
    const auto downloaded = module.copy_image_to_buffer(halo, module.import_buffer(readback, vir::Access::None));
    module.export_to(downloaded, vir::Access::HostRead);

    auto program = render_context.compile(std::move(module));
    EXPECT_TRUE(program);
    if (!program) {
      return {};
    }

    program->set_bytes(
      push,
      HaloPush(
        glm::uvec2(HALO_WIDTH, HALO_HEIGHT),
        settings.intensity,
        settings.width,
        settings.mask,
        settings.compression,
        settings.chroma_shift
      )
    );
    EXPECT_TRUE(render_context.execute_blocking(*program));
    EXPECT_TRUE(render_context.persistent->invalidate_buffer(readback));

    auto result = std::vector<glm::vec3>(usize(HALO_WIDTH) * HALO_HEIGHT);
    const auto* texels = reinterpret_cast<const u32*>(readback.mapped);
    for (usize index = 0; index < result.size(); index++) {
      result[index] = glm::unpackF2x11_1x10(texels[index]);
    }

    render_context.seal_retirements({});
    render_context.collect_retired();
    return result;
  }

  // radiance the three passes added to the final image, in linear rgb
  auto render_flare(this LensFlareGPU& self, const Scenario& scenario) -> Texels {
    auto& render_context = *self.render;
    const auto matrices = make_projection(scenario.view);
    const auto pixel_count = usize(WIDTH) * HEIGHT;

    auto params = scenario.params;
    params.ghost_count = static_cast<u32>(scenario.ghosts.size());
    params.sun_direction = glm::normalize(params.sun_direction);
    auto ghosts = scenario.ghosts;
    ghosts.resize(GPU::LENS_FLARE_MAX_GHOSTS);

    const auto min_cos_disk = std::cos(glm::radians(1.0f));
    auto base_halves = std::vector<u16>(pixel_count * 4);
    auto depth_values = std::vector<f32>(pixel_count);
    for (u32 y = 0; y < HEIGHT; y++) {
      for (u32 x = 0; x < WIDTH; x++) {
        const auto index = usize(y) * WIDTH + x;
        const auto is_disk = glm::dot(pixel_direction(matrices, x, y), params.sun_direction) >= min_cos_disk;
        const auto mask = scenario.disk_mask ? scenario.disk_mask(x, y) : 1.0f;
        const auto value = scenario.background +
                           (is_disk ? params.sun_intensity * scenario.sun_disk_scale * mask : 0.0f);
        for (auto channel = 0; channel < 3; channel++) {
          base_halves[index * 4 + channel] = glm::packHalf1x16(value);
        }

        base_halves[index * 4 + 3] = glm::packHalf1x16(1.0f);
        depth_values[index] = scenario.depth ? scenario.depth(x, y) : 0.0f;
      }
    }

    const auto view_matrix = matrices.view;
    const auto camera = GPU::Camera{
      .position = glm::vec4(scenario.view.position, 0.0f),
      .projection = matrices.projection,
      .inv_projection = glm::inverse(matrices.projection),
      .view = view_matrix,
      .inv_view = glm::inverse(view_matrix),
      .projection_view = matrices.projection * view_matrix,
      .inv_projection_view = glm::inverse(matrices.projection * view_matrix),
      .resolution = {WIDTH, HEIGHT},
    };
    const auto atmosphere = GPU::Atmosphere{};

    const auto base_upload = self.upload_bytes(base_halves.data(), base_halves.size() * sizeof(u16));
    const auto depth_upload = self.upload_bytes(depth_values.data(), depth_values.size() * sizeof(f32));
    const auto psf_upload = self.upload_bytes(scenario.psf.data(), scenario.psf.size() * sizeof(f32));
    const auto readback = self.readback_buffer(base_halves.size() * sizeof(u16));

    auto module = vir::Module{};
    auto context = LensFlareContext{};
    context.final_attachment = module.copy_buffer_to_image(
      module.import_buffer(base_upload, vir::Access::HostWrite),
      module.transient_image({.extent = {WIDTH, HEIGHT, 1}, .format = vir::Format::RGBA16Sfloat, .name = "final"})
    );
    context.depth_attachment = module.copy_buffer_to_image(
      module.import_buffer(depth_upload, vir::Access::HostWrite),
      module.transient_image({.extent = {WIDTH, HEIGHT, 1}, .format = vir::Format::R32Sfloat, .name = "depth"})
    );
    context.starburst_attachment = module.copy_buffer_to_image(
      module.import_buffer(psf_upload, vir::Access::HostWrite),
      module.transient_image(
        {.extent = {scenario.psf_size, scenario.psf_size, 1}, .format = vir::Format::R32Sfloat, .name = "starburst"}
      )
    );
    context.sky_transmittance_lut_attachment = module.clear(
      module.transient_image({.extent = {256, 64, 1}, .format = vir::Format::RGBA16Sfloat, .name = "transmittance"}),
      vir::ClearValue::rgba_f32(1.0f, 1.0f, 1.0f, 1.0f)
    );
    const auto camera_var = module.declare_buffer_var("camera", vir::Access::None);
    const auto atmosphere_var = module.declare_buffer_var("atmosphere", vir::Access::None);
    const auto params_var = module.declare_buffer_var("lens flare params", vir::Access::None);
    const auto ghosts_var = module.declare_buffer_var("lens flare ghosts", vir::Access::None);
    context.camera_buffer = camera_var;
    context.atmosphere_buffer = atmosphere_var;
    context.params_buffer = params_var;
    context.ghosts_buffer = ghosts_var;

    RendererInstance::apply_lens_flare(module, render_context, context);

    const auto downloaded = module.copy_image_to_buffer(
      context.final_attachment,
      module.import_buffer(readback, vir::Access::None)
    );
    module.export_to(downloaded, vir::Access::HostRead);

    auto program = render_context.compile(std::move(module));
    EXPECT_TRUE(program);
    if (!program) {
      return {};
    }

    const auto stage = [&](vir::ValueID variable, const void* data, u64 size, std::string_view name) -> void {
      const auto staged = render_context.upload_frame_buffer({static_cast<const u8*>(data), size}, name);
      EXPECT_TRUE(staged);
      program->set(variable, *staged);
    };
    stage(camera_var, &camera, sizeof(camera), "camera");
    stage(atmosphere_var, &atmosphere, sizeof(atmosphere), "atmosphere");
    stage(params_var, &params, sizeof(params), "lens flare params");
    stage(ghosts_var, ghosts.data(), ghosts.size() * sizeof(GPU::LensFlareGhost), "lens flare ghosts");
    EXPECT_TRUE(render_context.execute_blocking(*program));
    EXPECT_TRUE(render_context.persistent->invalidate_buffer(readback));

    auto result = Texels{.width = WIDTH, .height = HEIGHT, .rgb = std::vector<f32>(pixel_count * 3)};
    const auto* halves = reinterpret_cast<const u16*>(readback.mapped);
    for (usize index = 0; index < pixel_count; index++) {
      for (usize channel = 0; channel < 3; channel++) {
        result.rgb[index * 3 + channel] = half_to_float(halves[index * 4 + channel]) -
                                          half_to_float(base_halves[index * 4 + channel]);
      }
    }

    render_context.seal_retirements({});
    render_context.collect_retired();
    return result;
  }
};

struct Moments {
  glm::dvec3 energy = glm::dvec3(0.0);
  glm::dvec2 centroid = glm::dvec2(0.0);
  f64 max_value = 0.0;
};

// energy is the radiance integrated over solid angle in tan space
static auto measure(const Texels& texels, const glm::vec2& tan_half) -> Moments {
  const auto area = static_cast<f64>(2.0f * tan_half.x / static_cast<f32>(texels.width)) *
                    static_cast<f64>(2.0f * tan_half.y / static_cast<f32>(texels.height));
  auto moments = Moments{};
  auto weight_sum = 0.0;
  for (u32 y = 0; y < texels.height; y++) {
    for (u32 x = 0; x < texels.width; x++) {
      const auto pixel = glm::dvec3(texels.at(x, y, 0), texels.at(x, y, 1), texels.at(x, y, 2));
      moments.energy += pixel * area;
      moments.max_value = std::max(moments.max_value, static_cast<f64>(std::max(pixel.x, std::max(pixel.y, pixel.z))));
      const auto weight = std::max(pixel.x + pixel.y + pixel.z, 0.0);
      moments.centroid += weight * glm::dvec2(x + 0.5, y + 0.5);
      weight_sum += weight;
    }
  }

  if (weight_sum > 0.0) {
    moments.centroid /= weight_sum;
  }

  return moments;
}

static auto gaussian_blob(u32 size, f32 center_x, f32 center_y, f32 sigma) -> std::vector<f32> {
  auto psf = std::vector<f32>(usize(size) * size);
  auto sum = 0.0;
  for (u32 y = 0; y < size; y++) {
    for (u32 x = 0; x < size; x++) {
      const auto dx = static_cast<f32>(x) - center_x;
      const auto dy = static_cast<f32>(y) - center_y;
      const auto value = std::exp(-(dx * dx + dy * dy) / (2.0f * sigma * sigma));
      psf[usize(y) * size + x] = value;
      sum += value;
    }
  }

  for (auto& value : psf) {
    value = static_cast<f32>(value / sum);
  }

  return psf;
}

static auto ghost_scenario() -> Scenario {
  auto scenario = Scenario{};
  scenario.params = make_params(scenario.view);
  scenario.params.sun_direction = sun_direction_at(0.35f, 0.15f);
  scenario.params.starburst_intensity = 0.0f;
  scenario.ghosts = {synthetic_ghost(2.0f, -25.0f, 0.01f)};
  return scenario;
}

TEST_F(LensFlareGPU, GhostEnergy) {
  const auto scenario = ghost_scenario();
  const auto added = render_flare(scenario);
  const auto moments = measure(added, scenario.params.tan_half_fov);

  const auto expected = 0.01 * static_cast<f64>(scenario.params.sun_intensity);
  std::printf(
    "ghost energy %.5f %.5f %.5f expected %.5f\n",
    moments.energy.x,
    moments.energy.y,
    moments.energy.z,
    expected
  );
  EXPECT_NEAR(moments.energy.x, expected, expected * 0.05);
  EXPECT_NEAR(moments.energy.y, expected, expected * 0.05);
  EXPECT_NEAR(moments.energy.z, expected, expected * 0.05);
}

TEST_F(LensFlareGPU, OcclusionScalesFlare) {
  auto scenario = ghost_scenario();
  const auto full = measure(render_flare(scenario), scenario.params.tan_half_fov);
  ASSERT_GT(full.energy.y, 0.0);

  scenario.sun_disk_scale = 0.0f;
  const auto none = measure(render_flare(scenario), scenario.params.tan_half_fov);
  EXPECT_LE(none.max_value, 1e-6);

  const auto sun_pixel = project_direction(scenario.view, glm::normalize(scenario.params.sun_direction));
  scenario.sun_disk_scale = 1.0f;
  scenario.disk_mask = [&](u32 x, u32) -> f32 {
    return static_cast<f32>(x) + 0.5f < sun_pixel.x ? 0.0f : 1.0f;
  };
  const auto half = measure(render_flare(scenario), scenario.params.tan_half_fov);
  std::printf("occlusion full %.5f half %.5f\n", full.energy.y, half.energy.y);
  EXPECT_NEAR(half.energy.y / full.energy.y, 0.5, 0.075);
}

TEST_F(LensFlareGPU, GhostLiesOnLineThroughCenter) {
  const auto scenario = ghost_scenario();
  const auto moments = measure(render_flare(scenario), scenario.params.tan_half_fov);
  ASSERT_GT(moments.energy.y, 0.0);

  const auto center = glm::dvec2(WIDTH * 0.5, HEIGHT * 0.5);
  const auto source = glm::dvec2(project_direction(scenario.view, glm::normalize(scenario.params.sun_direction))) -
                      center;
  const auto offset = moments.centroid - center;
  const auto distance = std::abs(source.x * offset.y - source.y * offset.x) / glm::length(source);
  std::printf(
    "centroid %.2f %.2f source %.2f %.2f line distance %.3f\n",
    offset.x,
    offset.y,
    source.x,
    source.y,
    distance
  );
  EXPECT_LT(distance, 3.0);
  EXPECT_GT(glm::length(offset), 20.0);
}

TEST_F(LensFlareGPU, LocalLightIsOccludedByDepth) {
  auto scenario = ghost_scenario();
  scenario.params.has_sun = 0;
  scenario.params.local_light_count = 1;
  auto& light = scenario.params.local_lights[0];
  light.position = glm::vec3(0.8f, 0.4f, -5.0f);
  light.intensity = 100.0f;
  light.range = 0.0f;
  light.kind = GPU::LightKind::Point;

  const auto visible = measure(render_flare(scenario), scenario.params.tan_half_fov);
  const auto expected = 0.01 * 100.0 / 25.1;
  std::printf("local light energy %.5f expected %.5f\n", visible.energy.y, expected);
  EXPECT_NEAR(visible.energy.y, expected, expected * 0.05);

  const auto light_pixel = project_direction(scenario.view, light.position);
  scenario.depth = [&](u32 x, u32 y) -> f32 {
    return glm::length(glm::vec2(static_cast<f32>(x) + 0.5f, static_cast<f32>(y) + 0.5f) - light_pixel) < 20.0f ? 1.0f
                                                                                                                : 0.0f;
  };
  const auto hidden = measure(render_flare(scenario), scenario.params.tan_half_fov);
  EXPECT_LE(hidden.max_value, 1e-6);
}

TEST_F(LensFlareGPU, StarburstConservesEnergy) {
  auto scenario = Scenario{};
  scenario.params = make_params(scenario.view);
  scenario.params.sun_direction = sun_direction_at(0.0f, 0.0f);
  scenario.params.entrance_pupil_mm = 0.02f;
  scenario.params.starburst_intensity = 1.5f;
  constexpr auto psf_size = 64_u32;
  scenario.psf_size = psf_size;
  scenario.psf = gaussian_blob(psf_size, 40.0f, 36.0f, 3.0f);

  auto psf_sum = 0.0;
  for (const auto value : scenario.psf) {
    psf_sum += value;
  }

  const auto expected = static_cast<f64>(scenario.params.starburst_intensity * scenario.params.sun_intensity) * psf_sum;
  auto energies = std::array<f64, 2>{};
  for (auto index = 0_u32; index < 2; index++) {
    scenario.params.starburst_size = static_cast<f32>(index + 1);
    const auto moments = measure(render_flare(scenario), scenario.params.tan_half_fov);
    energies[index] = moments.energy.y;
    std::printf(
      "starburst size %.0f energy %.5f %.5f %.5f expected %.5f\n",
      scenario.params.starburst_size,
      moments.energy.x,
      moments.energy.y,
      moments.energy.z,
      expected
    );
    EXPECT_NEAR(moments.energy.x, expected, expected * 0.1);
    EXPECT_NEAR(moments.energy.y, expected, expected * 0.1);
    EXPECT_NEAR(moments.energy.z, expected, expected * 0.1);
  }

  EXPECT_NEAR(energies[1], energies[0], energies[0] * 0.1);
}

// p is the halo shader's centred space, the uv in [-1, 1]
static auto halo_p(u32 x, u32 y, u32 width, u32 height) -> glm::vec2 {
  const auto uv = glm::vec2(
    (static_cast<f32>(x) + 0.5f) / static_cast<f32>(width),
    (static_cast<f32>(y) + 0.5f) / static_cast<f32>(height)
  );
  return uv * 2.0f - 1.0f;
}

static auto bright_spot(glm::vec2 center_p, f32 sigma_px) -> std::vector<f32> {
  constexpr auto width = HALO_WIDTH / 2;
  constexpr auto height = HALO_HEIGHT / 2;
  auto bright = std::vector<f32>(usize(width) * height);
  for (u32 y = 0; y < height; y++) {
    for (u32 x = 0; x < width; x++) {
      const auto offset_px = (halo_p(x, y, width, height) - center_p) *
                             glm::vec2(static_cast<f32>(width), static_cast<f32>(height)) * 0.5f;
      bright[usize(y) * width + x] = 100.0f * std::exp(-glm::dot(offset_px, offset_px) / (2.0f * sigma_px * sigma_px));
    }
  }

  return bright;
}

// no aspect correction, so the ring is round in uv and an ellipse in pixels
TEST_F(LensFlareGPU, HaloRingIsRoundInUv) {
  const auto halo = render_halo(bright_spot(glm::vec2(0.0f), 2.0f), {});
  ASSERT_EQ(halo.size(), usize(HALO_WIDTH) * HALO_HEIGHT);

  auto horizontal = glm::dvec2(0.0);
  auto vertical = glm::dvec2(0.0);
  auto is_finite = true;
  for (u32 y = 0; y < HALO_HEIGHT; y++) {
    for (u32 x = 0; x < HALO_WIDTH; x++) {
      const auto value = halo[usize(y) * HALO_WIDTH + x];
      is_finite = is_finite && std::isfinite(value.x) && std::isfinite(value.y) && std::isfinite(value.z);
      const auto p = halo_p(x, y, HALO_WIDTH, HALO_HEIGHT);
      const auto weight = static_cast<f64>(value.y);
      if (std::abs(p.y) < 0.2f * std::abs(p.x)) {
        horizontal += glm::dvec2(weight * glm::length(p), weight);
      }

      if (std::abs(p.x) < 0.2f * std::abs(p.y)) {
        vertical += glm::dvec2(weight * glm::length(p), weight);
      }
    }
  }

  EXPECT_TRUE(is_finite);
  ASSERT_GT(horizontal.y, 0.0);
  ASSERT_GT(vertical.y, 0.0);
  const auto horizontal_radius = horizontal.x / horizontal.y;
  const auto vertical_radius = vertical.x / vertical.y;
  std::printf("halo radius horizontal %.4f vertical %.4f\n", horizontal_radius, vertical_radius);
  EXPECT_NEAR(horizontal_radius, vertical_radius, 0.05 * vertical_radius);
  EXPECT_LT(halo[usize(HALO_HEIGHT / 2) * HALO_WIDTH + HALO_WIDTH / 2].y, 1e-3f);
}

TEST_F(LensFlareGPU, HaloRingsOutsideTheSpot) {
  const auto spot = glm::vec2(0.4f, 0.0f);
  const auto halo = render_halo(bright_spot(spot, 2.0f), {});
  ASSERT_EQ(halo.size(), usize(HALO_WIDTH) * HALO_HEIGHT);

  auto centroid = glm::dvec2(0.0);
  auto total = 0.0;
  for (u32 y = 0; y < HALO_HEIGHT; y++) {
    for (u32 x = 0; x < HALO_WIDTH; x++) {
      const auto weight = static_cast<f64>(halo[usize(y) * HALO_WIDTH + x].y);
      centroid += weight * glm::dvec2(halo_p(x, y, HALO_WIDTH, HALO_HEIGHT));
      total += weight;
    }
  }

  ASSERT_GT(total, 0.0);
  centroid /= total;
  std::printf("halo centroid %.4f %.4f for a spot at %.2f\n", centroid.x, centroid.y, spot.x);
  EXPECT_GT(centroid.x, static_cast<f64>(spot.x));
  EXPECT_LT(std::abs(centroid.y), 0.05);
}

TEST_F(LensFlareGPU, DumpPngs) {
  const auto* dump = std::getenv("OX_LENS_FLARE_DUMP_DIR");
  if (dump == nullptr || *dump == '\0') {
    GTEST_SKIP() << "OX_LENS_FLARE_DUMP_DIR is unset";
  }

  const auto directory_path = std::filesystem::path(dump);
  std::filesystem::create_directories(directory_path);

  constexpr auto psf_size = 512_u32;
  constexpr auto f_number = 5.6f;
  constexpr auto blade_count = 6_u32;
  const auto psf = build_starburst_psf(blade_count, 0.0f, psf_size);

  struct Preset {
    LensPreset preset;
    std::string_view name;
  };
  struct SunPosition {
    f32 yaw;
    f32 pitch;
    std::string_view name;
  };
  const auto presets = std::array{
    Preset{LensPreset::DoubleGauss50, "double_gauss_50"},
    Preset{LensPreset::Wide22, "wide_22"},
    Preset{LensPreset::Telephoto250, "telephoto_250"},
  };
  const auto positions = std::array{
    SunPosition{0.12f, 0.06f, "center"},
    SunPosition{0.35f, 0.2f, "off_axis"},
    SunPosition{0.62f, 0.3f, "edge"},
  };

  for (const auto& preset : presets) {
    const auto system = lens_system(preset.preset);
    for (const auto& position : positions) {
      auto scenario = Scenario{};
      scenario.view.fov_degrees = 50.0f;
      scenario.params = make_params(scenario.view);
      scenario.params.sun_direction = sun_direction_at(position.yaw, position.pitch);
      scenario.params.sun_intensity = 20.0f;
      scenario.params.focal_length_mm = system.focal_length_mm;
      scenario.params.front_radius_mm = system.front_radius_mm;
      scenario.params.stop_radius_mm = lens_stop_radius(system, f_number);
      scenario.params.entrance_pupil_mm = std::abs(system.focal_length_mm) / f_number;
      scenario.params.blade_count = blade_count;
      scenario.params.ghost_intensity = 1.0f;
      scenario.params.starburst_intensity = 1.0f;
      scenario.params.starburst_size = 64.0f;
      scenario.ghosts = build_lens_ghosts(preset.preset, 550.0f);
      scenario.background = 0.05f;
      scenario.psf = psf;
      scenario.psf_size = psf_size;

      const auto added = render_flare(scenario);
      auto rgba = std::vector<u8>(usize(WIDTH) * HEIGHT * 4);
      for (usize index = 0; index < usize(WIDTH) * HEIGHT; index++) {
        for (usize channel = 0; channel < 3; channel++) {
          const auto value = std::max(added.rgb[index * 3 + channel] + scenario.background, 0.0f);
          rgba[index * 4 + channel] = static_cast<u8>(std::lround(srgb_encode(value / (1.0f + value)) * 255.0f));
        }

        rgba[index * 4 + 3] = 255;
      }

      const auto path = directory_path / (std::string(preset.name) + "_" + std::string(position.name) + ".png");
      write_png(path, WIDTH, HEIGHT, rgba);
      const auto moments = measure(added, scenario.params.tan_half_fov);
      std::printf("%s energy %.4f peak %.3f\n", path.filename().string().c_str(), moments.energy.y, moments.max_value);
    }
  }
}
} // namespace ox
