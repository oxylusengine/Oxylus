#include "Render/RenderContext.hpp"

#include <VkBootstrap.h>
#include <algorithm>
#include <array>
#include <gir/vulkan.hpp>
#include <mutex>
#include <ranges>
#include <tuple>
#include <utility>

#include "Asset/AssetFile.hpp"
#include "Core/App.hpp"
#include "Core/Enum.hpp"
#include "Core/Version.hpp"
#include "Memory/Stack.hpp"
#include "Render/GpuProfiler.hpp"
#include "Render/Window.hpp"
#include "Utils/Log.hpp"

namespace ox {
constexpr static auto BINDLESS_SET_INDEX = 1_u32;
// where in a buffer Vulkan lets a structure start
constexpr static auto STRUCTURE_ALIGNMENT = 256_u64;

struct RenderDevice {
  const Window* window = nullptr;
  vkb::Instance instance = {};
  vkb::PhysicalDevice physical = {};
  vkb::Device device = {};
  vkb::DispatchTable table = {};
  vkb::Swapchain swapchain = {};
  VkSurfaceKHR surface = VK_NULL_HANDLE;

  VkDescriptorPool descriptor_pool = VK_NULL_HANDLE;
  VkDescriptorSetLayout descriptor_layout = VK_NULL_HANDLE;
  VkDescriptorSet descriptor_set = VK_NULL_HANDLE;
  // by DescriptorTable binding
  std::array<u32, 3> descriptor_counts = {};
#if defined(TRACY_ENABLE)
  std::unique_ptr<GpuProfiler> profiler = {};
#endif
};

static auto debug_callback(
  VkDebugUtilsMessageSeverityFlagBitsEXT severity,
  VkDebugUtilsMessageTypeFlagsEXT,
  const VkDebugUtilsMessengerCallbackDataEXT* data,
  void*
) -> VkBool32 {
  if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
    OX_LOG_ERROR("Vulkan [{}] {}: {}", data->messageIdNumber, data->pMessageIdName, data->pMessage);
  } else if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT) {
    OX_LOG_WARN("Vulkan [{}] {}: {}", data->messageIdNumber, data->pMessageIdName, data->pMessage);
  } else {
    OX_LOG_DEBUG("Vulkan [{}] {}: {}", data->messageIdNumber, data->pMessageIdName, data->pMessage);
  }
  return VK_FALSE;
}

template <typename T>
static auto query_device_feature(const vkb::Instance& instance, VkPhysicalDevice physical_device, VkStructureType type)
  -> T {
  T feature = {};
  feature.sType = type;

  const auto get_features_2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
    instance.fp_vkGetInstanceProcAddr(instance.instance, "vkGetPhysicalDeviceFeatures2")
  );
  if (!get_features_2) {
    return feature;
  }

  VkPhysicalDeviceFeatures2 features_2 = {};
  features_2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  features_2.pNext = &feature;
  get_features_2(physical_device, &features_2);

  return feature;
}

static auto query_device_features(const vkb::Instance& instance, VkPhysicalDevice physical_device)
  -> VkPhysicalDeviceFeatures {
  const auto get_features_2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
    instance.fp_vkGetInstanceProcAddr(instance.instance, "vkGetPhysicalDeviceFeatures2")
  );
  if (get_features_2 == nullptr) {
    return {};
  }

  auto features_2 = VkPhysicalDeviceFeatures2{};
  features_2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  get_features_2(physical_device, &features_2);
  return features_2.features;
}

template <typename T>
static auto query_device_property(const vkb::Instance& instance, VkPhysicalDevice physical_device, VkStructureType type)
  -> T {
  T property = {};
  property.sType = type;

  const auto get_properties_2 = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
    instance.fp_vkGetInstanceProcAddr(instance.instance, "vkGetPhysicalDeviceProperties2")
  );
  if (!get_properties_2) {
    return property;
  }

  VkPhysicalDeviceProperties2 properties_2 = {};
  properties_2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
  properties_2.pNext = &property;
  get_properties_2(physical_device, &properties_2);

  return property;
}

static auto supports_optimal_format_features(
  const vkb::Instance& instance,
  VkPhysicalDevice physical_device,
  VkFormat format,
  VkFormatFeatureFlags required_features
) -> bool {
  const auto get_format_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties>(
    instance.fp_vkGetInstanceProcAddr(instance.instance, "vkGetPhysicalDeviceFormatProperties")
  );
  if (get_format_properties == nullptr) {
    return false;
  }

  auto properties = VkFormatProperties{};
  get_format_properties(physical_device, format, &properties);
  return (properties.optimalTilingFeatures & required_features) == required_features;
}

static auto missing_shader_feature(RenderContext::Feature device_features, ShaderFeatureFlag required)
  -> std::string_view {
  if ((required & ShaderFeatureFlag::MeshShaders) && !(device_features & RenderContext::Feature::MeshShaders)) {
    return "mesh shader";
  }
  if ((required & ShaderFeatureFlag::RayTracing) && !(device_features & RenderContext::Feature::RayTracing)) {
    return "ray tracing";
  }
  if (
    (required & ShaderFeatureFlag::RayTracingPipeline) &&
    !(device_features & RenderContext::Feature::RayTracingPipeline)
  ) {
    return "ray tracing pipeline";
  }

  return {};
}

static auto to_gir_stage(ShaderStage stage) -> gir::ShaderStage {
  switch (stage) {
    case ShaderStage::Vertex       : return gir::ShaderStage::Vertex;
    case ShaderStage::Hull         : return gir::ShaderStage::TessellationControl;
    case ShaderStage::Domain       : return gir::ShaderStage::TessellationEvaluation;
    case ShaderStage::Geometry     : return gir::ShaderStage::Geometry;
    case ShaderStage::Fragment     : return gir::ShaderStage::Fragment;
    case ShaderStage::Compute      : return gir::ShaderStage::Compute;
    case ShaderStage::RayGeneration: return gir::ShaderStage::RayGeneration;
    case ShaderStage::Intersection : return gir::ShaderStage::Intersection;
    case ShaderStage::AnyHit       : return gir::ShaderStage::AnyHit;
    case ShaderStage::ClosestHit   : return gir::ShaderStage::ClosestHit;
    case ShaderStage::Miss         : return gir::ShaderStage::Miss;
    case ShaderStage::Callable     : return gir::ShaderStage::Callable;
    case ShaderStage::Mesh         : return gir::ShaderStage::Mesh;
    case ShaderStage::Amplification: return gir::ShaderStage::Task;
    case ShaderStage::None         : break;
  }

  return gir::ShaderStage::None;
}

static auto to_gir_descriptor_type(VkDescriptorType type) -> option<gir::DescriptorType> {
  switch (type) {
    case VK_DESCRIPTOR_TYPE_SAMPLER                   : return gir::DescriptorType::Sampler;
    case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER    : return gir::DescriptorType::CombinedImageSampler;
    case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE             : return gir::DescriptorType::SampledImage;
    case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE             : return gir::DescriptorType::StorageImage;
    case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER      : return gir::DescriptorType::UniformTexelBuffer;
    case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER      : return gir::DescriptorType::StorageTexelBuffer;
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER            : return gir::DescriptorType::UniformBuffer;
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER            : return gir::DescriptorType::StorageBuffer;
    case VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT          : return gir::DescriptorType::InputAttachment;
    case VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR: return gir::DescriptorType::AccelerationStructure;
    default                                           : return nullopt;
  }
}

static auto to_gir_descriptor_usage(DescriptorUsage usage) -> gir::DescriptorUsage {
  switch (usage) {
    case DescriptorUsage::None                 : return gir::DescriptorUsage::None;
    case DescriptorUsage::Read                 : return gir::DescriptorUsage::Read;
    case DescriptorUsage::ReadWrite            : return gir::DescriptorUsage::ReadWrite;
    case DescriptorUsage::Sampled              : return gir::DescriptorUsage::Sampled;
    case DescriptorUsage::Uniform              : return gir::DescriptorUsage::Uniform;
    case DescriptorUsage::AccelerationStructure: return gir::DescriptorUsage::AccelerationStructure;
    case DescriptorUsage::InputAttachment      : return gir::DescriptorUsage::InputAttachment;
  }

  return gir::DescriptorUsage::None;
}

// the arrays live in `stack`
static auto to_gir_reflection(
  memory::ScopedStack& stack,
  const gir::vulkan::VulkanContext& vulkan,
  gir::ShaderStage stage,
  const ShaderLayout& layout
) -> option<gir::ShaderReflection> {
  auto bindings = stack.alloc<gir::DescriptorBinding>(layout.bindings.size());
  for (usize i = 0; i < bindings.size(); i++) {
    const auto& source = layout.bindings[i];
    const auto type = to_gir_descriptor_type(source.descriptor_type);
    if (!type) {
      return nullopt;
    }

    bindings[i] = {
      .set = source.set,
      .binding = source.binding,
      .descriptor_type = *type,
      .count = source.count,
      .is_variable_count = source.is_variable_count,
      .usage = to_gir_descriptor_usage(source.usage),
    };
  }

  auto vertex_inputs = stack.alloc<gir::VertexInput>(layout.vertex_inputs.size());
  for (usize i = 0; i < vertex_inputs.size(); i++) {
    const auto& source = layout.vertex_inputs[i];
    const auto format = vulkan.to_format(source.format);
    if (!format) {
      return nullopt;
    }

    vertex_inputs[i] = {.location = source.location, .format = *format};
  }

  auto reflection = gir::ShaderReflection{
    .bindings = bindings,
    .push_constant_offset = layout.push_constant_offset,
    .push_constant_size = layout.push_constant_size,
    .vertex_inputs = vertex_inputs,
  };
  // the pack stores 1x1x1 for stages without a local size, which gir takes for a mistake
  constexpr auto sized_stages = gir::ShaderStage::Compute | gir::ShaderStage::Task | gir::ShaderStage::Mesh;
  if (gir::contains(sized_stages, stage)) {
    reflection.local_size = layout.local_size;
  }

  return reflection;
}

// a group of its own for every raygen, miss and callable shader, and one hit group out of the hit shaders. Empty for
// anything but ray tracing. gir numbers each kind of group on its own, so their order doesn't matter
static auto make_shader_groups(memory::ScopedStack& stack, std::span<const gir::ShaderInfo> shaders)
  -> std::span<const gir::ShaderGroup> {
  auto groups = stack.alloc<gir::ShaderGroup>(shaders.size() + 1);
  auto group_count = 0_sz;
  auto hit_group = gir::ShaderGroup{.type = gir::ShaderGroupType::TrianglesHit};
  auto has_hit_group = false;
  for (u32 i = 0; i < shaders.size(); i++) {
    switch (shaders[i].stage) {
      case gir::ShaderStage::RayGeneration:
      case gir::ShaderStage::Miss         :
      case gir::ShaderStage::Callable     : groups[group_count++] = {.general = i}; break;
      case gir::ShaderStage::ClosestHit:
        hit_group.closest_hit = i;
        has_hit_group = true;
        break;
      case gir::ShaderStage::AnyHit:
        hit_group.any_hit = i;
        has_hit_group = true;
        break;
      case gir::ShaderStage::Intersection:
        hit_group.type = gir::ShaderGroupType::ProceduralHit;
        hit_group.intersection = i;
        has_hit_group = true;
        break;
      default: break;
    }
  }

  if (has_hit_group) {
    groups[group_count++] = hit_group;
  }

  return groups.first(group_count);
}

static auto to_vk_view_type(gir::ImageViewType view_type, const gir::Image& image) -> VkImageViewType {
  if (view_type == gir::ImageViewType::Auto) {
    view_type = image.view_type;
  }

  switch (view_type) {
    case gir::ImageViewType::e1D      : return VK_IMAGE_VIEW_TYPE_1D;
    case gir::ImageViewType::e2D      : return VK_IMAGE_VIEW_TYPE_2D;
    case gir::ImageViewType::e3D      : return VK_IMAGE_VIEW_TYPE_3D;
    case gir::ImageViewType::Cube     : return VK_IMAGE_VIEW_TYPE_CUBE;
    case gir::ImageViewType::e1DArray : return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
    case gir::ImageViewType::e2DArray : return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case gir::ImageViewType::CubeArray: return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    case gir::ImageViewType::Auto     : break;
  }

  const auto is_array = image.layer_count > 1;
  switch (image.image_type) {
    case gir::ImageType::e1D: return is_array ? VK_IMAGE_VIEW_TYPE_1D_ARRAY : VK_IMAGE_VIEW_TYPE_1D;
    case gir::ImageType::e3D: return VK_IMAGE_VIEW_TYPE_3D;
    default                 : return is_array ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D;
  }
}

// a shader reads one aspect, so the stencil of a depth format is left out
static auto shader_aspect(gir::Format format) -> VkImageAspectFlags {
  switch (format) {
    case gir::Format::D16Unorm      :
    case gir::Format::D24Plus       :
    case gir::Format::D24PlusS8Uint :
    case gir::Format::D32Float      :
    case gir::Format::D32FloatS8Uint: return VK_IMAGE_ASPECT_DEPTH_BIT;
    case gir::Format::S8Uint        : return VK_IMAGE_ASPECT_STENCIL_BIT;
    default                         : return VK_IMAGE_ASPECT_COLOR_BIT;
  }
}

// an image and a buffer may have the same handle
static auto upload_target_key(const PendingUpload& upload) -> std::tuple<usize, u64, u64> {
  if (const auto* buffer = std::get_if<gir::Buffer>(&upload.target)) {
    return {upload.target.index(), buffer->external.handle, buffer->offset};
  }

  return {upload.target.index(), std::get<gir::Image>(upload.target).external.handle, 0};
}

// imports the target, records what the upload does to it and returns it
static auto record_upload(gir::Module& module, const PendingUpload& upload) -> gir::ValueId {
  if (const auto* buffer = std::get_if<gir::Buffer>(&upload.target)) {
    const auto target = module.import_buffer(*buffer, upload.last_access);
    const auto staging = module.import_buffer(upload.staging, gir::Access::HostWrite);
    for (const auto& region : upload.buffer_regions) {
      module.copy_buffer(staging, target, region);
    }

    return target;
  }

  const auto& image = std::get<gir::Image>(upload.target);
  const auto target = module.import_image(image, upload.last_access);
  if (upload.clear) {
    module.clear(target, *upload.clear);
  }

  if (!upload.staging.is_null()) {
    const auto staging = module.import_buffer(upload.staging, gir::Access::HostWrite);
    for (const auto& region : upload.image_regions) {
      module.copy_buffer_to_image_region(staging, target, region);
    }
  }

  if (upload.generate_mips_from) {
    module.generate_mips(target, *upload.generate_mips_from, image.level_count - *upload.generate_mips_from);
  }

  return target;
}

RenderContext::RenderContext() : render_device(std::make_unique<RenderDevice>()) {}

RenderContext::~RenderContext() { destroy_context(); }

auto RenderContext::create_context(this RenderContext& self, const Window& window, bool vulkan_validation_layers)
  -> void {
  ZoneScoped;

  self.render_device->window = &window;
  self.create_device(window, vulkan_validation_layers);
  self.create_gir();
  self.create_bindless_set();

  const auto subscribed = App::get_event_system().subscribe<WindowResizeEvent>(
    [&self](const WindowResizeEvent&) -> void { self.is_swapchain_stale = true; }
  );
  if (!subscribed) {
    OX_LOG_ERROR("failed to subscribe to window resize");
  }

  OX_LOG_INFO("render context initialized on {}", self.device_name);
}

auto RenderContext::create_device(this RenderContext& self, const Window& window, bool vulkan_validation_layers)
  -> void {
  ZoneScoped;

  const auto& build_info = engine_build_info();
  vkb::InstanceBuilder builder;
  builder //
    .set_app_name("Oxylus App")
    .set_engine_name("Oxylus")
    .set_engine_version(build_info.major, build_info.minor, build_info.patch)
    .require_api_version(1, 3, 0)
    .set_app_version(0, 1, 0);

  if (vulkan_validation_layers) {
    OX_LOG_INFO("Enabled vulkan validation layers.");
    builder.request_validation_layers();
  }

  // whatever the video driver needs, including VK_EXT_headless_surface under SDL's offscreen driver
  for (const auto* extension : window.get_vulkan_instance_extensions()) {
    builder.enable_extension(extension);
  }

  builder.enable_extension(VK_KHR_SURFACE_EXTENSION_NAME)
    .enable_extension(VK_KHR_GET_PHYSICAL_DEVICE_PROPERTIES_2_EXTENSION_NAME)
    .set_debug_callback(
      [](
        const VkDebugUtilsMessageSeverityFlagBitsEXT messageSeverity,
        const VkDebugUtilsMessageTypeFlagsEXT messageType,
        const VkDebugUtilsMessengerCallbackDataEXT* pCallbackData,
        void* pUserData
      ) -> VkBool32 { return debug_callback(messageSeverity, messageType, pCallbackData, pUserData); }
    );

  auto inst_ret = builder.build();
  if (!inst_ret) {
    OX_LOG_ERROR(
      "Couldn't initialize the instance! Make sure your GPU drivers are up to date and it supports Vulkan 1.3"
    );
  }

  self.render_device->instance = inst_ret.value();
  auto instance = self.render_device->instance.instance;
  vkb::PhysicalDeviceSelector selector{self.render_device->instance};
  self.render_device->surface = window.get_surface(instance);
  selector //
    .set_surface(self.render_device->surface)
    .set_minimum_version(1, 3)
    .disable_portability_subset();
#ifdef OX_USE_LLVMPIPE
  selector.prefer_gpu_device_type(vkb::PreferredDeviceType::cpu);
  selector.allow_any_gpu_device_type(false);
#else
  selector.prefer_gpu_device_type(vkb::PreferredDeviceType::discrete);
#endif

  selector.add_required_extension(VK_KHR_SWAPCHAIN_EXTENSION_NAME)
    .add_required_extension(VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME)
#ifndef OX_PLATFORM_MACOSX
    .add_required_extension(VK_EXT_SHADER_IMAGE_ATOMIC_INT64_EXTENSION_NAME)
#endif
    .add_required_extension(VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME);

  if (auto phys_ret = selector.select(); !phys_ret) {
    OX_LOG_FATAL("{}", phys_ret.full_error().type.message());
  } else {
    self.render_device->physical = phys_ret.value();
    self.device_name = phys_ret.value().name;
    self.device_api_version = phys_ret.value().properties.apiVersion;
  }

  self.physical_device = self.render_device->physical.physical_device;

  const auto vk10_supported = query_device_features(self.render_device->instance, self.physical_device);
  if (!vk10_supported.shaderStorageImageExtendedFormats) {
    OX_LOG_FATAL(
      "The selected device does not support shaderStorageImageExtendedFormats, which is required by the renderer."
    );
  }

  if (!vk10_supported.independentBlend) {
    OX_LOG_FATAL("The selected device does not support independentBlend, which is required by the renderer.");
  }

  constexpr auto sampled_color = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
  constexpr auto sampled_storage = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
  constexpr auto sampled_storage_color = sampled_storage | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT;
  const auto require_format = [&](VkFormat format, VkFormatFeatureFlags features, std::string_view name) {
    if (!supports_optimal_format_features(self.render_device->instance, self.physical_device, format, features)) {
      OX_LOG_FATAL("The selected device does not support the required sampled/color/storage usage for {}.", name);
    }
  };
  require_format(VK_FORMAT_R8G8B8A8_SNORM, sampled_color, "R8G8B8A8_SNORM normals");
  require_format(VK_FORMAT_R16G16B16A16_SFLOAT, sampled_storage_color, "R16G16B16A16_SFLOAT SSSR normals and history");
  require_format(VK_FORMAT_R8G8_UNORM, sampled_storage_color, "R8G8_UNORM material and shadow targets");
  require_format(VK_FORMAT_R8_UNORM, sampled_storage, "R8_UNORM ambient occlusion");
  require_format(
    VK_FORMAT_B10G11R11_UFLOAT_PACK32,
    sampled_storage_color,
    "B10G11R11_UFLOAT_PACK32 HDR and bloom targets"
  );

  const auto vk12_supported = query_device_feature<VkPhysicalDeviceVulkan12Features>(
    self.render_device->instance,
    self.physical_device,
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES
  );
  if (!vk12_supported.drawIndirectCount) {
    OX_LOG_FATAL("The selected device does not support drawIndirectCount, which is required by the renderer.");
  }
  VkPhysicalDeviceMeshShaderFeaturesEXT mesh_shader_features = {};
  mesh_shader_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT;
  if (self.render_device->physical.is_extension_present(VK_EXT_MESH_SHADER_EXTENSION_NAME)) {
    const auto supported = query_device_feature<VkPhysicalDeviceMeshShaderFeaturesEXT>(
      self.render_device->instance,
      self.physical_device,
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT
    );
    if (supported.meshShader && supported.taskShader) {
      self.render_device->physical.enable_extension_if_present(VK_EXT_MESH_SHADER_EXTENSION_NAME);
      mesh_shader_features.meshShader = true;
      mesh_shader_features.taskShader = true;
      self.features |= RenderContext::Feature::MeshShaders;
    } else {
      OX_LOG_WARN(
        "{} is present but meshShader({}) and taskShader({}) are not both supported; mesh shading is disabled.",
        VK_EXT_MESH_SHADER_EXTENSION_NAME,
        static_cast<bool>(supported.meshShader),
        static_cast<bool>(supported.taskShader)
      );
    }
  }

  VkPhysicalDeviceAccelerationStructureFeaturesKHR acceleration_structure_features = {};
  acceleration_structure_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR;
  VkPhysicalDeviceRayQueryFeaturesKHR ray_query_features = {};
  ray_query_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR;
  VkPhysicalDeviceRayTracingPipelineFeaturesKHR ray_tracing_pipeline_features = {};
  ray_tracing_pipeline_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR;
  if (
    self.render_device->physical.is_extension_present(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
    self.render_device->physical.is_extension_present(VK_KHR_RAY_QUERY_EXTENSION_NAME) &&
    self.render_device->physical.is_extension_present(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME)
  ) {
    const auto as_supported = query_device_feature<VkPhysicalDeviceAccelerationStructureFeaturesKHR>(
      self.render_device->instance,
      self.physical_device,
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR
    );
    const auto ray_query_supported = query_device_feature<VkPhysicalDeviceRayQueryFeaturesKHR>(
      self.render_device->instance,
      self.physical_device,
      VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR
    );
    if (as_supported.accelerationStructure && ray_query_supported.rayQuery) {
      self.render_device->physical.enable_extension_if_present(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
      self.render_device->physical.enable_extension_if_present(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
      self.render_device->physical.enable_extension_if_present(VK_KHR_RAY_QUERY_EXTENSION_NAME);
      acceleration_structure_features.accelerationStructure = true;
      ray_query_features.rayQuery = true;
      self.features |= RenderContext::Feature::RayTracing;

      if (self.render_device->physical.is_extension_present(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME)) {
        const auto pipeline_supported = query_device_feature<VkPhysicalDeviceRayTracingPipelineFeaturesKHR>(
          self.render_device->instance,
          self.physical_device,
          VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_TRACING_PIPELINE_FEATURES_KHR
        );
        if (pipeline_supported.rayTracingPipeline) {
          self.render_device->physical.enable_extension_if_present(VK_KHR_RAY_TRACING_PIPELINE_EXTENSION_NAME);
          ray_tracing_pipeline_features.rayTracingPipeline = true;
          self.features |= RenderContext::Feature::RayTracingPipeline;
        }
      }
    } else {
      OX_LOG_WARN(
        "{} and {} are present but accelerationStructure({}) and rayQuery({}) are not both supported; ray "
        "tracing is disabled.",
        VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME,
        VK_KHR_RAY_QUERY_EXTENSION_NAME,
        static_cast<bool>(as_supported.accelerationStructure),
        static_cast<bool>(ray_query_supported.rayQuery)
      );
    }
  }

#if defined(TRACY_ENABLE)
  // lines the times of the GPU up with the CPU's
  self.render_device->physical.enable_extension_if_present(VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
#endif

  vkb::DeviceBuilder device_builder{self.render_device->physical};

  VkPhysicalDeviceFeatures2 vk10_features{};
  vk10_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
  vk10_features.features.shaderInt64 = true;
  vk10_features.features.vertexPipelineStoresAndAtomics = true;
  vk10_features.features.depthClamp = true;
  vk10_features.features.shaderClipDistance = true;
#ifndef OX_PLATFORM_MACOSX
  vk10_features.features.fillModeNonSolid = true;
#endif
  vk10_features.features.multiViewport = true;
  vk10_features.features.samplerAnisotropy = true;
  vk10_features.features.multiDrawIndirect = true;
  vk10_features.features.fragmentStoresAndAtomics = true;
  vk10_features.features.shaderImageGatherExtended = true;
  vk10_features.features.shaderStorageImageExtendedFormats = true;
  vk10_features.features.shaderInt16 = true;
  vk10_features.features.tessellationShader = true;
  vk10_features.features.independentBlend = true;
  // every cooked texture is block compressed, so a device without it can't show any of them
  vk10_features.features.textureCompressionBC = vk10_supported.textureCompressionBC;
  if (!vk10_features.features.textureCompressionBC) {
    OX_LOG_ERROR("{} has no BC texture support, cooked textures won't display.", self.device_name);
  }

  VkPhysicalDeviceVulkan11Features vk11_features{};
  vk11_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES;
  vk11_features.shaderDrawParameters = true;
  vk11_features.variablePointers = true;
  vk11_features.variablePointersStorageBuffer = true;
  vk11_features.uniformAndStorageBuffer16BitAccess = true;
  vk11_features.storageBuffer16BitAccess = true;
  vk11_features.storagePushConstant16 = true;

  VkPhysicalDeviceVulkan12Features vk12_features{};
  vk12_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
  vk12_features.drawIndirectCount = true;
  vk12_features.descriptorIndexing = true;
  vk12_features.shaderOutputLayer = true;
  vk12_features.shaderSampledImageArrayNonUniformIndexing = true;
  vk12_features.shaderStorageBufferArrayNonUniformIndexing = true;
  vk12_features.descriptorBindingSampledImageUpdateAfterBind = true;
  vk12_features.descriptorBindingStorageImageUpdateAfterBind = true;
  vk12_features.descriptorBindingStorageBufferUpdateAfterBind = true;
  vk12_features.descriptorBindingUpdateUnusedWhilePending = true;
  vk12_features.descriptorBindingPartiallyBound = true;
  vk12_features.descriptorBindingVariableDescriptorCount = true;
  vk12_features.runtimeDescriptorArray = true;
  vk12_features.timelineSemaphore = true;
  vk12_features.bufferDeviceAddress = true;
  vk12_features.hostQueryReset = true;
  vk12_features.uniformAndStorageBuffer8BitAccess = true;
  // shader features
  vk12_features.vulkanMemoryModel = true;
  vk12_features.storageBuffer8BitAccess = true;
  vk12_features.scalarBlockLayout = true;
  vk12_features.shaderInt8 = true;
  vk12_features.shaderFloat16 = vk12_supported.shaderFloat16;
  vk12_features.vulkanMemoryModelDeviceScope = true;
  vk12_features.shaderSubgroupExtendedTypes = true;
#ifndef OX_PLATFORM_MACOSX
  vk12_features.samplerFilterMinmax = true;
#endif

  VkPhysicalDeviceVulkan13Features vk13_features = {};
  vk13_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
  vk13_features.synchronization2 = true;
  vk13_features.dynamicRendering = true;
  vk13_features.shaderDemoteToHelperInvocation = true;

  VkPhysicalDeviceShaderImageAtomicInt64FeaturesEXT image_atomic_int64_features = {};
  image_atomic_int64_features.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_IMAGE_ATOMIC_INT64_FEATURES_EXT;
  image_atomic_int64_features.shaderImageInt64Atomics = true;

  device_builder //
    .add_pNext(&vk13_features)
    .add_pNext(&vk12_features)
    .add_pNext(&vk11_features)
#ifndef OX_PLATFORM_MACOSX
    .add_pNext(&image_atomic_int64_features)
#endif
    .add_pNext(&vk10_features);

  if (self.features & RenderContext::Feature::MeshShaders) {
    device_builder.add_pNext(&mesh_shader_features);
  }

  if (self.features & RenderContext::Feature::RayTracing) {
    device_builder.add_pNext(&acceleration_structure_features);
    device_builder.add_pNext(&ray_query_features);
  }

  if (self.features & RenderContext::Feature::RayTracingPipeline) {
    device_builder.add_pNext(&ray_tracing_pipeline_features);
  }

  auto dev_ret = device_builder.build();
  if (!dev_ret) {
    OX_LOG_ERROR("Couldn't create device");
  }

  OX_LOG_INFO(
    "Device '{}' features: mesh shaders({}) ray tracing({}) ray tracing pipeline({})",
    self.device_name,
    self.features & RenderContext::Feature::MeshShaders,
    self.features & RenderContext::Feature::RayTracing,
    self.features & RenderContext::Feature::RayTracingPipeline
  );

  self.render_device->device = dev_ret.value();
  self.device = self.render_device->device.device;
  self.render_device->table = self.render_device->device.make_table();
}

auto RenderContext::create_gir(this RenderContext& self) -> void {
  ZoneScoped;

  const auto& device = self.render_device->device;
  const auto graphics_family = device.get_queue_index(vkb::QueueType::graphics);
  if (!graphics_family) {
    OX_LOG_FATAL("failed to find graphics queue: {}", graphics_family.error().message());
  }

  auto info = gir::vulkan::VulkanContextInfo{
    .instance = self.render_device->instance.instance,
    .physical_device = self.physical_device,
    .device = self.device,
    .get_instance_proc_addr = self.render_device->instance.fp_vkGetInstanceProcAddr,
    .graphics = {.family = *graphics_family},
    .features = gir::VulkanFeature::BufferDeviceAddress | gir::VulkanFeature::Synchronization2 |
                gir::VulkanFeature::TimelineSemaphore,
    .execution_model = gir::ExecutionModel::DynamicRendering | gir::ExecutionModel::DescriptorSets |
                       gir::ExecutionModel::Bindless,
    .frames_in_flight = self.num_inflight_frames,
  };
  self.render_device->table.getDeviceQueue(*graphics_family, 0, &info.graphics.queue);

  // async compute, only when a compute family other than graphics exists
  auto compute_family = device.get_dedicated_queue_index(vkb::QueueType::compute);
  if (!compute_family) {
    compute_family = device.get_queue_index(vkb::QueueType::compute);
  }

  if (compute_family && *compute_family != *graphics_family) {
    info.compute.family = *compute_family;
    self.render_device->table.getDeviceQueue(*compute_family, 0, &info.compute.queue);
    OX_LOG_INFO("async compute on queue family {}", *compute_family);
  } else {
    OX_LOG_INFO("async compute unavailable, no compute family separate from graphics");
  }

  if (self.render_device->table.fp_vkSetDebugUtilsObjectNameEXT) {
    info.features |= gir::VulkanFeature::DebugUtils;
  }
  if (self.features & Feature::MeshShaders) {
    info.features |= gir::VulkanFeature::MeshShader;
  }
  if (self.features & Feature::RayTracing) {
    info.features |= gir::VulkanFeature::AccelerationStructure;
  }
  if (self.features & Feature::RayTracingPipeline) {
    info.features |= gir::VulkanFeature::RayTracingPipeline;
  }

#if defined(TRACY_ENABLE)
  auto& profiler = self.render_device->profiler;
  profiler = std::make_unique<GpuProfiler>(
    self.render_device->table,
    device.physical_device.properties.limits.timestampPeriod
  );
  const auto profile_queue = [&](const gir::vulkan::Queue& queue, std::string_view name) -> void {
    // a family may be unable to tell the time
    if (queue.queue != VK_NULL_HANDLE && device.queue_families[queue.family].timestampValidBits != 0) {
      profiler->add_queue(queue, name);
    }
  };
  if (device.physical_device.is_extension_present(VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME)) {
    profile_queue(info.graphics, "Graphics");
    profile_queue(info.compute, "Async compute");
  } else {
    OX_LOG_WARN("the device has no VK_EXT_calibrated_timestamps, Tracy won't show passes on the GPU");
  }
  info.profiler = profiler->hooks();
#endif

  auto created_vulkan = gir::vulkan::VulkanContext::create(info);
  if (!created_vulkan) {
    OX_LOG_FATAL("failed to initialize gir ({})", gir::to_string(created_vulkan.error()));
  }

  self.vulkan = std::make_unique<gir::vulkan::VulkanContext>(std::move(*created_vulkan));
  for (auto* context : {&self.frame_context, &self.upload_context}) {
    auto created_context = gir::Context::create(self.vulkan->driver());
    if (!created_context) {
      OX_LOG_FATAL("failed to create a gir context ({})", gir::to_string(created_context.error()));
    }

    *context = std::make_unique<gir::Context>(std::move(*created_context));
  }
}

auto RenderContext::create_bindless_set(this RenderContext& self) -> void {
  ZoneScoped;

  const auto properties = query_device_property<VkPhysicalDeviceDescriptorIndexingProperties>(
    self.render_device->instance,
    self.physical_device,
    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES
  );
  const auto requested = static_cast<u32>(std::max(self.context_cvar.cvar_bindless_descriptor_count.get(), 1));
  auto counts = std::array{
    std::min(
      {requested,
       properties.maxDescriptorSetUpdateAfterBindSamplers,
       properties.maxPerStageDescriptorUpdateAfterBindSamplers}
    ),
    std::min(
      {requested,
       properties.maxDescriptorSetUpdateAfterBindSampledImages,
       properties.maxPerStageDescriptorUpdateAfterBindSampledImages}
    ),
    std::min(
      {requested,
       properties.maxDescriptorSetUpdateAfterBindStorageImages,
       properties.maxPerStageDescriptorUpdateAfterBindStorageImages}
    ),
  };
  const auto limit = std::min(
    properties.maxUpdateAfterBindDescriptorsInAllPools,
    properties.maxPerStageUpdateAfterBindResources
  );
  const auto total = u64(counts[0]) + counts[1] + counts[2];
  if (total > limit) {
    for (auto& count : counts) {
      count = static_cast<u32>(u64(count) * limit / total);
    }
  }
  if (std::ranges::any_of(counts, [](u32 count) -> bool { return count == 0; })) {
    OX_LOG_FATAL("device cannot provide bindless descriptor arrays");
  }
  const auto bindings = std::array{
    VkDescriptorSetLayoutBinding{0, VK_DESCRIPTOR_TYPE_SAMPLER, counts[0], VK_SHADER_STAGE_ALL, nullptr},
    VkDescriptorSetLayoutBinding{1, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, counts[1], VK_SHADER_STAGE_ALL, nullptr},
    VkDescriptorSetLayoutBinding{2, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, counts[2], VK_SHADER_STAGE_ALL, nullptr},
  };
  constexpr auto flags = VkDescriptorBindingFlags(
    VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT |
    VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT
  );
  const auto binding_flags = std::array{flags, flags, flags};

  auto pool_sizes = std::array<VkDescriptorPoolSize, bindings.size()>{};
  for (const auto& [size, binding] : std::views::zip(pool_sizes, bindings)) {
    size = {binding.descriptorType, binding.descriptorCount};
  }

  const auto& table = self.render_device->table;
  const auto pool_info = VkDescriptorPoolCreateInfo{
    .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
    .pNext = nullptr,
    .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT,
    .maxSets = 1,
    .poolSizeCount = static_cast<u32>(pool_sizes.size()),
    .pPoolSizes = pool_sizes.data(),
  };
  auto result = table.createDescriptorPool(&pool_info, nullptr, &self.render_device->descriptor_pool);

  if (result == VK_SUCCESS) {
    const auto flags_info = VkDescriptorSetLayoutBindingFlagsCreateInfo{
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
      .pNext = nullptr,
      .bindingCount = static_cast<u32>(binding_flags.size()),
      .pBindingFlags = binding_flags.data(),
    };
    const auto layout_info = VkDescriptorSetLayoutCreateInfo{
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .pNext = &flags_info,
      .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
      .bindingCount = static_cast<u32>(bindings.size()),
      .pBindings = bindings.data(),
    };
    result = table.createDescriptorSetLayout(&layout_info, nullptr, &self.render_device->descriptor_layout);
  }

  if (result == VK_SUCCESS) {
    const auto allocate_info = VkDescriptorSetAllocateInfo{
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .pNext = nullptr,
      .descriptorPool = self.render_device->descriptor_pool,
      .descriptorSetCount = 1,
      .pSetLayouts = &self.render_device->descriptor_layout,
    };
    result = table.allocateDescriptorSets(&allocate_info, &self.render_device->descriptor_set);
  }

  if (result != VK_SUCCESS) {
    OX_LOG_FATAL("failed to create bindless descriptors ({})", std::to_underlying(result));
  }

  self.render_device->descriptor_counts = counts;
}

auto RenderContext::destroy_context(this RenderContext& self) -> void {
  ZoneScoped;

  if (!self.vulkan) {
    return;
  }

  self.wait_idle();
  for (const auto& upload : self.pending_uploads) {
    if (!upload.staging.is_null()) {
      self.allocator().free(upload.staging);
    }
  }
  self.pending_uploads.clear();

  self.frame_context.reset();
  self.upload_context.reset();
  if (self.swapchain.handle != 0) {
    self.vulkan->release_swapchain(self.swapchain);
    self.swapchain = {};
  }
  self.pipelines.clear();

  const auto& table = self.render_device->table;
  self.image_views.for_each_active([&table](usize, VkImageView view) { table.destroyImageView(view, nullptr); });
  self.image_views.reset();
  self.retired_image_views.clear();
  for (const auto& retired : self.retired_structures) {
    self.destroy_structure(retired.structure);
  }
  self.retired_structures.clear();
  self.samplers.for_each_active([&table](usize, VkSampler sampler) { table.destroySampler(sampler, nullptr); });
  self.samplers.reset();
  self.samplers_by_info.clear();

  // gir's pipelines are made with the bindless layout
  self.vulkan.reset();
#if defined(TRACY_ENABLE)
  self.render_device->profiler.reset();
#endif
  table.destroyDescriptorSetLayout(self.render_device->descriptor_layout, nullptr);
  table.destroyDescriptorPool(self.render_device->descriptor_pool, nullptr);

  if (self.render_device->swapchain.swapchain != VK_NULL_HANDLE) {
    vkb::destroy_swapchain(self.render_device->swapchain);
  }
  vkb::destroy_device(self.render_device->device);
  vkb::destroy_surface(self.render_device->instance, self.render_device->surface);
  vkb::destroy_instance(self.render_device->instance);
  *self.render_device = {};
  self.device = VK_NULL_HANDLE;
  self.physical_device = VK_NULL_HANDLE;
}

auto RenderContext::recreate_swapchain(this RenderContext& self) -> bool {
  ZoneScoped;

  const auto size = self.render_device->window->get_size_in_pixels();
  if (size.x <= 0 || size.y <= 0) {
    return false;
  }

  self.wait_idle();

  const auto is_vsync = self.context_cvar.cvar_vsync.as_bool();
  auto& current = self.render_device->swapchain;
  auto builder = vkb::SwapchainBuilder(self.render_device->device, self.render_device->surface);
  builder.set_desired_min_image_count(self.num_inflight_frames)
    .set_desired_extent(static_cast<u32>(size.x), static_cast<u32>(size.y))
    .set_desired_format({VK_FORMAT_R8G8B8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR})
    .add_fallback_format({VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR})
    .set_image_usage_flags(VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)
    .set_desired_present_mode(is_vsync ? VK_PRESENT_MODE_FIFO_KHR : VK_PRESENT_MODE_IMMEDIATE_KHR);
  if (current.swapchain != VK_NULL_HANDLE) {
    builder.set_old_swapchain(current.swapchain);
  }

  auto created = builder.build();
  if (!created) {
    OX_LOG_ERROR("failed to create swapchain: {}", created.error().message());
    return false;
  }

  if (self.swapchain.handle != 0) {
    self.vulkan->release_swapchain(self.swapchain);
    self.swapchain = {};
  }
  if (current.swapchain != VK_NULL_HANDLE) {
    vkb::destroy_swapchain(current);
  }
  current = *created;

  const auto format = self.vulkan->to_format(current.image_format);
  if (!format) {
    OX_LOG_ERROR("gir has no swapchain format {}", std::to_underlying(current.image_format));
    return false;
  }

  const auto imported = self.vulkan->import_swapchain({
    .swapchain = current.swapchain,
    .format = *format,
    .extent = gir::vulkan::from_vk(current.extent),
    .usage = gir::ImageUsage::ColorAttachment | gir::ImageUsage::TransferDst,
  });
  if (!imported) {
    OX_LOG_ERROR("failed to import the swapchain ({})", gir::to_string(imported.error()));
    return false;
  }

  self.swapchain = *imported;
  self.swapchain_format = *format;
  self.swapchain_extent = gir::vulkan::from_vk(current.extent);
  self.is_swapchain_stale = false;
  self.is_vsync_active = is_vsync;
  return true;
}

auto RenderContext::begin_frame(this RenderContext& self) -> option<gir::Module> {
  ZoneScoped;

  self.seal_retired(self.frame_context->last_sync_point().value_or(gir::SyncPoint{}));
  self.collect_retired();

  const auto is_vsync_changed = self.is_vsync_active != self.context_cvar.cvar_vsync.as_bool();
  if ((self.is_swapchain_stale || is_vsync_changed) && !self.recreate_swapchain()) {
    // no frame will end to submit them
    self.flush_uploads();
    return nullopt;
  }

  auto module = self.frame_context->begin();
  if (!module) {
    OX_LOG_ERROR("failed to begin a frame ({})", gir::to_string(module.error()));
    return nullopt;
  }

#if defined(TRACY_ENABLE)
  self.render_device->profiler->collect(self.num_inflight_frames);
#endif

  self.num_frames += 1;
  return std::move(*module);
}

auto RenderContext::acquire_next_image(this RenderContext& self, gir::Module& module) -> gir::ValueId {
  return module.acquire_next_image(self.swapchain, self.swapchain_format, gir::Samples::e1, self.swapchain_extent);
}

auto RenderContext::leave_at(this RenderContext& self, gir::ValueId value, gir::Access access) -> void {
  self.frame_exports.insert_or_assign(value, access);
}

auto RenderContext::end_frame(this RenderContext& self, gir::Module&& module, gir::ValueId swapchain_image) -> void {
  ZoneScoped;

  for (const auto [value, access] : self.frame_exports) {
    module.export_to(value, access);
  }
  self.frame_exports.clear();
  module.present(swapchain_image);

  // ahead of the frame on the same queue, so whatever it recorded reads uploaded data
  self.flush_uploads();

  const auto previous_frame = self.frame_context->last_sync_point();
  auto frame = std::move(module);
  const auto submitted = frame.submit();
  if (submitted) {
    return;
  }

  // one that only failed to present still ran
  if (self.frame_context->last_sync_point() == previous_frame) {
    self.last_dropped_frame = self.num_frames;
  }

  if (submitted.error() == gir::Error::OutOfDate) {
    self.is_swapchain_stale = true;
    return;
  }

  OX_LOG_ERROR("failed to submit the frame ({})", gir::to_string(submitted.error()));
}

auto RenderContext::begin_upload(this RenderContext& self) -> option<gir::Module> {
  ZoneScoped;

  self.flush_uploads();

  auto module = self.upload_context->begin();
  if (!module) {
    OX_LOG_ERROR("failed to begin an upload module ({})", gir::to_string(module.error()));
    return nullopt;
  }

  return std::move(*module);
}

auto RenderContext::end_upload(this RenderContext& self, gir::Module&& module) -> bool {
  ZoneScoped;

  auto work = std::move(module);
  const auto submitted = work.submit();
  if (!submitted) {
    OX_LOG_ERROR("failed to submit an upload module ({})", gir::to_string(submitted.error()));
    return false;
  }

  if (const auto waited = self.vulkan->driver().wait(submitted->sync_point); !waited) {
    OX_LOG_ERROR("failed to wait for an upload module ({})", gir::to_string(waited.error()));
    return false;
  }

  return true;
}

auto RenderContext::is_reached(this const RenderContext& self, gir::SyncPoint sync_point) -> bool {
  return self.vulkan->driver().wait(sync_point, 0).has_value();
}

auto RenderContext::wait_idle(this const RenderContext& self) -> void {
  ZoneScoped;

  if (const auto waited = self.vulkan->wait_idle(); !waited) {
    OX_LOG_ERROR("failed to wait for the device ({})", gir::to_string(waited.error()));
  }
}

auto RenderContext::set_vsync(this RenderContext& self, bool enable) -> void {
  self.context_cvar.cvar_vsync.set(enable ? 1 : 0);
}

auto RenderContext::is_vsync(this const RenderContext& self) -> bool { return self.is_vsync_active; }

auto RenderContext::allocator(this const RenderContext& self) -> gir::Allocator { return self.vulkan->allocator(); }

auto RenderContext::free(this RenderContext& self, const gir::Buffer& buffer) -> void {
  ZoneScoped;

  if (buffer.is_null()) {
    return;
  }

  {
    auto lock = std::unique_lock(self.upload_mutex);
    std::erase_if(self.pending_uploads, [&self, &buffer](const PendingUpload& upload) {
      const auto* target = std::get_if<gir::Buffer>(&upload.target);
      if (!target || target->external != buffer.external) {
        return false;
      }

      self.allocator().free(upload.staging);
      return true;
    });
  }

  self.allocator().free(buffer);
}

auto RenderContext::free(this RenderContext& self, const gir::Image& image) -> void {
  ZoneScoped;

  if (image.is_null()) {
    return;
  }

  {
    auto lock = std::unique_lock(self.upload_mutex);
    std::erase_if(self.pending_uploads, [&self, &image](const PendingUpload& upload) {
      const auto* target = std::get_if<gir::Image>(&upload.target);
      if (!target || target->external != image.external) {
        return false;
      }

      if (!upload.staging.is_null()) {
        self.allocator().free(upload.staging);
      }
      return true;
    });
  }

  self.allocator().free(image);
}

auto RenderContext::free(this RenderContext& self, const AccelerationStructure& structure) -> void {
  if (structure.is_null()) {
    return;
  }

  auto lock = std::unique_lock(self.retired_mutex);
  self.retired_structures.push_back({.structure = structure});
}

auto RenderContext::device_address(this const RenderContext& self, const gir::Buffer& buffer) -> u64 {
  if (buffer.is_null()) {
    return 0;
  }

  const auto info = VkBufferDeviceAddressInfo{
    .sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
    .pNext = nullptr,
    .buffer = gir::vulkan::buffer_handle(buffer),
  };
  return self.render_device->table.getBufferDeviceAddress(&info) + buffer.offset;
}

auto RenderContext::queue_upload(this RenderContext& self, PendingUpload&& upload) -> void {
  auto lock = std::unique_lock(self.upload_mutex);
  self.pending_uploads.push_back(std::move(upload));
}

auto RenderContext::flush_uploads(this RenderContext& self) -> void {
  ZoneScoped;

  {
    auto lock = std::shared_lock(self.upload_mutex);
    if (self.pending_uploads.empty()) {
      return;
    }
  }

  auto module = self.upload_context->begin();
  if (!module) {
    OX_LOG_ERROR("failed to begin uploading ({})", gir::to_string(module.error()));
    return;
  }

  // taken after the module began, a target freed from here on is kept until the module is done
  auto uploads = std::vector<PendingUpload>{};
  {
    auto lock = std::unique_lock(self.upload_mutex);
    uploads.swap(self.pending_uploads);
  }

  // one target can have several uploads. Only the first knows how it was used before this module, the others expect it
  // the way the one ahead of them leaves it
  auto last_accesses = ankerl::unordered_dense::map<std::tuple<usize, u64, u64>, gir::Access>{};
  // nothing may use a resource after its export
  auto exports = ankerl::unordered_dense::map<gir::ValueId, gir::Access>{};
  for (auto& upload : uploads) {
    upload.last_access = last_accesses.try_emplace(upload_target_key(upload), upload.last_access).first->second;
    exports.insert_or_assign(record_upload(*module, upload), upload.rests_at);
  }
  for (const auto [target, rests_at] : exports) {
    module->export_to(target, rests_at);
  }

  if (const auto submitted = module->submit(); !submitted) {
    OX_LOG_ERROR("failed to submit {} uploads ({})", uploads.size(), gir::to_string(submitted.error()));
  }

  for (const auto& upload : uploads) {
    if (!upload.staging.is_null()) {
      self.allocator().free(upload.staging);
    }
  }
}

auto RenderContext::write_descriptor(
  this RenderContext& self, u32 binding, u32 index, VkDescriptorType type, const VkDescriptorImageInfo& info
) -> void {
  const auto write = VkWriteDescriptorSet{
    .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
    .pNext = nullptr,
    .dstSet = self.render_device->descriptor_set,
    .dstBinding = binding,
    .dstArrayElement = index,
    .descriptorCount = 1,
    .descriptorType = type,
    .pImageInfo = &info,
    .pBufferInfo = nullptr,
    .pTexelBufferView = nullptr,
  };
  auto lock = std::unique_lock(self.descriptor_mutex);
  self.render_device->table.updateDescriptorSets(1, &write, 0, nullptr);
}

auto RenderContext::acceleration_structure_sizes(
  this const RenderContext& self, const gir::vulkan::AccelerationStructureBuild& build
) -> VkAccelerationStructureBuildSizesInfoKHR {
  ZoneScoped;

  auto counts = ankerl::svector<u32, 1>{};
  for (const auto& range : build.ranges) {
    counts.push_back(range.primitiveCount);
  }

  auto info = build.info;
  info.geometryCount = static_cast<u32>(build.geometries.size());
  info.pGeometries = build.geometries.data();
  auto sizes = VkAccelerationStructureBuildSizesInfoKHR{};
  sizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR;
  self.render_device->table.getAccelerationStructureBuildSizesKHR(
    VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
    &info,
    counts.data(),
    &sizes
  );

  return sizes;
}

auto RenderContext::create_acceleration_structure(
  this const RenderContext& self, VkAccelerationStructureTypeKHR type, u64 size, std::string_view name
) -> option<AccelerationStructure> {
  ZoneScoped;

  const auto buffer = self.allocator().allocate_buffer({
    .size = size,
    .usage = gir::BufferUsage::Storage,
    .location = gir::MemoryLocation::GpuOnly,
    .alignment = STRUCTURE_ALIGNMENT,
    .name = name,
  });
  if (!buffer) {
    return nullopt;
  }

  const auto create_info = VkAccelerationStructureCreateInfoKHR{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR,
    .pNext = nullptr,
    .createFlags = 0,
    .buffer = gir::vulkan::buffer_handle(*buffer),
    .offset = buffer->offset,
    .size = size,
    .type = type,
    .deviceAddress = 0,
  };
  const auto& table = self.render_device->table;
  auto handle = VkAccelerationStructureKHR{VK_NULL_HANDLE};
  if (table.createAccelerationStructureKHR(&create_info, nullptr, &handle) != VK_SUCCESS) {
    self.allocator().free(*buffer);
    return nullopt;
  }

  self.set_name(VK_OBJECT_TYPE_ACCELERATION_STRUCTURE_KHR, gir::vulkan::to_handle(handle), name);
  const auto address_info = VkAccelerationStructureDeviceAddressInfoKHR{
    .sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR,
    .pNext = nullptr,
    .accelerationStructure = handle,
  };

  return AccelerationStructure{
    .handle = gir::vulkan::acceleration_structure(handle),
    .buffer = *buffer,
    .device_address = table.getAccelerationStructureDeviceAddressKHR(&address_info),
  };
}

auto RenderContext::destroy_structure(this const RenderContext& self, const AccelerationStructure& structure) -> void {
  self.render_device->table.destroyAccelerationStructureKHR(
    gir::vulkan::from_handle<VkAccelerationStructureKHR>(structure.handle.handle),
    nullptr
  );
  self.allocator().free(structure.buffer);
}

auto RenderContext::create_query_pool(this const RenderContext& self, VkQueryType type, u32 count) -> VkQueryPool {
  auto create_info = VkQueryPoolCreateInfo{};
  create_info.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
  create_info.queryType = type;
  create_info.queryCount = count;
  auto pool = VkQueryPool{VK_NULL_HANDLE};
  const auto result = self.render_device->table.createQueryPool(&create_info, nullptr, &pool);

  return result == VK_SUCCESS ? pool : VK_NULL_HANDLE;
}

auto RenderContext::read_query_pool(this const RenderContext& self, VkQueryPool pool, std::span<u64> results) -> bool {
  const auto result = self.render_device->table.getQueryPoolResults(
    pool,
    0,
    static_cast<u32>(results.size()),
    results.size_bytes(),
    results.data(),
    sizeof(u64),
    VK_QUERY_RESULT_64_BIT
  );

  return result == VK_SUCCESS;
}

auto RenderContext::destroy_query_pool(this const RenderContext& self, VkQueryPool pool) -> void {
  self.render_device->table.destroyQueryPool(pool, nullptr);
}

auto RenderContext::create_image_view(this RenderContext& self, const gir::Image& image, const ImageViewInfo& info)
  -> ImageViewID {
  ZoneScoped;

  const auto format = info.format == gir::Format::Undefined ? image.format : info.format;
  const auto create_info = VkImageViewCreateInfo{
    .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
    .pNext = nullptr,
    .flags = 0,
    .image = gir::vulkan::image_handle(image),
    .viewType = to_vk_view_type(info.view_type, image),
    .format = self.vulkan->format(format),
    .components = info.components,
    .subresourceRange = {
      .aspectMask = shader_aspect(format),
      .baseMipLevel = info.range.base_level,
      .levelCount = info.range.level_count,
      .baseArrayLayer = info.range.base_layer,
      .layerCount = info.range.layer_count,
    },
  };
  const auto& table = self.render_device->table;
  auto view = VkImageView{VK_NULL_HANDLE};
  if (const auto result = table.createImageView(&create_info, nullptr, &view); result != VK_SUCCESS) {
    OX_LOG_ERROR("failed to create image view '{}' ({})", info.name, std::to_underlying(result));
    return ImageViewID::Invalid;
  }

  const auto id = self.image_views.create_slot(VkImageView{view});
  const auto index = SlotMap_decode_id(id).index;
  const auto is_sampled = gir::intersects(image.usage, gir::ImageUsage::Sampled);
  const auto is_storage = gir::intersects(image.usage, gir::ImageUsage::Storage);
  const auto& capacities = self.render_device->descriptor_counts;
  if (
    (is_sampled && index >= capacities[DescriptorTable_SampledImageIndex]) ||
    (is_storage && index >= capacities[DescriptorTable_StorageImageIndex])
  ) {
    OX_LOG_ERROR("no bindless descriptor left for image view '{}'", info.name);
    self.image_views.destroy_slot(id);
    table.destroyImageView(view, nullptr);
    return ImageViewID::Invalid;
  }

  self.set_name(VK_OBJECT_TYPE_IMAGE_VIEW, gir::vulkan::to_handle(view), info.name);

  // gir keeps images that shaders read or write in the general layout
  const auto descriptor = VkDescriptorImageInfo{VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
  if (is_sampled) {
    self.write_descriptor(DescriptorTable_SampledImageIndex, index, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, descriptor);
  }
  if (is_storage) {
    self.write_descriptor(DescriptorTable_StorageImageIndex, index, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, descriptor);
  }

  return id;
}

auto RenderContext::destroy_image_view(this RenderContext& self, ImageViewID id) -> void {
  if (id == ImageViewID::Invalid) {
    return;
  }

  auto lock = std::unique_lock(self.retired_mutex);
  self.retired_image_views.push_back({.id = id});
}

auto RenderContext::image_view(this const RenderContext& self, ImageViewID id) -> VkImageView {
  return self.image_views.copy_slot(id).value_or(VkImageView{VK_NULL_HANDLE});
}

auto RenderContext::seal_retired(this RenderContext& self, gir::SyncPoint last_use) -> void {
  auto lock = std::unique_lock(self.retired_mutex);
  for (auto& retired : self.retired_image_views) {
    if (!retired.last_use) {
      retired.last_use = last_use;
    }
  }
  for (auto& retired : self.retired_structures) {
    if (!retired.last_use) {
      retired.last_use = last_use;
    }
  }
}

auto RenderContext::collect_retired(this RenderContext& self) -> void {
  ZoneScoped;

  auto lock = std::unique_lock(self.retired_mutex);
  std::erase_if(self.retired_image_views, [&self](const RetiredImageView& retired) {
    if (!retired.last_use || !self.is_reached(*retired.last_use)) {
      return false;
    }

    self.render_device->table.destroyImageView(self.image_view(retired.id), nullptr);
    self.image_views.destroy_slot(retired.id);
    return true;
  });
  std::erase_if(self.retired_structures, [&self](const RetiredStructure& retired) {
    if (!retired.last_use || !self.is_reached(*retired.last_use)) {
      return false;
    }

    self.destroy_structure(retired.structure);
    return true;
  });
}

auto RenderContext::sampler(this RenderContext& self, const SamplerInfo& info) -> SamplerID {
  using Entry = std::pair<SamplerInfo, SamplerID>;

  {
    auto lock = std::shared_lock(self.sampler_mutex);
    const auto it = std::ranges::find(self.samplers_by_info, info, &Entry::first);
    if (it != self.samplers_by_info.end()) {
      return it->second;
    }
  }

  ZoneScoped;

  auto lock = std::unique_lock(self.sampler_mutex);
  const auto it = std::ranges::find(self.samplers_by_info, info, &Entry::first);
  if (it != self.samplers_by_info.end()) {
    return it->second;
  }

  const auto reduction_info = VkSamplerReductionModeCreateInfo{
    .sType = VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO,
    .pNext = nullptr,
    .reductionMode = info.reduction_mode,
  };
  const auto create_info = VkSamplerCreateInfo{
    .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
    .pNext = info.reduction_mode == VK_SAMPLER_REDUCTION_MODE_WEIGHTED_AVERAGE ? nullptr : &reduction_info,
    .flags = 0,
    .magFilter = info.mag_filter,
    .minFilter = info.min_filter,
    .mipmapMode = info.mipmap_mode,
    .addressModeU = info.address_mode_u,
    .addressModeV = info.address_mode_v,
    .addressModeW = info.address_mode_w,
    .mipLodBias = 0.0f,
    .anisotropyEnable = info.max_anisotropy > 0.0f,
    .maxAnisotropy = info.max_anisotropy,
    .compareEnable = info.compare_op != VK_COMPARE_OP_NEVER,
    .compareOp = info.compare_op,
    .minLod = info.min_lod,
    .maxLod = info.max_lod,
    .borderColor = info.border_color,
    .unnormalizedCoordinates = VK_FALSE,
  };
  const auto& table = self.render_device->table;
  auto handle = VkSampler{VK_NULL_HANDLE};
  if (const auto result = table.createSampler(&create_info, nullptr, &handle); result != VK_SUCCESS) {
    OX_LOG_ERROR("failed to create a sampler ({})", std::to_underlying(result));
    return SamplerID::Invalid;
  }

  const auto id = self.samplers.create_slot(VkSampler{handle});
  const auto index = SlotMap_decode_id(id).index;
  if (index >= self.render_device->descriptor_counts[DescriptorTable_SamplerIndex]) {
    OX_LOG_ERROR("no bindless descriptor left for a sampler");
    self.samplers.destroy_slot(id);
    table.destroySampler(handle, nullptr);
    return SamplerID::Invalid;
  }

  self.write_descriptor(
    DescriptorTable_SamplerIndex,
    index,
    VK_DESCRIPTOR_TYPE_SAMPLER,
    {handle, VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED}
  );
  self.samplers_by_info.emplace_back(info, id);
  return id;
}

auto RenderContext::sampler_handle(this RenderContext& self, const SamplerInfo& info) -> gir::Sampler {
  return gir::vulkan::sampler(self.samplers.copy_slot(self.sampler(info)).value_or(VkSampler{VK_NULL_HANDLE}));
}

auto RenderContext::set_name(this const RenderContext& self, VkObjectType type, u64 handle, std::string_view name)
  -> void {
  const auto& table = self.render_device->table;
  if (!table.fp_vkSetDebugUtilsObjectNameEXT || name.empty()) {
    return;
  }

  auto stack = memory::ScopedStack{};
  const auto info = VkDebugUtilsObjectNameInfoEXT{
    .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT,
    .pNext = nullptr,
    .objectType = type,
    .objectHandle = handle,
    .pObjectName = stack.null_terminate_cstr(name),
  };
  table.setDebugUtilsObjectNameEXT(&info);
}

auto RenderContext::create_pipeline(this RenderContext& self, const ShaderPipelineData& pipeline_data) -> bool {
  ZoneScoped;

  const auto& name = pipeline_data.module_name;
  if (const auto missing = missing_shader_feature(self.features, pipeline_data.required_features); !missing.empty()) {
    OX_LOG_INFO("skipped pipeline {}, device has no {} support", name, missing);
    return true;
  }

  if (self.pipelines.contains(name)) {
    OX_LOG_ERROR("pipeline {} is already declared", name);
    return false;
  }

  auto stack = memory::ScopedStack{};
  auto shaders = stack.alloc<gir::ShaderInfo>(pipeline_data.entry_points.size());
  for (const auto& [shader, entry] : std::views::zip(shaders, pipeline_data.entry_points)) {
    const auto stage = to_gir_stage(entry.shader_stage);
    const auto reflection = to_gir_reflection(stack, *self.vulkan, stage, entry.layout);
    if (!reflection) {
      OX_LOG_ERROR("{} of pipeline {} uses a descriptor or vertex format gir lacks", entry.name, name);
      return false;
    }

    shader = {
      .stage = stage,
      .code = entry.spirv,
      .entry_point = entry.layout.entry_point,
      .reflection = *reflection,
    };
  }

  auto info = gir::PipelineInfo{
    .name = name,
    .shaders = shaders,
    .groups = make_shader_groups(stack, shaders),
  };
  if (pipeline_data.required_features & ShaderFeatureFlag::Bindless) {
    info.bindless = gir::vulkan::bindless_set(
      BINDLESS_SET_INDEX,
      self.render_device->descriptor_layout,
      self.render_device->descriptor_set
    );
  }

  const auto created = self.vulkan->driver().create_pipeline(info);
  if (!created) {
    // gir prints which shader and binding it was to stderr
    OX_LOG_ERROR("failed to create pipeline {} ({})", name, gir::to_string(created.error()));
    return false;
  }

  self.pipelines.emplace(name, *created);
  return true;
}

auto RenderContext::create_pipelines(this RenderContext& self, const AssetFile& pack) -> void {
  ZoneScoped;

  for (const auto& entry : pack.entries) {
    if (const auto* pipeline_data = std::get_if<ShaderPipelineData>(&entry.data)) {
      self.create_pipeline(*pipeline_data);
    }
  }
}

auto RenderContext::pipeline(this const RenderContext& self, std::string_view name) -> gir::PipelineId {
  const auto it = self.pipelines.find(name);
  return it == self.pipelines.end() ? gir::PipelineId::Invalid : it->second;
}

auto RenderContext::use_mesh_shaders(this const RenderContext& self) -> bool {
  return (self.features & Feature::MeshShaders) && self.context_cvar.cvar_mesh_shaders.as_bool();
}

auto RenderContext::use_ray_tracing(this const RenderContext& self) -> bool {
  return (self.features & Feature::RayTracing) && self.context_cvar.cvar_ray_tracing.as_bool();
}

auto RenderContext::use_ray_tracing_pipeline(this const RenderContext& self) -> bool {
  return self.use_ray_tracing() && (self.features & Feature::RayTracingPipeline);
}
} // namespace ox
