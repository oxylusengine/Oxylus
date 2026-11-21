#include <SDL3/SDL_filesystem.h>
#include <VkBootstrap.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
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
#include "Render/Utils/PushConstants.hpp"

namespace ox {
using SelectPush = PushConstants<u32, u32, u32, f32, u32, u32, u32, u32, glm::ivec3, u32>;

// mirrors of the flag layout in ddgi.slang
constexpr static auto PROBE_UPDATE_BIT = 2_u32;
constexpr static auto PROBE_RESET_BIT = 4_u32;
constexpr static auto PROBE_UNTRACED_BIT = 32_u32;
constexpr static auto PROBE_REQUESTED_BIT = 64_u32;
constexpr static auto PROBE_INTERVAL_SHIFT = 16_u32;
constexpr static auto PROBE_INTERVAL_MASK = 0x00ff0000_u32;

constexpr static auto TEST_PROBE_COUNTS = glm::uvec3(4, 4, 4);
constexpr static auto TEST_PROBE_COUNT = TEST_PROBE_COUNTS.x * TEST_PROBE_COUNTS.y * TEST_PROBE_COUNTS.z;
constexpr static auto TEST_MAX_INTERVAL = 5_u32;
constexpr static auto TEST_REQUEST_TIMER = 10_u32;

static VKAPI_ATTR auto VKAPI_CALL ddgi_select_validation_message(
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

static auto retain_ddgi_select_driver_modules() -> void {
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

static auto ddgi_select_gpu_pack() -> option<AssetFile> {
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

struct DDGISelectTestDirectory {
  std::filesystem::path previous = std::filesystem::current_path();
  std::filesystem::path temporary = std::filesystem::temp_directory_path() /
                                    ("oxylus-ddgi-select-gpu-" +
                                     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

  DDGISelectTestDirectory() {
    std::filesystem::create_directories(temporary);
    std::filesystem::current_path(temporary);
  }

  ~DDGISelectTestDirectory() {
    std::filesystem::current_path(previous);
    std::filesystem::remove_all(temporary);
  }
};

static auto probe_interval(u32 flags) -> u32 {
  return std::max((flags & PROBE_INTERVAL_MASK) >> PROBE_INTERVAL_SHIFT, 1_u32);
}

static auto entry_probe_index(u32 entry) -> u32 { return entry & 0x00ffffffu; }

static auto entry_volume_index(u32 entry) -> u32 { return entry >> 24u; }

struct SelectResults {
  GPU::ProbeUpdateArgs args = {};
  u32 pressure = 0;
  std::vector<u32> list = {};
  std::vector<GPU::ProbeState> states = {};
};

class DDGISelectGPUTest : public ::testing::Test {
protected:
  auto SetUp() -> void override {
    auto builder = vkb::InstanceBuilder{};
    builder.set_headless().require_api_version(1, 3, 0).enable_extension(VK_KHR_SURFACE_EXTENSION_NAME);
    if (std::getenv("OX_DDGI_SELECT_GPU_VALIDATION")) {
      builder.request_validation_layers()
        .set_debug_callback(ddgi_select_validation_message)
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
      GTEST_SKIP() << "no Vulkan device supports the DDGI select shaders: " << physical.error().message();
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

    directory = std::make_unique<DDGISelectTestDirectory>();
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

    const auto pack = ddgi_select_gpu_pack();
    ASSERT_TRUE(pack) << "engine.oxpack must be built before this test";
    for (const auto& entry : pack->entries) {
      const auto* shader = std::get_if<ShaderPipelineData>(&entry.data);
      if (
        shader && (shader->module_name == "ddgi_select_probes" || shader->module_name == "ddgi_build_dispatch_args")
      ) {
        ASSERT_TRUE(render->create_pipeline(*shader));
      }
    }

    ASSERT_NE(render->pipeline("ddgi_select_probes"), vir::PipelineID::Invalid);
    ASSERT_NE(render->pipeline("ddgi_build_dispatch_args"), vir::PipelineID::Invalid);

    auto volume = GPU::ProbeVolume{};
    volume.origin = glm::vec3(0.0f);
    volume.spacing = glm::vec3(1.0f);
    volume.spacing_rcp = glm::vec3(1.0f);
    volume.counts = TEST_PROBE_COUNTS;
    volume.probe_count = TEST_PROBE_COUNT;
    volume.cascade_count = 1;
    volume_buffer = upload<GPU::ProbeVolume>(std::array{volume});

    // far from every probe so the distance interval saturates at the max
    auto camera = GPU::Camera{};
    camera.position = glm::vec4(1000.0f, 0.0f, 0.0f, 1.0f);
    camera_buffer = upload<GPU::Camera>(std::array{camera});

    states_buffer = allocate(sizeof(GPU::ProbeState) * TEST_PROBE_COUNT);
    requests_buffer = allocate(sizeof(u32) * TEST_PROBE_COUNT);
    list_buffer = allocate(sizeof(u32) * TEST_PROBE_COUNT);
    args_buffer = allocate(sizeof(GPU::ProbeUpdateArgs));
    pressure_buffer = allocate(sizeof(u32));
  }

  auto TearDown() -> void override {
    if (render) {
      for (const auto& buffer : buffers) {
        render->persistent->deallocate_buffer(buffer);
      }

      buffers.clear();
      render->seal_retirements({});
      render->collect_retired();
    }

    EXPECT_EQ(validation_errors.load(std::memory_order_relaxed), 0u);
    render.reset();
    directory.reset();
    if (vkb_device.device != VK_NULL_HANDLE) {
      retain_ddgi_select_driver_modules();
      vkb::destroy_device(vkb_device);
    }

    if (vkb_instance.instance != VK_NULL_HANDLE) {
      vkb::destroy_instance(vkb_instance);
    }
  }

  auto allocate(u64 size) -> vir::Buffer {
    const auto buffer = render->persistent->allocate_buffer({
      .size = std::max<u64>(size, 16),
      .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
               VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
      .location = vir::MemoryLocation::CpuToGpu,
    });
    EXPECT_TRUE(buffer);
    if (!buffer) {
      return {};
    }

    buffers.push_back(*buffer);
    return *buffer;
  }

  template <typename T>
  auto upload(std::span<const T> data) -> vir::Buffer {
    auto buffer = allocate(data.size_bytes());
    write<T>(buffer, data);
    return buffer;
  }

  template <typename T>
  auto write(const vir::Buffer& buffer, std::span<const T> data) -> void {
    EXPECT_TRUE(buffer.template write<T>(0, data));
    EXPECT_TRUE(render->persistent->flush_buffer(buffer));
  }

  template <typename T>
  auto read(const vir::Buffer& buffer, usize count) -> std::vector<T> {
    EXPECT_TRUE(render->persistent->invalidate_buffer(buffer));
    const auto* data = reinterpret_cast<const T*>(buffer.mapped);
    return std::vector<T>(data, data + count);
  }

  auto set_states(u32 flags) -> void {
    const auto states = std::vector<GPU::ProbeState>(TEST_PROBE_COUNT, GPU::ProbeState{.flags = flags});
    write<GPU::ProbeState>(states_buffer, states);
  }

  auto set_requests(u32 word) -> void {
    const auto requests = std::vector<u32>(TEST_PROBE_COUNT, word);
    write<u32>(requests_buffer, requests);
  }

  auto set_pressure(u32 pressure) -> void { write<u32>(pressure_buffer, std::array{pressure}); }

  // one frame of ddgi_select_probes and ddgi_build_dispatch_args, recorded like record_ddgi does
  auto run(u32 budget) -> SelectResults {
    write<GPU::ProbeUpdateArgs>(args_buffer, std::array{GPU::ProbeUpdateArgs{}});
    write<u32>(list_buffer, std::vector<u32>(TEST_PROBE_COUNT, ~0_u32));

    auto module = vir::Module{};
    auto camera = module.import_buffer(camera_buffer, vir::Access::HostWrite);
    auto volumes = module.import_buffer(volume_buffer, vir::Access::HostWrite);
    auto states = module.import_buffer(states_buffer, vir::Access::HostWrite);
    auto list = module.import_buffer(list_buffer, vir::Access::HostWrite);
    auto args = module.import_buffer(args_buffer, vir::Access::HostWrite);
    auto requests = module.import_buffer(requests_buffer, vir::Access::HostWrite);
    auto pressure = module.import_buffer(pressure_buffer, vir::Access::HostWrite);

    const auto push = SelectPush(0, 0, TEST_MAX_INTERVAL, 0.001f, 0, 0, 0, 1, glm::ivec3(0), budget);
    std::tie(states, volumes, camera, list, args, requests, pressure) = std::tuple_cat( //
      module
        .begin_compute(
          {{states, vir::Access::ComputeRW},
           {volumes, vir::Access::ComputeRead},
           {camera, vir::Access::ComputeUniformRead},
           {list, vir::Access::ComputeWrite},
           {args, vir::Access::ComputeRW},
           {requests, vir::Access::ComputeRW},
           {pressure, vir::Access::ComputeRead}}
        )
        .with_name("ddgi select probes")
        .bind_compute_pipeline(render->pipeline("ddgi_select_probes"))
        .bind_buffer(0, 0, camera)
        .bind_buffer(0, 1, volumes)
        .bind_buffer(0, 2, states)
        .bind_buffer(0, 3, list)
        .bind_buffer(0, 4, args)
        .bind_buffer(0, 5, requests)
        .bind_buffer(0, 6, pressure)
        .push_constant_bytes(0, push.struct_data)
        .dispatch((TEST_PROBE_COUNT + GPU::DDGI_PROBE_SELECT_GROUP - 1) / GPU::DDGI_PROBE_SELECT_GROUP, 1, 1)
        .end_compute()
    );

    std::tie(args, pressure) = std::tuple_cat( //
      module.begin_compute({{args, vir::Access::ComputeRW}, {pressure, vir::Access::ComputeWrite}})
        .with_name("ddgi build dispatch args")
        .bind_compute_pipeline(render->pipeline("ddgi_build_dispatch_args"))
        .bind_buffer(0, 0, args)
        .bind_buffer(0, 1, pressure)
        .push_constants(budget)
        .dispatch(1, 1, 1)
        .end_compute()
    );

    module.export_to(states, vir::Access::HostRead);
    module.export_to(list, vir::Access::HostRead);
    module.export_to(args, vir::Access::HostRead);
    module.export_to(requests, vir::Access::HostRead);
    module.export_to(pressure, vir::Access::HostRead);

    const auto program = render->compile(std::move(module));
    EXPECT_TRUE(program);
    if (!program) {
      return {};
    }

    EXPECT_TRUE(render->execute_blocking(*program));

    auto results = SelectResults{};
    results.args = read<GPU::ProbeUpdateArgs>(args_buffer, 1)[0];
    results.pressure = read<u32>(pressure_buffer, 1)[0];
    results.states = read<GPU::ProbeState>(states_buffer, TEST_PROBE_COUNT);
    results.list = read<u32>(list_buffer, std::min(results.args.count, TEST_PROBE_COUNT));
    return results;
  }

  // the probes the list names, after checking every entry is in range and listed once
  static auto listed_probes(const SelectResults& results) -> std::vector<u8> {
    auto listed = std::vector<u8>(TEST_PROBE_COUNT, 0);
    for (const auto entry : results.list) {
      EXPECT_EQ(entry_volume_index(entry), 0u);
      const auto probe = entry_probe_index(entry);
      EXPECT_LT(probe, TEST_PROBE_COUNT);
      if (probe >= TEST_PROBE_COUNT) {
        continue;
      }

      EXPECT_EQ(listed[probe], 0) << "probe " << probe << " listed twice";
      listed[probe] = 1;
    }

    return listed;
  }

  static auto expect_update_matches_list(const SelectResults& results, std::span<const u8> listed) -> void {
    for (auto probe = 0_u32; probe < TEST_PROBE_COUNT; probe++) {
      const auto is_update = (results.states[probe].flags & PROBE_UPDATE_BIT) != 0;
      EXPECT_EQ(is_update, listed[probe] != 0) << "probe " << probe;
    }
  }

  vkb::Instance vkb_instance = {};
  vkb::Device vkb_device = {};
  std::atomic<u32> validation_errors = {0};
  std::unique_ptr<DDGISelectTestDirectory> directory = nullptr;
  std::unique_ptr<RenderContext> render = nullptr;
  std::vector<vir::Buffer> buffers = {};

  vir::Buffer volume_buffer = {};
  vir::Buffer camera_buffer = {};
  vir::Buffer states_buffer = {};
  vir::Buffer requests_buffer = {};
  vir::Buffer list_buffer = {};
  vir::Buffer args_buffer = {};
  vir::Buffer pressure_buffer = {};
};

TEST_F(DDGISelectGPUTest, AcceptedCountIsCappedByTheBudget) {
  constexpr auto budget = 16_u32;
  set_states(PROBE_UNTRACED_BIT | PROBE_REQUESTED_BIT);
  set_requests(TEST_REQUEST_TIMER);
  set_pressure(0);

  const auto results = run(budget);
  EXPECT_EQ(results.args.wanted, TEST_PROBE_COUNT);
  EXPECT_EQ(results.args.count, std::min(results.args.wanted, budget));
  EXPECT_EQ(results.pressure, results.args.wanted);
  EXPECT_EQ(results.args.relocate.x, 1u);

  const auto listed = listed_probes(results);
  EXPECT_EQ(std::ranges::count(listed, 1), static_cast<std::ptrdiff_t>(budget));
  expect_update_matches_list(results, listed);
}

TEST_F(DDGISelectGPUTest, AcceptsEverythingUnderBudget) {
  constexpr auto budget = 128_u32;
  set_states(PROBE_UNTRACED_BIT | PROBE_REQUESTED_BIT);
  set_requests(TEST_REQUEST_TIMER);
  set_pressure(0);

  const auto results = run(budget);
  EXPECT_EQ(results.args.wanted, TEST_PROBE_COUNT);
  EXPECT_EQ(results.args.count, TEST_PROBE_COUNT);
  EXPECT_EQ(results.pressure, TEST_PROBE_COUNT);

  const auto listed = listed_probes(results);
  EXPECT_EQ(std::ranges::count(listed, 1), static_cast<std::ptrdiff_t>(TEST_PROBE_COUNT));
  expect_update_matches_list(results, listed);
}

TEST_F(DDGISelectGPUTest, DroppedFirstTraceStaysUntraced) {
  constexpr auto budget = 16_u32;
  set_states(PROBE_UNTRACED_BIT | PROBE_REQUESTED_BIT);
  set_requests(TEST_REQUEST_TIMER);
  set_pressure(0);

  const auto results = run(budget);
  const auto listed = listed_probes(results);
  for (auto probe = 0_u32; probe < TEST_PROBE_COUNT; probe++) {
    const auto flags = results.states[probe].flags;
    if (listed[probe]) {
      EXPECT_EQ(flags & PROBE_UNTRACED_BIT, 0u) << "probe " << probe;
      EXPECT_NE(flags & PROBE_RESET_BIT, 0u) << "probe " << probe;
    } else {
      EXPECT_NE(flags & PROBE_UNTRACED_BIT, 0u) << "probe " << probe;
      EXPECT_EQ(flags & PROBE_RESET_BIT, 0u) << "probe " << probe;
      EXPECT_EQ(flags & PROBE_UPDATE_BIT, 0u) << "probe " << probe;
    }
  }
}

TEST_F(DDGISelectGPUTest, DroppedWakeFiresAgain) {
  constexpr auto budget = 16_u32;
  set_states(0);
  set_requests(TEST_REQUEST_TIMER);
  set_pressure(0);

  const auto first = run(budget);
  EXPECT_EQ(first.args.wanted, TEST_PROBE_COUNT);
  EXPECT_EQ(first.args.count, budget);
  const auto first_listed = listed_probes(first);
  expect_update_matches_list(first, first_listed);
  for (auto probe = 0_u32; probe < TEST_PROBE_COUNT; probe++) {
    const auto is_requested = (first.states[probe].flags & PROBE_REQUESTED_BIT) != 0;
    EXPECT_EQ(is_requested, first_listed[probe] != 0) << "probe " << probe;
  }

  // the first frame's pressure is 64, a budget of 64 keeps the stretch at 1
  const auto second = run(TEST_PROBE_COUNT);
  const auto second_listed = listed_probes(second);
  expect_update_matches_list(second, second_listed);
  for (auto probe = 0_u32; probe < TEST_PROBE_COUNT; probe++) {
    if (!first_listed[probe]) {
      EXPECT_NE(second_listed[probe], 0) << "dropped wake of probe " << probe << " did not fire again";
      EXPECT_NE(second.states[probe].flags & PROBE_REQUESTED_BIT, 0u) << "probe " << probe;
    }
  }
}

TEST_F(DDGISelectGPUTest, PressureStretchesTheInterval) {
  constexpr auto budget = 16_u32;
  set_requests(TEST_REQUEST_TIMER);
  set_states(PROBE_REQUESTED_BIT);
  set_pressure(0);
  const auto relaxed = run(budget);

  set_requests(TEST_REQUEST_TIMER);
  set_states(PROBE_REQUESTED_BIT);
  set_pressure(2 * budget);
  const auto stretched = run(budget);

  for (auto probe = 0_u32; probe < TEST_PROBE_COUNT; probe++) {
    EXPECT_EQ(probe_interval(relaxed.states[probe].flags), TEST_MAX_INTERVAL) << "probe " << probe;
    EXPECT_EQ(probe_interval(stretched.states[probe].flags), 2 * TEST_MAX_INTERVAL) << "probe " << probe;
  }

  expect_update_matches_list(relaxed, listed_probes(relaxed));
  expect_update_matches_list(stretched, listed_probes(stretched));
}
} // namespace ox
