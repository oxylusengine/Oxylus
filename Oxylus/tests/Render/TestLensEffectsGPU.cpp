#include <SDL3/SDL_filesystem.h>
#include <VkBootstrap.h>
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <glm/common.hpp>
#include <glm/geometric.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/packing.hpp>
#include <gtest/gtest.h>
#include <memory>
#include <numeric>
#include <string>
#include <string_view>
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
#include "Render/Lens.hpp"
#include "Render/RenderContext.hpp"
#include "Render/RenderResources.hpp"
#include "Render/RendererInstance.hpp"
#include "Render/Utils/PushConstants.hpp"
#include "Scene/Components.hpp"

namespace ox {
constexpr static auto WIDTH = 1280_u32;
constexpr static auto HEIGHT = 720_u32;
constexpr static auto ASPECT = static_cast<f32>(WIDTH) / static_cast<f32>(HEIGHT);

using Shade = std::function<glm::vec3(glm::vec2 uv)>;

struct Frame {
  std::vector<glm::vec3> pixels = {};

  auto at(glm::vec2 uv) const -> glm::vec3 {
    const auto x = std::min(static_cast<u32>(uv.x * static_cast<f32>(WIDTH)), WIDTH - 1);
    const auto y = std::min(static_cast<u32>(uv.y * static_cast<f32>(HEIGHT)), HEIGHT - 1);
    return pixels[usize(y) * WIDTH + x];
  }

  auto sum() const -> f64 {
    auto total = 0.0;
    for (const auto& pixel : pixels) {
      total += static_cast<f64>(pixel.r + pixel.g + pixel.b);
    }
    return total;
  }
};

struct FrameInfo {
  Shade shade = [](glm::vec2) {
    return glm::vec3(0.0f);
  };
  // device depth of everything, the sun is only visible at 0
  f32 depth = 0.0f;
  std::vector<GPU::LensFlareLight> lights = {};
  option<GPU::LensFlareSettings> flare = nullopt;
  option<GPU::LensDirtSettings> dirt = nullopt;
  option<GPU::LensDistortion> distortion = nullopt;
  f32 streak_length = 0.85f;
  f32 bloom_intensity = 0.0f;
  GPU::TonemapType tonemap = GPU::TonemapType::None;
};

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

// the frame as the passes rendered it, in linear rgb, for a look at what a test sees
static auto dump(const Frame& frame, std::string_view name) -> void {
  const auto* directory = std::getenv("OX_LENS_DUMP");
  if (!directory) {
    return;
  }

  auto file = std::ofstream(std::filesystem::path(directory) / (std::string(name) + ".pfm"), std::ios::binary);
  file << "PF\n" << WIDTH << " " << HEIGHT << "\n-1.0\n";
  for (u32 y = HEIGHT; y-- > 0;) {
    file.write(
      reinterpret_cast<const c8*>(frame.pixels.data() + usize(y) * WIDTH),
      static_cast<std::streamsize>(sizeof(glm::vec3) * WIDTH)
    );
  }
}

static auto flare_settings() -> GPU::LensFlareSettings {
  const auto component = LensFlareComponent{};
  return {
    .extent = {WIDTH / 2, HEIGHT / 2},
    .is_sun_transmission_stale = 1,
    .starburst_radius = component.starburst_size * component.f_number / 5.6f,
    .aperture_blades = component.aperture_blades,
    .aperture_rotation = glm::radians(component.aperture_rotation),
    .aperture_roundness = component.aperture_roundness,
    .dispersion = component.dispersion,
    .halo_radius = component.halo_radius,
  };
}

static auto default_ghosts() -> std::vector<GPU::LensGhost> {
  const auto component = LensFlareComponent{};
  return make_lens_ghosts(component.lens, component.f_number, component.coating_wavelength * 1e-3f);
}

// a ray through the real surfaces, with snell's law and the law of reflection instead of their small angle forms
struct ExactRay {
  glm::dvec2 position = {};
  glm::dvec2 direction = {};
  f64 index = 1.0;
  std::array<f64, 3> stop_heights = {};
  u32 stop_count = 0;
};

static auto cauchy_index(const LensSurface& surface, f64 wavelength) -> f64 {
  if (surface.abbe_number <= 0.0f) {
    return 1.0;
  }

  const auto inverse_square = [](f64 micrometers) {
    return 1.0 / (micrometers * micrometers);
  };
  const auto index = static_cast<f64>(surface.refractive_index);
  const auto slope = (index - 1.0) / static_cast<f64>(surface.abbe_number) /
                     (inverse_square(0.4861) - inverse_square(0.6563));
  return index + slope * (inverse_square(wavelength) - inverse_square(0.5876));
}

static auto exact_trace(LensPreset preset, option<LensGhostPath> path, f64 height, f64 angle) -> ExactRay {
  constexpr auto WAVELENGTH = 0.55;

  const auto surfaces = lens_surfaces(preset);
  auto vertices = std::vector<f64>(surfaces.size());
  for (usize i = 1; i < surfaces.size(); i++) {
    vertices[i] = vertices[i - 1] + static_cast<f64>(surfaces[i - 1].distance_to_next);
  }

  const auto index_behind = [&](usize i) {
    return cauchy_index(surfaces[i], WAVELENGTH);
  };
  const auto index_before = [&](usize i) {
    return i == 0 ? 1.0 : index_behind(i - 1);
  };

  // position is (height, depth along the axis)
  auto ray = ExactRay{.position = {height, 0.0}, .direction = {std::sin(angle), std::cos(angle)}};
  const auto hit = [&](usize i, bool is_reflected, f64 next_index) {
    const auto radius = static_cast<f64>(surfaces[i].radius);
    if (surfaces[i].is_stop()) {
      ray.position += ray.direction * ((vertices[i] - ray.position.y) / ray.direction.y);
      ray.stop_heights[ray.stop_count++] = ray.position.x;
      return;
    }

    const auto center = glm::dvec2(0.0, vertices[i] + radius);
    const auto from_center = ray.position - center;
    const auto b = glm::dot(from_center, ray.direction);
    const auto root = std::sqrt(b * b - (glm::dot(from_center, from_center) - radius * radius));
    for (const auto t : {-b - root, -b + root}) {
      const auto point = ray.position + ray.direction * t;
      if ((point.y - center.y < 0.0) == (radius > 0.0)) {
        ray.position = point;
        break;
      }
    }

    auto normal = (ray.position - center) / radius;
    if (glm::dot(normal, ray.direction) > 0.0) {
      normal = -normal;
    }

    const auto cos_incidence = -glm::dot(normal, ray.direction);
    if (is_reflected) {
      ray.direction += 2.0 * cos_incidence * normal;
      return;
    }

    const auto ratio = ray.index / next_index;
    const auto cos_refracted = std::sqrt(1.0 - ratio * ratio * (1.0 - cos_incidence * cos_incidence));
    ray.direction = ratio * ray.direction + (ratio * cos_incidence - cos_refracted) * normal;
    ray.index = next_index;
  };

  const auto turn = path ? usize(path->second_surface) : surfaces.size();
  for (usize i = 0; i < turn; i++) {
    hit(i, false, index_behind(i));
  }

  if (path) {
    const auto first = usize(path->first_surface);
    hit(turn, true, ray.index);
    for (auto i = turn - 1; i > first; i--) {
      hit(i, false, index_before(i));
    }

    hit(first, true, ray.index);
    for (auto i = first + 1; i < surfaces.size(); i++) {
      hit(i, false, index_behind(i));
    }
  }

  return ray;
}

static auto exact_sensor_height(const ExactRay& ray, f64 sensor) -> f64 {
  return ray.position.x + ray.direction.x * (sensor - ray.position.y) / ray.direction.y;
}

static auto emitter(glm::vec3 position, f32 intensity, f32 range = 0.0f) -> LensFlareEmitter {
  return {.position = position, .color = glm::vec3(intensity), .range = range};
}

static auto test_camera() -> GPU::Camera {
  const auto projection = glm::perspectiveRH_ZO(glm::radians(60.0f), ASPECT, 0.1f, 1000.0f);
  const auto view = glm::lookAtRH(glm::vec3(0.0f), glm::vec3(0.0f, 0.0f, -1.0f), glm::vec3(0.0f, 1.0f, 0.0f));
  return {
    .position = glm::vec4(0.0f),
    .projection = projection,
    .projection_view = projection * view,
    .near_clip = 0.1f,
  };
}

struct LensEffectsGPU : testing::Test {
  struct WorkingDirectory {
    std::filesystem::path previous = std::filesystem::current_path();
    std::filesystem::path temporary = std::filesystem::temp_directory_path() /
                                      ("oxylus-lens-effects-gpu-" +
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

  vkb::Instance instance = {};
  vkb::Device device = {};
  std::unique_ptr<WorkingDirectory> directory = {};
  std::unique_ptr<RenderContext> render = {};
  bool is_device_created = false;

  auto SetUp() -> void override {
    auto builder = vkb::InstanceBuilder{};
    if (std::getenv("OX_LENS_GPU_VALIDATION")) {
      builder.enable_validation_layers().set_debug_callback(
        [](
          VkDebugUtilsMessageSeverityFlagBitsEXT,
          VkDebugUtilsMessageTypeFlagsEXT,
          const VkDebugUtilsMessengerCallbackDataEXT* data,
          void*
        ) -> VkBool32 {
          ADD_FAILURE() << data->pMessage;
          return VK_FALSE;
        }
      );
      builder.set_debug_messenger_severity(
        VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT
      );
      builder.add_validation_feature_enable(VK_VALIDATION_FEATURE_ENABLE_SYNCHRONIZATION_VALIDATION_EXT);
    }
    builder.set_headless().require_api_version(1, 3, 0).enable_extension(VK_KHR_SURFACE_EXTENSION_NAME);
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
    features11.shaderDrawParameters = VK_TRUE;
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
      GTEST_SKIP() << "no Vulkan device supports the lens shaders: " << physical.error().message();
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
      if (
        shader && (shader->module_name.starts_with("lens_") || shader->module_name.starts_with("bloom_") ||
                   shader->module_name == "tonemap")
      ) {
        ASSERT_TRUE(render->create_pipeline(*shader));
      }
    }
    ASSERT_NE(render->pipeline("lens_flare"), vir::PipelineID::Invalid);
    ASSERT_NE(render->pipeline("lens_starburst_bake"), vir::PipelineID::Invalid);
  }

  auto TearDown() -> void override {
    if (render) {
      for (const auto view : views) {
        render->destroy_image_view(view);
      }
      for (const auto image : images) {
        render->destroy_image(image);
      }
      for (const auto& buffer : buffers) {
        render->persistent->deallocate_buffer(buffer);
      }
      render->seal_retirements({});
      render->collect_retired();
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

  auto create_image(this LensEffectsGPU& self, vir::Extent3D extent, vir::Format format, vir::ImageUsageFlags usage)
    -> vir::Image {
    const auto id = self.render->allocate_image({.extent = extent, .format = format, .usage = usage, .name = "test"});
    EXPECT_TRUE(id);
    self.images.push_back(*id);
    return self.render->image(*id);
  }

  auto attachment(this LensEffectsGPU& self, const vir::Image& image, vir::Format format, vir::ImageUsageFlags usage)
    -> std::pair<vir::ImageAttachment, u32> {
    const auto view = self.render->allocate_image_view({
      .image = image.handle,
      .format = format,
      .view_type = vir::ImageViewType::e2D,
      .range = image.subresource_range(),
      .usage = usage,
      .name = "test view",
    });
    EXPECT_TRUE(view);
    self.views.push_back(*view);
    auto result = vir::ImageAttachment::from_image(image, VK_IMAGE_LAYOUT_UNDEFINED);
    result.image_view = self.render->image_view(*view).handle;
    result.view_type = vir::ImageViewType::e2D;
    result.subresource_range = image.subresource_range();
    return {result, SlotMap_decode_id(*view).index};
  }

  auto create_buffer(this LensEffectsGPU& self, std::span<const u8> data, VkBufferUsageFlags usage) -> vir::Buffer {
    const auto buffer = self.render->persistent->allocate_buffer(
      {.size = std::max<u64>(data.size(), 16), .usage = usage, .location = vir::MemoryLocation::CpuToGpu}
    );
    EXPECT_TRUE(buffer);
    EXPECT_TRUE(buffer->write<u8>(0, data));
    EXPECT_TRUE(self.render->persistent->flush_buffer(*buffer));
    self.buffers.push_back(*buffer);
    return *buffer;
  }

  template <typename T>
  auto create_buffer(this LensEffectsGPU& self, std::span<const T> data, VkBufferUsageFlags usage) -> vir::Buffer {
    return self.create_buffer(std::span(reinterpret_cast<const u8*>(data.data()), data.size_bytes()), usage);
  }

  auto bake_dirt(this LensEffectsGPU& self) -> u32 {
    constexpr auto usage = vir::ImageUsageFlags::Sampled | vir::ImageUsageFlags::Storage;
    const auto image = self.create_image({1280, 720, 1}, vir::Format::RGBA8Unorm, usage);
    const auto [mask, index] = self.attachment(image, vir::Format::RGBA8Unorm, usage);
    auto module = vir::Module{};
    const auto baked = RendererInstance::bake_lens_dirt(
      module,
      *self.render,
      module.import_attachment(mask, vir::Access::None)
    );
    module.export_to(baked, vir::Access::FragmentSampled);
    EXPECT_TRUE(self.render->execute_blocking(std::move(module)));
    return index;
  }

  auto bake_starburst(this LensEffectsGPU& self, u32 blade_count, f32 roundness) -> std::pair<vir::Image, u32> {
    constexpr auto usage = vir::ImageUsageFlags::Sampled | vir::ImageUsageFlags::Storage |
                           vir::ImageUsageFlags::TransferSrc | vir::ImageUsageFlags::TransferDst;
    constexpr auto extent = vir::Extent3D{GPU::LENS_STARBURST_SIZE, GPU::LENS_STARBURST_SIZE, 1};
    const auto id = self.render->allocate_image(
      {.extent = extent,
       .format = vir::Format::RGBA16Sfloat,
       .usage = usage,
       .mip_levels = Texture::calculate_mip_count(extent),
       .name = "starburst"}
    );
    EXPECT_TRUE(id);
    self.images.push_back(*id);
    const auto image = self.render->image(*id);
    const auto [starburst, index] = self.attachment(image, vir::Format::RGBA16Sfloat, usage);
    auto module = vir::Module{};
    const auto baked = RendererInstance::bake_lens_starburst(
      module,
      *self.render,
      module.import_attachment(starburst, vir::Access::None),
      blade_count,
      roundness
    );
    module.export_to(baked, vir::Access::FragmentSampled);
    EXPECT_TRUE(self.render->execute_blocking(std::move(module)));
    return {image, index};
  }

  // the top level of the starburst, in linear rgb
  auto read_starburst(this LensEffectsGPU& self, const vir::Image& image) -> std::vector<glm::vec3> {
    constexpr auto SIZE = GPU::LENS_STARBURST_SIZE;
    const auto readback = self.render->persistent->allocate_buffer(
      {.size = usize(SIZE) * SIZE * sizeof(glm::u16vec4),
       .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
       .location = vir::MemoryLocation::GpuToCpu}
    );
    EXPECT_TRUE(readback);
    auto module = vir::Module{};
    const auto downloaded = module.copy_image_to_buffer_region(
      module.mip(module.import_image(image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, vir::Access::FragmentSampled), 0),
      module.import_buffer(*readback, vir::Access::None),
      {.buffer_offset = 0, .image_extent = {SIZE, SIZE, 1}, .mip_level = 0}
    );
    module.export_to(downloaded, vir::Access::HostRead);
    EXPECT_TRUE(self.render->execute_blocking(std::move(module)));
    EXPECT_TRUE(self.render->persistent->invalidate_buffer(*readback));

    auto texels = std::vector<glm::vec3>(usize(SIZE) * SIZE);
    const auto* halves = reinterpret_cast<const glm::u16vec4*>(readback->mapped);
    for (usize index = 0; index < texels.size(); index++) {
      texels[index] = {
        glm::unpackHalf1x16(halves[index].r),
        glm::unpackHalf1x16(halves[index].g),
        glm::unpackHalf1x16(halves[index].b),
      };
    }

    self.render->persistent->deallocate_buffer(*readback);
    return texels;
  }

  auto draw(this LensEffectsGPU& self, const FrameInfo& info) -> Frame {
    auto& render_context = *self.render;
    auto texels = std::vector<glm::u16vec4>(usize(WIDTH) * HEIGHT);
    for (u32 y = 0; y < HEIGHT; y++) {
      for (u32 x = 0; x < WIDTH; x++) {
        const auto uv = (glm::vec2(x, y) + 0.5f) / glm::vec2(WIDTH, HEIGHT);
        const auto color = info.shade(uv);
        texels[usize(y) * WIDTH + x] = {
          glm::packHalf1x16(color.r),
          glm::packHalf1x16(color.g),
          glm::packHalf1x16(color.b),
          glm::packHalf1x16(1.0f),
        };
      }
    }

    const auto readback = render_context.persistent->allocate_buffer(
      {.size = texels.size() * sizeof(glm::u16vec4),
       .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
       .location = vir::MemoryLocation::GpuToCpu}
    );
    EXPECT_TRUE(readback);
    const auto upload = self.create_buffer(std::span<const glm::u16vec4>(texels), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    const auto exposure_data = std::array{0.0f, 1.0f};
    const auto exposure = self.create_buffer(
      std::span<const f32>(exposure_data),
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT
    );
    const auto ghost_data = default_ghosts();
    const auto ghosts = self.create_buffer(
      std::span<const GPU::LensGhost>(ghost_data),
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
    );
    const auto source_data = std::array{GPU::LensFlareSources{}};
    const auto sources = self.create_buffer(
      std::span<const GPU::LensFlareSources>(source_data),
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
    );
    if (info.flare && !self.starburst_index) {
      self.starburst_index = self.bake_starburst(info.flare->aperture_blades, info.flare->aperture_roundness).second;
    }
    auto light_data = info.lights;
    const auto light_count = static_cast<u32>(light_data.size());
    light_data.resize(std::max<usize>(light_data.size(), 1));
    const auto lights = self.create_buffer(
      std::span<const GPU::LensFlareLight>(light_data),
      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
    );
    const auto scene_image = self.create_image(
      {WIDTH, HEIGHT, 1},
      vir::Format::RGBA16Sfloat,
      vir::ImageUsageFlags::Sampled | vir::ImageUsageFlags::TransferDst
    );

    auto shape = FrameShape{};
    shape.display_size = {WIDTH, HEIGHT};
    shape.tonemap = info.tonemap;
    shape.has_bloom = true;
    shape.has_lens_flare = info.flare.has_value();
    shape.has_lens_streak = info.flare.has_value() && info.flare->streak_color != glm::vec3(0.0f);
    shape.has_lens_dirt = info.dirt.has_value();
    if (info.bloom_intensity > 0.0f) {
      shape.scene_flags |= GPU::SceneFlags::HasBloom;
    }
    if (info.flare) {
      shape.scene_flags |= GPU::SceneFlags::HasLensFlare;
    }
    if (info.dirt) {
      shape.scene_flags |= GPU::SceneFlags::HasLensDirt;
    }
    if (info.distortion) {
      shape.scene_flags |= GPU::SceneFlags::HasLensDistortion;
    }

    const auto black = vir::ClearValue::rgba_f32(0.0f, 0.0f, 0.0f, 1.0f);
    auto module = vir::Module{};
    auto prepared = PreparedFrame{};
    auto recording = FrameRecording{.shape = shape, .prepared = prepared};
    recording.values.exposure = module.import_buffer(exposure, vir::Access::HostWrite);
    auto context = PostProcessContext{};
    context.final_attachment = module.copy_buffer_to_image(
      module.import_buffer(upload, vir::Access::HostWrite),
      module.import_image(scene_image, VK_IMAGE_LAYOUT_UNDEFINED, vir::Access::None)
    );
    context.depth_attachment = module.clear(
      module.transient_image({.extent = {WIDTH, HEIGHT, 1}, .format = vir::Format::D32Sfloat, .name = "depth"}),
      vir::ClearValue::depth(info.depth)
    );
    const auto bloom_extent = vir::Extent3D{WIDTH / 2, HEIGHT / 2, 1};
    context.bloom_upsampled_attachment = module.clear(
      module.transient_image(
        {.extent = bloom_extent,
         .format = vir::Format::B10G11R11UfloatPack32,
         .mip_levels = Texture::calculate_mip_count(bloom_extent),
         .name = "bloom"}
      ),
      black
    );
    context.lens_attachment = module.clear(
      module.transient_image({.extent = {1, 1, 1}, .format = vir::Format::B10G11R11UfloatPack32, .name = "no lens"}),
      black
    );
    context.color_grading_lut_attachment = module.clear(
      module.transient_image(
        {.extent = {1, 1, 1},
         .format = vir::Format::RGBA16Sfloat,
         .image_type = vir::ImageType::e3D,
         .view_type = vir::ImageViewType::e3D,
         .name = "no grading"}
      ),
      black
    );
    context.dst_attachment = module.transient_image(
      {.extent = {WIDTH, HEIGHT, 1}, .format = vir::Format::RGBA16Sfloat, .name = "target"}
    );

    RendererInstance::apply_bloom(module, render_context, recording, context);
    if (info.flare) {
      RendererInstance::apply_lens_flare(module, render_context, recording, context);
    }
    if (info.dirt) {
      RendererInstance::apply_lens_dirt(module, render_context, recording, context);
    }
    const auto target = RendererInstance::apply_tonemap(module, render_context, recording, context);
    const auto downloaded = module.copy_image_to_buffer_region(
      target,
      module.import_buffer(*readback, vir::Access::None),
      {.buffer_offset = 0, .image_extent = {WIDTH, HEIGHT, 1}, .mip_level = 0}
    );
    module.export_to(downloaded, vir::Access::HostRead);

    auto program = render_context.compile(std::move(module));
    EXPECT_TRUE(program);
    const auto& variables = prepared.post_process;
    program->set_bytes(
      variables.bloom_prefilter_push,
      PushConstants<f32, f32, f32, vir::Extent3D>(1.0f, 0.125f, 4.0f, bloom_extent)
    );
    program->set_bytes(variables.bloom_radius, 0.75f);
    if (info.flare) {
      auto settings = *info.flare;
      settings.light_count = light_count;
      settings.ghost_count = static_cast<u32>(ghost_data.size());
      settings.starburst_view_index = *self.starburst_index;
      program->set_bytes(variables.lens_flare_push, settings);
      program->set_bytes(variables.lens_streak_length, info.streak_length);
      program->set(variables.lens_flare_instance_count, light_count * (settings.ghost_count + 1));
      program->set(variables.lens_flare_lights, lights);
      program->set(variables.lens_ghosts, ghosts);
      program->set(variables.lens_flare_sources, sources);
    }
    if (info.dirt) {
      program->set_bytes(variables.lens_dirt_push, *info.dirt);
    }
    program->set_bytes(
      variables.tonemap_push,
      PushConstants<GPU::PostProcessSettings, glm::ivec2, f32, GPU::LensDistortion>(
        {},
        {WIDTH, HEIGHT},
        info.bloom_intensity,
        info.distortion.value_or(GPU::LensDistortion{})
      )
    );
    EXPECT_TRUE(render_context.execute_blocking(*program));
    EXPECT_TRUE(render_context.persistent->invalidate_buffer(*readback));

    auto result = Frame{.pixels = std::vector<glm::vec3>(usize(WIDTH) * HEIGHT)};
    const auto* halves = reinterpret_cast<const glm::u16vec4*>(readback->mapped);
    for (usize index = 0; index < result.pixels.size(); index++) {
      result.pixels[index] = {
        glm::unpackHalf1x16(halves[index].r),
        glm::unpackHalf1x16(halves[index].g),
        glm::unpackHalf1x16(halves[index].b),
      };
    }

    render_context.persistent->deallocate_buffer(*readback);
    return result;
  }

  std::vector<ImageID> images = {};
  std::vector<ImageViewID> views = {};
  std::vector<vir::Buffer> buffers = {};
  option<u32> starburst_index = nullopt;
};

constexpr static auto PRESETS = std::array{
  LensPreset::Zoom28,
  LensPreset::DoubleGauss50,
  LensPreset::Wide22,
  LensPreset::Telephoto250,
};

TEST(LensEffects, PresetsHaveTheirFocalLengths) {
  const auto expected = std::array{28.9f, 50.0f, 22.0f, 250.0f};
  for (usize i = 0; i < PRESETS.size(); i++) {
    EXPECT_NEAR(lens_system(PRESETS[i], 5.6f).focal_length, expected[i], expected[i] * 0.03f);
  }
}

TEST(LensEffects, ParaxialTraceMatchesAnExactOne) {
  for (const auto preset : PRESETS) {
    const auto height = 1e-3 * static_cast<f64>(lens_surfaces(preset)[0].half_aperture);
    constexpr auto ANGLE = 1e-4;
    const auto sensor = static_cast<f64>(std::accumulate(
                          lens_surfaces(preset).begin(),
                          lens_surfaces(preset).end(),
                          0.0f,
                          [](f32 total, const LensSurface& surface) { return total + surface.distance_to_next; }
                        )) +
                        trace_lens(preset, 0.55f, nullopt, 1.0, 0.0).sensor_distance;

    auto paths = std::vector<option<LensGhostPath>>{nullopt};
    for (const auto path : lens_ghost_paths(preset)) {
      paths.emplace_back(path);
    }

    for (const auto& path : paths) {
      const auto paraxial = trace_lens(preset, 0.55f, path, height, ANGLE);
      const auto exact = exact_trace(preset, path, height, ANGLE);
      // a ghost focused near the sensor lands close to 0, where it's measured against the light's own image
      const auto image_height = static_cast<f64>(lens_system(preset, 5.6f).focal_length) * ANGLE;
      const auto tolerance = [image_height](f64 value) {
        return 0.01 * std::max(std::abs(value), image_height);
      };
      ASSERT_EQ(paraxial.stop_count, exact.stop_count);
      EXPECT_NEAR(paraxial.sensor_height, exact_sensor_height(exact, sensor), tolerance(paraxial.sensor_height));
      for (u32 stop = 0; stop < exact.stop_count; stop++) {
        EXPECT_NEAR(paraxial.stop_heights[stop], exact.stop_heights[stop], tolerance(paraxial.stop_heights[stop]));
      }
    }
  }
}

TEST(LensEffects, EveryPairOfGlassToAirSurfacesIsAGhost) {
  const auto expected = std::array{231_sz, 28_sz, 45_sz, 6_sz};
  for (usize i = 0; i < PRESETS.size(); i++) {
    EXPECT_EQ(lens_ghost_paths(PRESETS[i]).size(), expected[i]);
  }
}

TEST(LensEffects, GhostsAreUsable) {
  for (const auto preset : PRESETS) {
    const auto ghosts = make_lens_ghosts(preset, 5.6f, 0.55f);
    ASSERT_FALSE(ghosts.empty());
    EXPECT_LE(ghosts.size(), GPU::MAX_LENS_GHOSTS);
    for (const auto& ghost : ghosts) {
      ASSERT_GE(ghost.clip_count, 2u);
      ASSERT_LE(ghost.clip_count, GPU::MAX_LENS_GHOST_CLIPS);
      for (u32 clip = 0; clip < ghost.clip_count; clip++) {
        for (i32 channel = 0; channel < 3; channel++) {
          EXPECT_TRUE(std::isfinite(ghost.clips[clip].offset[channel]));
          EXPECT_GT(std::abs(ghost.clips[clip].radius[channel]), 1e-3f);
        }
      }

      for (i32 channel = 0; channel < 3; channel++) {
        EXPECT_GE(ghost.color[channel], 0.0f);
        EXPECT_LE(ghost.color[channel], 1.0f);
      }
    }
  }
}

TEST(LensEffects, ClosingTheApertureShrinksAndBrightensTheGhosts) {
  const auto path = lens_ghost_paths(LensPreset::Zoom28)[40];
  const auto open = make_lens_ghost(LensPreset::Zoom28, 2.8f, 0.55f, path);
  const auto closed = make_lens_ghost(LensPreset::Zoom28, 11.0f, 0.55f, path);
  EXPECT_LT(std::abs(closed.clips[1].radius.g), std::abs(open.clips[1].radius.g));
  EXPECT_GT(closed.color.r + closed.color.g + closed.color.b, open.color.r + open.color.g + open.color.b);
  EXPECT_LT(lens_system(LensPreset::Zoom28, 11.0f).stop_radius, lens_system(LensPreset::Zoom28, 2.8f).stop_radius);
  // wide open is as far as the stop goes
  EXPECT_EQ(lens_system(LensPreset::Zoom28, 1.0f).stop_radius, lens_system(LensPreset::Zoom28, 1.4f).stop_radius);
}

TEST(LensEffects, CoatingsTintTheGhosts) {
  const auto path = lens_ghost_paths(LensPreset::DoubleGauss50)[3];
  const auto blue = make_lens_ghost(LensPreset::DoubleGauss50, 5.6f, 0.45f, path).color;
  const auto red = make_lens_ghost(LensPreset::DoubleGauss50, 5.6f, 0.65f, path).color;
  // a coating reflects least what it is tuned for
  EXPECT_LT(blue.b / blue.r, red.b / red.r);
}

TEST(LensEffects, SunComesFirstThenTheBrightestLamps) {
  const auto camera = test_camera();
  auto sun = emitter({0.0f, 0.2f, -1.0f}, 10.0f);
  sun.is_sun = true;
  const auto emitters = std::array{
    emitter({0.0f, 0.0f, -10.0f}, 10.0f),
    emitter({0.5f, 0.0f, -2.0f}, 10.0f),
    sun,
    emitter({-0.5f, 0.0f, -4.0f}, 10.0f),
  };
  const auto lights = select_lens_flare_lights(emitters, camera, 2);
  ASSERT_EQ(lights.size(), 3u);
  EXPECT_GT(lights[0].sun_radius, 0.0f);
  EXPECT_GT(lights[1].position.x, 0.0f);
  EXPECT_LT(lights[2].position.x, 0.0f);
}

TEST(LensEffects, LampsOutOfSightOrReachDontFlare) {
  const auto camera = test_camera();
  auto away = emitter({0.0f, 0.0f, -5.0f}, 100.0f);
  away.is_spot = true;
  away.direction = {0.0f, 0.0f, -1.0f};
  away.outer_cone_angle = 0.5f;
  const auto emitters = std::array{
    emitter({0.0f, 0.0f, 5.0f}, 100.0f),
    emitter({0.0f, 0.0f, -0.05f}, 100.0f),
    emitter({0.0f, 0.0f, -20.0f}, 100.0f, 10.0f),
    emitter({0.0f, 0.0f, -5.0f}, 0.0f),
    emitter({20.0f, 0.0f, -5.0f}, 100.0f),
    away,
  };
  EXPECT_TRUE(select_lens_flare_lights(emitters, camera, 8).empty());
}

TEST(LensEffects, LampsFadeOutPastTheEdgeOfTheScreen) {
  const auto camera = test_camera();
  auto brightness = std::vector<f32>{};
  for (const auto x : {0.0f, 5.0f, 5.6f, 6.1f, 6.6f}) {
    const auto emitters = std::array{emitter({x, 0.0f, -5.0f}, 10.0f)};
    const auto lights = select_lens_flare_lights(emitters, camera, 8);
    brightness.push_back(lights.empty() ? 0.0f : lights[0].illuminance.g);
  }

  EXPECT_GT(brightness[0], 0.0f);
  EXPECT_TRUE(std::ranges::is_sorted(brightness, std::greater{}));
  EXPECT_EQ(brightness.back(), 0.0f);
}

TEST(LensEffects, NoDistortionLeavesTheScreenAlone) {
  const auto distortion = make_lens_distortion({.amount = 0.0f}, ASPECT);
  for (const auto uv : {glm::vec2(0.0f), glm::vec2(0.5f), glm::vec2(1.0f, 0.2f)}) {
    EXPECT_LT(glm::length(distort_lens_uv(distortion, uv, ASPECT) - uv), 1e-6f);
  }
}

TEST(LensEffects, CroppedDistortionFillsTheScreenExactly) {
  for (const auto& component : {
         LensDistortionComponent{.amount = 0.3f},
         LensDistortionComponent{.amount = -0.3f},
         LensDistortionComponent{.amount = 0.2f, .edge_amount = -0.3f},
         LensDistortionComponent{.amount = 0.3f, .axis = {1.0f, 0.0f}},
         LensDistortionComponent{.amount = 0.2f, .center = {0.4f, 0.6f}},
       }) {
    for (const auto aspect : {ASPECT, 1.0f, 9.0f / 16.0f}) {
      const auto distortion = make_lens_distortion(component, aspect);
      auto closest = 1.0f;
      for (u32 step = 0; step <= 64; step++) {
        const auto along = static_cast<f32>(step) / 64.0f;
        for (const auto uv :
             {glm::vec2(along, 0.0f), glm::vec2(along, 1.0f), glm::vec2(0.0f, along), glm::vec2(1.0f, along)}) {
          const auto frame = distort_lens_uv(distortion, uv, aspect);
          closest = std::min({closest, frame.x, frame.y, 1.0f - frame.x, 1.0f - frame.y});
        }
      }
      EXPECT_GE(closest, -2e-3f);
      EXPECT_LE(closest, 2e-3f);
    }
  }
}

TEST(LensEffects, ExtremeDistortionNeverFoldsTheFrame) {
  for (const auto amount : {-5.0f, -1.0f, -0.5f, 5.0f}) {
    for (const auto edge : {-5.0f, 0.0f, 5.0f}) {
      const auto distortion = make_lens_distortion({.amount = amount, .edge_amount = edge}, ASPECT);
      auto previous = -1.0f;
      for (u32 step = 0; step <= 64; step++) {
        const auto uv = glm::vec2(0.5f + 0.5f * static_cast<f32>(step) / 64.0f);
        const auto distance = glm::length(distort_lens_uv(distortion, uv, ASPECT) - 0.5f);
        EXPECT_GT(distance, previous) << amount << " " << edge;
        previous = distance;
      }
    }
  }
}

TEST_F(LensEffectsGPU, NothingFlaresInTheDark) {
  auto info = FrameInfo{.flare = flare_settings()};
  info.flare->reflection_intensity = 1.0f;
  info.flare->halo_intensity = 1.0f;
  info.flare->streak_color = glm::vec3(1.0f);
  info.dirt = GPU::LensDirtSettings{.screen_size = {WIDTH, HEIGHT}, .mask_view_index = bake_dirt()};
  for (const auto& pixel : draw(info).pixels) {
    ASSERT_LT(glm::length(pixel), 0.02f);
  }
}

TEST_F(LensEffectsGPU, GhostsMirrorWithTheLight) {
  auto info = FrameInfo{.flare = flare_settings()};
  info.flare->ghost_intensity = 1.0f;
  info.flare->starburst_intensity = 0.0f;
  info.lights.push_back({.position = {-0.45f, 0.3f}, .illuminance = glm::vec3(20.0f)});
  const auto frame = draw(info);
  info.lights[0].position = -info.lights[0].position;
  const auto mirrored = draw(info);

  ASSERT_GT(frame.sum(), 1000.0);
  auto difference = 0.0;
  for (usize index = 0; index < frame.pixels.size(); index++) {
    difference += static_cast<f64>(
      glm::length(frame.pixels[index] - mirrored.pixels[mirrored.pixels.size() - 1 - index])
    );
  }
  // the dither isn't mirrored
  EXPECT_LT(difference / static_cast<f64>(frame.pixels.size()), 0.01);
}

TEST_F(LensEffectsGPU, GeometryHidesALight) {
  auto info = FrameInfo{.flare = flare_settings()};
  info.lights.push_back({.position = {-0.3f, 0.2f}, .depth = 0.5f, .illuminance = glm::vec3(20.0f)});
  info.depth = 0.4f;
  const auto visible = draw(info).sum();
  info.depth = 0.6f;
  const auto hidden = draw(info).sum();
  EXPECT_GT(visible, 1000.0);
  EXPECT_LT(hidden, visible * 0.01);

  // out of sight
  info.depth = 0.0f;
  info.lights[0].position = {1.4f, 0.0f};
  EXPECT_LT(draw(info).sum(), visible * 0.01);
}

TEST_F(LensEffectsGPU, StarburstHasASpikePerBladeEdge) {
  constexpr auto SIZE = GPU::LENS_STARBURST_SIZE;
  const auto texels = read_starburst(bake_starburst(6, 0.0f).first);
  const auto at = [&](f32 radius, f32 degrees) {
    const auto angle = glm::radians(degrees);
    const auto position = (glm::vec2(std::cos(angle), std::sin(angle)) * radius * 0.5f + 0.5f) * static_cast<f32>(SIZE);
    const auto pixel = glm::min(glm::uvec2(position), glm::uvec2(SIZE - 1));
    return texels[usize(pixel.y) * SIZE + pixel.x];
  };

  // spikes run across the blades, through the middle of each edge
  for (const auto radius : {0.2f, 0.5f}) {
    for (const auto degrees : {0.0f, 60.0f, 120.0f}) {
      EXPECT_GT(at(radius, degrees).g, at(radius, degrees + 30.0f).g * 20.0f) << radius << " " << degrees;
      EXPECT_NEAR(at(radius, degrees).g, at(radius, degrees + 180.0f).g, at(radius, degrees).g * 0.05f);
    }
  }
}

TEST_F(LensEffectsGPU, StarburstSpikesFadeSmoothly) {
  constexpr auto SIZE = GPU::LENS_STARBURST_SIZE;
  const auto texels = read_starburst(bake_starburst(6, 0.0f).first);
  // sampling a few wavelengths left dotted spikes, a smooth one only falls off away from its middle
  auto previous = std::numeric_limits<f32>::max();
  auto rises = 0;
  for (auto x = SIZE / 2 + SIZE / 16; x < SIZE - SIZE / 8; x++) {
    const auto value = texels[usize(SIZE / 2) * SIZE + x].g;
    rises += value > previous * 1.02f ? 1 : 0;
    previous = value;
  }

  EXPECT_LE(rises, 2);
}

TEST_F(LensEffectsGPU, StarburstSitsOnTheLight) {
  auto info = FrameInfo{.flare = flare_settings()};
  info.flare->ghost_intensity = 0.0f;
  info.flare->aperture_rotation = 0.0f;
  info.lights.push_back({.position = {-0.5f, -0.4f}, .illuminance = glm::vec3(5.0f)});
  const auto frame = draw(info);
  // along a spike
  EXPECT_GT(frame.at({0.25f + 0.08f / ASPECT, 0.3f}).g, 0.05f);
  EXPECT_LT(frame.at({0.75f, 0.7f}).g, 0.02f);
}

// a bright disc in a dimmer sky, with fog in front of it
static auto sun_in_fog(glm::vec2 uv, f32 fog) -> glm::vec3 {
  const auto distance = glm::length((uv - glm::vec2(0.3f, 0.4f)) * glm::vec2(ASPECT, 1.0f));
  const auto sky = glm::vec3(0.3f, 0.4f, 0.6f);
  return glm::mix(distance < 0.012f ? sky * 21.0f : sky, glm::vec3(0.5f), fog);
}

TEST_F(LensEffectsGPU, FogInFrontOfTheSunDimsItsFlare) {
  auto info = FrameInfo{.flare = flare_settings()};
  info.lights.push_back(
    {.position = {-0.4f, -0.2f}, .sun_radius = 0.012f * 2.0f, .illuminance = glm::vec3(2.0f), .sun_contrast = 20.0f}
  );
  auto sums = std::vector<f64>{};
  for (const auto fog : {0.0f, 0.8f, 0.97f}) {
    info.shade = [fog](glm::vec2 uv) {
      return sun_in_fog(uv, fog);
    };
    const auto plain = [&] {
      auto bare = info;
      bare.flare = nullopt;
      return draw(bare).sum();
    }();
    sums.push_back(draw(info).sum() - plain);
  }

  EXPECT_GT(sums[0], 1000.0);
  EXPECT_LT(sums[1], sums[0] * 0.7);
  EXPECT_LT(sums[2], sums[0] * 0.2);
}

TEST_F(LensEffectsGPU, StreakOnlySpreadsSideways) {
  auto info = FrameInfo{.flare = flare_settings()};
  info.shade = [](glm::vec2 uv) {
    return glm::length((uv - 0.5f) * glm::vec2(ASPECT, 1.0f)) < 0.02f ? glm::vec3(60.0f) : glm::vec3(0.0f);
  };
  info.flare->streak_color = glm::vec3(1.0f);
  info.streak_length = 0.9f;
  const auto frame = draw(info);
  EXPECT_GT(frame.at({0.3f, 0.5f}).g, 0.03f);
  EXPECT_GT(frame.at({0.7f, 0.5f}).g, 0.03f);
  EXPECT_LT(frame.at({0.5f, 0.2f}).g, 0.01f);
}

TEST_F(LensEffectsGPU, DirtNeedsLightAndFollowsItsTint) {
  auto info = FrameInfo{};
  info.shade = [](glm::vec2 uv) {
    return uv.x < 0.5f ? glm::vec3(3.0f) : glm::vec3(0.0f);
  };
  info.dirt = GPU::LensDirtSettings{
    .screen_size = {WIDTH, HEIGHT},
    .tint = {0.0f, 1.0f, 0.0f},
    .mask_view_index = bake_dirt(),
  };
  const auto frame = draw(info);
  auto lit = glm::vec3(0.0f);
  auto dark = glm::vec3(0.0f);
  for (u32 y = 0; y < HEIGHT; y++) {
    for (u32 x = 0; x < WIDTH / 4; x++) {
      lit += frame.pixels[usize(y) * WIDTH + x] - 3.0f;
      dark += frame.pixels[usize(y) * WIDTH + (WIDTH - 1 - x)];
    }
  }
  EXPECT_GT(lit.g, 1000.0f);
  EXPECT_LT(std::abs(lit.r), lit.g * 0.1f);
  EXPECT_LT(dark.g, lit.g * 0.1f);
}

TEST_F(LensEffectsGPU, ShaderDistortsLikeTheCpu) {
  auto info = FrameInfo{};
  info.shade = [](glm::vec2 uv) {
    return glm::vec3(uv, 0.5f);
  };
  for (const auto& component : {
         LensDistortionComponent{.amount = 0.25f, .edge_amount = 0.1f},
         LensDistortionComponent{.amount = -0.25f},
         LensDistortionComponent{.amount = 0.2f, .axis = {1.0f, 0.3f}, .center = {0.4f, 0.55f}},
       }) {
    info.distortion = make_lens_distortion(component, ASPECT);
    const auto frame = draw(info);
    for (u32 y = 40; y < HEIGHT; y += 80) {
      for (u32 x = 40; x < WIDTH; x += 80) {
        const auto uv = (glm::vec2(x, y) + 0.5f) / glm::vec2(WIDTH, HEIGHT);
        const auto expected = distort_lens_uv(*info.distortion, uv, ASPECT);
        const auto color = frame.pixels[usize(y) * WIDTH + x];
        ASSERT_NEAR(color.r, expected.x, 0.015f);
        ASSERT_NEAR(color.g, expected.y, 0.015f);
      }
    }
  }
}

TEST_F(LensEffectsGPU, UncroppedBarrelEndsInBlack) {
  auto info = FrameInfo{};
  info.shade = [](glm::vec2) {
    return glm::vec3(0.5f);
  };
  info.distortion = make_lens_distortion({.amount = 0.4f, .crop = 0.0f}, ASPECT);
  const auto frame = draw(info);
  EXPECT_LT(frame.at({0.005f, 0.005f}).g, 0.01f);
  EXPECT_NEAR(frame.at({0.5f, 0.5f}).g, 0.5f, 0.01f);
}

// dusk over a dark ground, with a sun and a row of lamps
static auto evening(glm::vec2 uv, glm::vec2 sun) -> glm::vec3 {
  if (uv.y > 0.72f) {
    auto ground = glm::vec3(0.012f, 0.014f, 0.018f) * (1.0f + uv.y);
    for (const auto x : {0.12f, 0.3f, 0.52f, 0.86f}) {
      if (std::abs(uv.x - x) < 0.004f && std::abs(uv.y - 0.8f) < 0.012f) {
        ground = glm::vec3(60.0f, 34.0f, 12.0f);
      }
    }
    return ground;
  }

  const auto sky = glm::mix(glm::vec3(0.05f, 0.09f, 0.2f), glm::vec3(0.35f, 0.2f, 0.13f), uv.y / 0.72f);
  const auto distance = glm::length((uv - sun) * glm::vec2(ASPECT, 1.0f));
  return sky + (distance < 0.011f ? glm::vec3(900.0f, 700.0f, 450.0f)
                                  : glm::vec3(0.4f, 0.25f, 0.12f) * std::exp(-distance * 7.0f));
}

TEST_F(LensEffectsGPU, Look) {
  if (!std::getenv("OX_LENS_DUMP")) {
    GTEST_SKIP() << "set OX_LENS_DUMP to a directory to render these";
  }

  const auto mask = bake_dirt();
  for (const auto sun : {glm::vec2(0.3f, 0.3f), glm::vec2(0.62f, 0.4f), glm::vec2(0.06f, 0.12f)}) {
    auto info = FrameInfo{.tonemap = GPU::TonemapType::AgX};
    info.shade = [sun](glm::vec2 uv) {
      return evening(uv, sun);
    };
    info.bloom_intensity = 0.1f;
    info.lights.push_back({.position = sun * 2.0f - 1.0f, .illuminance = glm::vec3(10.0f, 7.8f, 5.5f)});
    const auto suffix = std::to_string(static_cast<i32>(sun.x * 100.0f));
    dump(draw(info), "base_" + suffix);

    const auto component = LensFlareComponent{};
    info.flare = flare_settings();
    info.flare->ghost_intensity = component.ghost_intensity;
    info.flare->starburst_intensity = component.starburst_intensity;
    dump(draw(info), "ghosts_" + suffix);

    info.flare->reflection_intensity = component.reflection_intensity;
    info.flare->halo_intensity = component.halo_intensity;
    dump(draw(info), "flare_" + suffix);

    info.flare->streak_color = component.streak_color * 0.5f;
    dump(draw(info), "streak_" + suffix);

    info.flare->streak_color = {};
    info.dirt = GPU::LensDirtSettings{.screen_size = {WIDTH, HEIGHT}, .mask_view_index = mask};
    dump(draw(info), "dirt_" + suffix);
  }

  auto info = FrameInfo{};
  info.shade = [](glm::vec2) {
    return glm::vec3(3.0f);
  };
  info.dirt = GPU::LensDirtSettings{.screen_size = {WIDTH, HEIGHT}, .mask_view_index = mask};
  auto lit_mask = draw(info);
  for (auto& pixel : lit_mask.pixels) {
    pixel = (pixel - 3.0f) / 6.0f;
  }
  dump(lit_mask, "mask");

  info = {};
  info.shade = [](glm::vec2 uv) {
    const auto cell = glm::fract(uv * glm::vec2(16.0f, 9.0f));
    const auto is_line = cell.x < 0.04f || cell.y < 0.04f;
    return glm::vec3(uv, 0.3f) * (is_line ? 0.1f : 0.7f);
  };
  for (const auto amount : {0.25f, -0.25f}) {
    info.distortion = make_lens_distortion({.amount = amount}, ASPECT);
    dump(draw(info), amount > 0.0f ? "barrel" : "pincushion");
  }
}
} // namespace ox
