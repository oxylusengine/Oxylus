#pragma once

#include <SDL3/SDL_hints.h>
#include <SDL3/SDL_vulkan.h>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <gir/vulkan.hpp>
#include <gtest/gtest.h>
#include <loguru.hpp>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>

#ifdef OX_PLATFORM_LINUX
  #include <dlfcn.h>
  #include <link.h>
#endif

#include "Asset/AssetFile.hpp"
#include "Core/App.hpp"
#include "Render/RenderContext.hpp"
#include "Render/Window.hpp"

namespace ox {
// the device the engine itself creates, on a window of SDL's offscreen driver. Skips without a Vulkan device, and an
// error in the log fails the test, which `OX_GPU_VALIDATION=1` adds Vulkan's own validation to
// `OX_MESH_SHADERS=0` draws like a device without mesh shaders does
class GPUTest : public ::testing::Test {
protected:
  std::unique_ptr<App> app = {};
  option<Window> window = nullopt;
  std::atomic<u32> logged_errors = 0;
  // tests that provoke errors on purpose turn it off
  bool is_log_checked = true;
  // the context writes its config to the working directory
  std::filesystem::path previous_directory = std::filesystem::current_path();
  std::filesystem::path test_directory = std::filesystem::temp_directory_path() /
                                         ("oxylus-gpu-" +
                                          std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

  void SetUp() override {
    std::filesystem::create_directories(test_directory);
    std::filesystem::current_path(test_directory);

    loguru::add_callback(
      "gpu test errors",
      [](void* user, const loguru::Message&) -> void {
        static_cast<std::atomic<u32>*>(user)->fetch_add(1, std::memory_order_relaxed);
      },
      &logged_errors,
      loguru::Verbosity_ERROR
    );

    static char arg0[] = "GPUTest";
    static char* argv[] = {arg0, nullptr};
    app = std::make_unique<App>(1, argv);

    SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "offscreen");
    window = Window::create({.title = "GPUTest", .width = 64, .height = 64});
    ASSERT_TRUE(*window) << "SDL has no offscreen video driver";
    if (!has_vulkan_device()) {
      GTEST_SKIP() << "no Vulkan device";
    }

    auto context = std::make_unique<RenderContext>();
    context->create_context(*window, std::getenv("OX_GPU_VALIDATION") != nullptr);
    ASSERT_TRUE(context->vulkan);
    if (const auto* mesh_shaders = std::getenv("OX_MESH_SHADERS")) {
      context->context_cvar.cvar_mesh_shaders.set(std::atoi(mesh_shaders));
    }
    app->with_render_context(std::move(context));
  }

  void TearDown() override {
    retain_driver_modules();
    app.reset();
    if (window && *window) {
      window->destroy();
    }

    loguru::remove_callback("gpu test errors");
    std::filesystem::current_path(previous_directory);
    std::filesystem::remove_all(test_directory);
    if (is_log_checked) {
      EXPECT_EQ(logged_errors.load(std::memory_order_relaxed), 0u);
    }
  }

  static auto shader_pack(std::string_view name) -> option<AssetFile> {
    auto error = std::error_code{};
    const auto path = std::filesystem::canonical("/proc/self/exe", error).parent_path() / "Assets" / "Shaders" / name;

    return std::filesystem::exists(path, error) ? AssetFile::unpack(path) : nullopt;
  }

  // keeps driver process globals visible to leak checking after the Vulkan loader closes them
  static auto retain_driver_modules() -> void {
#ifdef OX_PLATFORM_LINUX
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

  // creating the context is fatal without a device. Plain Vulkan because vk-bootstrap keeps the functions of the first
  // instance it made, and the engine's instance needs more of them. The window has loaded the library by now
  static auto has_vulkan_device() -> bool {
    const auto get_proc_addr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(SDL_Vulkan_GetVkGetInstanceProcAddr());
    if (!get_proc_addr) {
      return false;
    }

    const auto create = reinterpret_cast<PFN_vkCreateInstance>(get_proc_addr(nullptr, "vkCreateInstance"));
    auto app_info = VkApplicationInfo{};
    app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app_info.apiVersion = VK_API_VERSION_1_3;
    auto create_info = VkInstanceCreateInfo{};
    create_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    create_info.pApplicationInfo = &app_info;
    auto instance = VkInstance{};
    if (!create || create(&create_info, nullptr, &instance) != VK_SUCCESS) {
      return false;
    }

    const auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(
      get_proc_addr(instance, "vkEnumeratePhysicalDevices")
    );
    const auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(get_proc_addr(instance, "vkDestroyInstance"));
    auto device_count = 0_u32;
    enumerate(instance, &device_count, nullptr);
    retain_driver_modules();
    destroy(instance, nullptr);

    return device_count != 0;
  }
};
} // namespace ox
