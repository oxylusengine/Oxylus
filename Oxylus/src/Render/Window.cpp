#include "Render/Window.hpp"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <array>
#include <basisu/encoder/basisu_enc.h>
#include <memory>
#include <ranges>
#include <string>
#include <vector>

#include "Core/App.hpp"
#include "Core/Base.hpp"
#include "Core/Enum.hpp"
#include "Core/Handle.hpp"
#include "Core/Input.hpp"
#include "UI/ImGuiRenderer.hpp"
#include "UI/RmlUI.hpp"
#include "Utils/Log.hpp"

#define LOG_SDL_ERROR(call) OX_LOG_ERROR("{}: {}", #call, SDL_GetError())

namespace ox {
struct FileDialogCallbackState {
  void* user_data = nullptr;
  void (*callback)(void* user_data, const c8* const* files, i32 filter) = nullptr;
  std::vector<std::string> filter_names = {};
  std::vector<std::string> filter_patterns = {};
  std::vector<SDL_DialogFileFilter> filters = {};
};

auto complete_file_dialog(void* user_data, const c8* const* files, const i32 filter) -> void {
  const auto state = std::unique_ptr<FileDialogCallbackState>(static_cast<FileDialogCallbackState*>(user_data));
  if (state->callback) {
    state->callback(state->user_data, files, filter);
  }
}

template <>
struct Handle<Window>::Impl {
  u32 width = {};
  u32 height = {};

  u32 logical_width = {};
  u32 logical_height = {};

  WindowCursor current_cursor = WindowCursor::Arrow;
  glm::uvec2 cursor_position = {};

  SDL_Window* handle = nullptr;
  u32 monitor_id = {};
  std::array<SDL_Cursor*, static_cast<usize>(WindowCursor::Count)> cursors = {};
  f32 window_dpi_scale = 1.0f;
  f32 window_content_scale = 1.0f;
  f32 refresh_rate = {};

  bool cursor_overridden = false;
};

auto load_vulkan_library() -> void {
#ifdef OX_PLATFORM_MACOSX
  if (const char* sdk_path = std::getenv("VULKAN_SDK")) {
    std::filesystem::path lib_path = sdk_path;
    lib_path /= "lib/libvulkan.1.dylib";

    if (std::filesystem::exists(lib_path)) {
      SDL_Vulkan_LoadLibrary(lib_path.string().c_str());
      return;
    }
  }

  // Fallback
  if (std::filesystem::exists("/usr/local/lib/libvulkan.1.dylib")) {
    SDL_Vulkan_LoadLibrary("/usr/local/lib/libvulkan.1.dylib");
    return;
  }
#endif

  SDL_Vulkan_LoadLibrary(nullptr);
}

auto Window::create(const WindowInfo& info) -> Window {
  ZoneScoped;

  if (!SDL_Init(SDL_INIT_EVENTS | SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
    OX_LOG_ERROR("Failed to initialize SDL! {}", SDL_GetError());
    return Handle(nullptr);
  }

  load_vulkan_library();

  const auto display = display_at(info.monitor);
  if (!display.has_value()) {
    OX_LOG_ERROR("No available displays!");
    return Handle(nullptr);
  }

  i32 new_pos_y = SDL_WINDOWPOS_UNDEFINED;
  i32 new_pos_x = SDL_WINDOWPOS_UNDEFINED;
  i32 new_width = static_cast<i32>(info.width);
  i32 new_height = static_cast<i32>(info.height);

  if (info.flags & WindowFlag::WorkAreaRelative) {
    new_pos_x = display->work_area.x;
    new_pos_y = display->work_area.y;
    new_width = display->work_area.z;
    new_height = display->work_area.w;
  } else if (info.flags & WindowFlag::Centered) {
    new_pos_x = SDL_WINDOWPOS_CENTERED;
    new_pos_y = SDL_WINDOWPOS_CENTERED;
  }

  u32 window_flags = SDL_WINDOW_VULKAN;
  if (info.flags & WindowFlag::Resizable) {
    window_flags |= SDL_WINDOW_RESIZABLE;
  }

  if (info.flags & WindowFlag::Borderless) {
    window_flags |= SDL_WINDOW_BORDERLESS;
  }

  if (info.flags & WindowFlag::Maximized) {
    window_flags |= SDL_WINDOW_MAXIMIZED;
  }

  if (info.flags & WindowFlag::Hidden) {
    window_flags |= SDL_WINDOW_HIDDEN;
  }

  const auto impl = new Impl;
  impl->width = static_cast<u32>(new_width);
  impl->height = static_cast<u32>(new_height);
  impl->monitor_id = info.monitor;
  impl->refresh_rate = display->refresh_rate;

  const auto window_properties = SDL_CreateProperties();
  SDL_SetStringProperty(window_properties, SDL_PROP_WINDOW_CREATE_TITLE_STRING, info.title.c_str());
  SDL_SetNumberProperty(window_properties, SDL_PROP_WINDOW_CREATE_X_NUMBER, new_pos_x);
  SDL_SetNumberProperty(window_properties, SDL_PROP_WINDOW_CREATE_Y_NUMBER, new_pos_y);
  SDL_SetNumberProperty(
    window_properties,
    SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER,
    static_cast<Sint64>(new_width * display->content_scale)
  );
  SDL_SetNumberProperty(
    window_properties,
    SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER,
    static_cast<Sint64>(new_height * display->content_scale)
  );
  if (info.flags & WindowFlag::HighPixelDensity) {
    SDL_SetBooleanProperty(window_properties, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);
    window_flags |= SDL_WINDOW_HIGH_PIXEL_DENSITY;
  }
  SDL_SetNumberProperty(window_properties, SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER, window_flags);

  impl->handle = SDL_CreateWindowWithProperties(window_properties);
  SDL_DestroyProperties(window_properties);

  impl->cursors = {
    nullptr,
    SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_DEFAULT),
    SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_TEXT),
    SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_MOVE),
    SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_NS_RESIZE),
    SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_EW_RESIZE),
    SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_NESW_RESIZE),
    SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_NWSE_RESIZE),
    SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_POINTER),
    SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_NOT_ALLOWED),
    SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_CROSSHAIR),
    SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_PROGRESS),
    SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_WAIT),
  };

  void* image_data = nullptr;
  int width = {}, height = {};
  auto icon_image = basisu::image{};
  if (info.icon.path.has_value()) {
    if (basisu::load_image(info.icon.path->c_str(), icon_image)) {
      image_data = icon_image.get_ptr();
      width = static_cast<int>(icon_image.get_width());
      height = static_cast<int>(icon_image.get_height());
    }
  } else if (info.icon.loaded.has_value()) {
    OX_CHECK_GT(info.icon.loaded->width, 0u);
    OX_CHECK_GT(info.icon.loaded->height, 0u);
    image_data = info.icon.loaded->data;
    width = info.icon.loaded->width;
    height = info.icon.loaded->height;
  }
  if (image_data != nullptr) {
    const auto surface = SDL_CreateSurfaceFrom(width, height, SDL_PIXELFORMAT_ABGR8888, image_data, width * 4);
    if (!SDL_SetWindowIcon(impl->handle, surface)) {
      LOG_SDL_ERROR(SDL_SetWindowIcon);
    }
    SDL_DestroySurface(surface);
  }

  i32 real_width;
  i32 real_height;
  SDL_GetWindowSizeInPixels(impl->handle, &real_width, &real_height);
  i32 logical_width;
  i32 logical_height;
  SDL_GetWindowSize(impl->handle, &logical_width, &logical_height);
  SDL_StartTextInput(impl->handle);

  impl->width = real_width;
  impl->height = real_height;

  impl->logical_width = logical_width;
  impl->logical_height = logical_height;

  f32 dpi_scale = SDL_GetWindowDisplayScale(impl->handle);
  if (dpi_scale <= 0.f) {
    LOG_SDL_ERROR(SDL_GetError);
    dpi_scale = 1.f;
  }

  impl->window_dpi_scale = dpi_scale;
  impl->window_content_scale = display->content_scale > 0.0f ? display->content_scale : 1.0f;

  const auto self = Window(impl);
  self.set_cursor(WindowCursor::Arrow);
  return self;
}

auto Window::destroy(this Window& self) -> void {
  ZoneScoped;

  if (!self.impl) {
    return;
  }

  if (!SDL_StopTextInput(self.impl->handle))
    LOG_SDL_ERROR(SDL_StopTextInput);
  for (auto* cursor : self.impl->cursors) {
    if (cursor) {
      SDL_DestroyCursor(cursor);
    }
  }
  SDL_DestroyWindow(self.impl->handle);
  delete self.impl;
  self.impl = nullptr;
}

auto Window::update(const Timestep& timestep) const -> void {
  auto& input = App::mod<Input>();
  input.update();

  WindowCallbacks window_callbacks = {};
  window_callbacks.user_data = nullptr;
  window_callbacks.on_resize = [](void* user_data, const glm::uvec2 size) {
    auto& event_system = App::get_event_system();
    std::ignore = event_system.emit<WindowResizeEvent>(WindowResizeEvent{.width = size.x, .height = size.y});
  };
  window_callbacks.on_close = [](void* user_data) {
    App::get()->should_stop();
  };

  window_callbacks.on_key = [](
                              void* user_data,
                              const u32 key_code,
                              const u32 scan_code,
                              const u16 mods,
                              const u32 instance_id,
                              const bool down,
                              const bool repeat
                            ) {
    auto& input_system = App::mod<Input>();
    const auto ox_scan_code = static_cast<ScanCode>(scan_code);
    const auto ox_mod = static_cast<ModCode>(mods);
    input_system.set_mod(ox_mod);

    if (
      App::has_mod<ImGuiRenderer>() && App::mod<ImGuiRenderer>().on_key(key_code, scan_code, mods, down, repeat) &&
      (down || !input_system.get_key_held(ox_scan_code))
    ) {
      // still release keys that the game received before the console opened
      return;
    }

    if (
      App::has_mod<RmlUI>() && App::mod<RmlUI>().process_key(key_code, mods, down, repeat) &&
      (down || !input_system.get_key_held(ox_scan_code))
    ) {
      // same as the console: a key the game saw go down still comes back up
      return;
    }

    // pressed and released both last until `Input::reset_pressed`, or a tap shorter than a frame would be lost
    if (down) {
      if (!repeat) {
        input_system.set_key_pressed(ox_scan_code, true);
      }
      input_system.set_key_held(ox_scan_code, true);
    } else {
      input_system.set_key_released(ox_scan_code, true);
      input_system.set_key_held(ox_scan_code, false);
    }
  };
  window_callbacks.on_text_input = [](void* user_data, const c8* text) {
    if (App::has_mod<ImGuiRenderer>() && App::mod<ImGuiRenderer>().on_text_input(text)) {
      return;
    }
    if (App::has_mod<RmlUI>()) {
      App::mod<RmlUI>().process_text(text);
    }
  };

  window_callbacks.on_mouse_pos = [](void* user_data, u32 instance_id, const glm::vec2 position, glm::vec2 relative) {
    if (App::has_mod<ImGuiRenderer>()) {
      auto& imgui_renderer = App::mod<ImGuiRenderer>();
      imgui_renderer.on_mouse_pos(position);
    }

    if (App::has_mod<RmlUI>()) {
      App::mod<RmlUI>().process_mouse_move({position.x, position.y});
    }

    auto& input_system = App::mod<Input>();
    input_system.set_mouse_position(position);
    input_system.set_mouse_position_rel(relative);
    input_system.set_mouse_moved(true);
  };

  window_callbacks.on_mouse_button = [](void* user_data, u32 instance_id, const u8 button, const bool down) {
    auto ox_mouse_button = static_cast<MouseCode>(button);

    if (App::has_mod<ImGuiRenderer>()) {
      auto& imgui_renderer = App::mod<ImGuiRenderer>();
      imgui_renderer.on_mouse_button(button, down);
    }

    if (App::has_mod<RmlUI>() && App::mod<RmlUI>().process_mouse_button(button, down)) {
      return;
    }

    auto& input_system = App::mod<Input>();
    if (down) {
      input_system.set_mouse_clicked(ox_mouse_button, true);
      input_system.set_mouse_held(ox_mouse_button, true);
    } else {
      input_system.set_mouse_released(ox_mouse_button, true);
      input_system.set_mouse_held(ox_mouse_button, false);
    }
  };
  window_callbacks.on_mouse_scroll = [](void* user_data, u32 instance_id, const glm::vec2 offset) {
    if (App::has_mod<ImGuiRenderer>()) {
      auto& imgui_renderer = App::mod<ImGuiRenderer>();
      imgui_renderer.on_mouse_scroll(offset);
    }

    if (App::has_mod<RmlUI>() && App::mod<RmlUI>().process_mouse_scroll(offset)) {
      return;
    }

    auto& input_system = App::mod<Input>();
    input_system.set_mouse_scroll_offset_y(offset.y);
  };

  window_callbacks.on_gamepad_axis = [](void* user_data, u8 axis, i16 value, u32 instance_id) {
    auto& input_system = App::mod<Input>();
    auto ox_axis_code = static_cast<GamepadAxisCode>(axis);
    // at rest rather than held back, the game must not keep the tilt it last saw
    const auto is_ui_axis = App::has_mod<RmlUI>() &&
                            App::mod<RmlUI>().process_gamepad_axis(instance_id, ox_axis_code, value);
    input_system.set_gamepad_axis(instance_id, ox_axis_code, is_ui_axis ? 0.0f : static_cast<f32>(value));
  };

  window_callbacks.on_gamepad = [](void* user_data, u32 button_code, u32 instance_id, bool down) {
    auto& input_system = App::mod<Input>();
    const auto ox_button_code = static_cast<GamepadButtonCode>(button_code);

    if (App::has_mod<RmlUI>() && App::mod<RmlUI>().process_gamepad_button(instance_id, ox_button_code, down)) {
      return;
    }

    if (down) {
      input_system.set_gamepad_button_pressed(instance_id, ox_button_code, true);
    } else {
      input_system.set_gamepad_button_released(instance_id, ox_button_code, true);
    }
  };

  window_callbacks.on_gamepad_added = [](void* user_data, u32 instance_id) {
    auto gamepad = SDL_OpenGamepad(instance_id);
    if (!gamepad) {
      LOG_SDL_ERROR(SDL_OpenGamepad);
    }
    auto name = SDL_GetGamepadName(gamepad);
    OX_LOG_INFO("Gamepad connected: {} ID: {}", name, instance_id);
  };

  impl->cursor_overridden = false;

  if (App::has_mod<RmlUI>()) {
    auto& rml_ui = App::mod<RmlUI>();
    rml_ui.is_mouse_locked = SDL_GetWindowRelativeMouseMode(impl->handle);

    // a stick held still while a menu opens sends nothing the UI could take
    if (rml_ui.wants_gamepad()) {
      for (const auto instance_id : input.input_data.gamepad_data_map | std::views::keys) {
        for (const auto axis :
             {GamepadAxisCode::AxisLeftX,
              GamepadAxisCode::AxisLeftY,
              GamepadAxisCode::AxisRightX,
              GamepadAxisCode::AxisRightY}) {
          if (input.get_gamepad_axis(instance_id, axis) != 0.0f) {
            input.set_gamepad_axis(instance_id, axis, 0.0f);
          }
        }
      }
    }
  }

  poll(window_callbacks);
}

auto Window::poll(const WindowCallbacks& callbacks) const -> void {
  ZoneScoped;

  SDL_Event e = {};
  while (SDL_PollEvent(&e) != 0) {
    switch (e.type) {
      case SDL_EVENT_WINDOW_RESIZED: {
        impl->logical_width = e.window.data1;
        impl->logical_height = e.window.data2;
        i32 pixel_w = {}, pixel_h = {};
        SDL_GetWindowSizeInPixels(impl->handle, &pixel_w, &pixel_h);
        impl->width = static_cast<u32>(pixel_w);
        impl->height = static_cast<u32>(pixel_h);

        if (callbacks.on_resize) {
          callbacks.on_resize(callbacks.user_data, {e.window.data1, e.window.data2});
        }
      } break;
      case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: {
        impl->width = static_cast<u32>(e.window.data1);
        impl->height = static_cast<u32>(e.window.data2);
      } break;
      case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED: {
        const f32 new_scale = SDL_GetWindowDisplayScale(impl->handle);
        if (new_scale > 0.0f) {
          impl->window_dpi_scale = new_scale;
        }

        const auto display_id = SDL_GetDisplayForWindow(impl->handle);
        if (display_id != 0) {
          const f32 new_content_scale = SDL_GetDisplayContentScale(display_id);
          if (new_content_scale > 0.0f) {
            impl->window_content_scale = new_content_scale;
          }
        }
      } break;
      case SDL_EVENT_WINDOW_RESTORED: {
        if (callbacks.on_resize) {
          callbacks.on_resize(callbacks.user_data, {e.window.data1, e.window.data2});
        }
        break;
      }
      case SDL_EVENT_QUIT: {
        if (callbacks.on_close) {
          callbacks.on_close(callbacks.user_data);
        }
      } break;

      case SDL_EVENT_KEYBOARD_ADDED: {
        if (callbacks.on_keyboard_added) {
          callbacks.on_keyboard_added(callbacks.user_data, e.kdevice.which);
        }
      }
      case SDL_EVENT_KEY_DOWN:
      case SDL_EVENT_KEY_UP  : {
        if (callbacks.on_key) {
          const auto state = e.type == SDL_EVENT_KEY_DOWN;
          callbacks.on_key(callbacks.user_data, e.key.key, e.key.scancode, e.key.mod, e.key.which, state, e.key.repeat);
        }
      } break;
      case SDL_EVENT_TEXT_INPUT: {
        if (callbacks.on_text_input) {
          callbacks.on_text_input(callbacks.user_data, e.text.text);
        }
      } break;

      case SDL_EVENT_MOUSE_MOTION: {
        if (callbacks.on_mouse_pos) {
          callbacks.on_mouse_pos(
            callbacks.user_data,
            e.motion.which,
            {e.motion.x, e.motion.y},
            {e.motion.xrel, e.motion.yrel}
          );
        }
      } break;
      case SDL_EVENT_MOUSE_BUTTON_DOWN:
      case SDL_EVENT_MOUSE_BUTTON_UP  : {
        if (callbacks.on_mouse_button) {
          const auto state = e.type == SDL_EVENT_MOUSE_BUTTON_DOWN;
          callbacks.on_mouse_button(callbacks.user_data, e.button.which, e.button.button, state);
        }
      } break;
      case SDL_EVENT_MOUSE_WHEEL: {
        if (callbacks.on_mouse_scroll) {
          callbacks.on_mouse_scroll(callbacks.user_data, e.motion.which, {e.wheel.x, e.wheel.y});
        }
      } break;

      case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        if (callbacks.on_gamepad_axis) {
          callbacks.on_gamepad_axis(callbacks.user_data, e.gaxis.axis, e.gaxis.value, e.gaxis.which);
        }
        break;
      }
      case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
      case SDL_EVENT_GAMEPAD_BUTTON_UP  : {
        if (callbacks.on_gamepad) {
          callbacks.on_gamepad(callbacks.user_data, e.gbutton.button, e.gbutton.which, e.gbutton.down);
        }
        break;
      }
      case SDL_EVENT_GAMEPAD_ADDED: {
        if (callbacks.on_gamepad_added) {
          callbacks.on_gamepad_added(callbacks.user_data, e.gdevice.which);
        }
        break;
      }

      default: break;
    }
  }
}

auto Window::display_at(const u32 monitor_id) -> option<SystemDisplay> {
  i32 display_count = 0;
  auto* display_ids = SDL_GetDisplays(&display_count);
  OX_DEFER(&) { SDL_free(display_ids); };

  if (display_count == 0 || display_ids == nullptr) {
    return nullopt;
  }

  const auto checking_display = display_ids[monitor_id];
  const char* monitor_name = SDL_GetDisplayName(checking_display);
  const auto* display_mode = SDL_GetDesktopDisplayMode(checking_display);
  if (display_mode == nullptr) {
    return nullopt;
  }

  SDL_Rect position_bounds = {};
  if (!SDL_GetDisplayBounds(checking_display, &position_bounds)) {
    LOG_SDL_ERROR(SDL_GetDisplayBounds);
    return nullopt;
  }

  SDL_Rect work_bounds = {};
  if (!SDL_GetDisplayUsableBounds(checking_display, &work_bounds)) {
    LOG_SDL_ERROR(SDL_GetDisplayUsableBounds);
    return nullopt;
  }

  const auto scale = SDL_GetDisplayContentScale(display_ids[monitor_id]);
  if (scale == 0.0f) {
    LOG_SDL_ERROR(SDL_GetError);
  }

  return SystemDisplay{
    .name = monitor_name,
    .position = {position_bounds.x, position_bounds.y},
    .work_area = {work_bounds.x, work_bounds.y, work_bounds.w, work_bounds.h},
    .resolution = {display_mode->w, display_mode->h},
    .refresh_rate = display_mode->refresh_rate,
    .content_scale = scale,
  };
}

auto Window::show_dialog(const ShowDialogInfo& info) const -> void {
  auto state = std::make_unique<FileDialogCallbackState>();
  state->user_data = info.user_data;
  state->callback = info.callback;

  if (info.kind != DialogKind::OpenFolder) {
    state->filter_names.reserve(info.filters.size());
    state->filter_patterns.reserve(info.filters.size());
    state->filters.reserve(info.filters.size());

    for (const auto& filter : info.filters) {
      state->filter_names.emplace_back(filter.name);
      state->filter_patterns.emplace_back(filter.pattern);
    }
    for (usize filter_index = 0; filter_index < info.filters.size(); ++filter_index) {
      state->filters.emplace_back(
        SDL_DialogFileFilter{
          .name = state->filter_names[filter_index].c_str(),
          .pattern = state->filter_patterns[filter_index].c_str(),
        }
      );
    }
  }

  const auto props = SDL_CreateProperties();
  OX_DEFER(&) { SDL_DestroyProperties(props); };

  if (!state->filters.empty()) {
    SDL_SetPointerProperty(props, SDL_PROP_FILE_DIALOG_FILTERS_POINTER, state->filters.data());
    SDL_SetNumberProperty(props, SDL_PROP_FILE_DIALOG_NFILTERS_NUMBER, static_cast<i32>(state->filters.size()));
  }
  SDL_SetPointerProperty(props, SDL_PROP_FILE_DIALOG_WINDOW_POINTER, impl->handle);
  SDL_SetStringProperty(props, SDL_PROP_FILE_DIALOG_LOCATION_STRING, info.default_path.string().c_str());
  SDL_SetBooleanProperty(props, SDL_PROP_FILE_DIALOG_MANY_BOOLEAN, info.multi_select);
  SDL_SetStringProperty(props, SDL_PROP_FILE_DIALOG_TITLE_STRING, std::string(info.title).c_str());

  auto* callback_state = state.release();

  switch (info.kind) {
    case DialogKind::OpenFile:
      SDL_ShowFileDialogWithProperties(SDL_FILEDIALOG_OPENFILE, complete_file_dialog, callback_state, props);
      break;
    case DialogKind::SaveFile:
      SDL_ShowFileDialogWithProperties(SDL_FILEDIALOG_SAVEFILE, complete_file_dialog, callback_state, props);
      break;
    case DialogKind::OpenFolder:
      SDL_ShowFileDialogWithProperties(SDL_FILEDIALOG_OPENFOLDER, complete_file_dialog, callback_state, props);
      break;
  }
}

auto Window::set_cursor(WindowCursor cursor) const -> void {
  ZoneScoped;

  if (impl->cursor_overridden)
    return;

  impl->current_cursor = cursor;
  if (!SDL_SetCursor(impl->cursors[static_cast<usize>(cursor)])) {
    LOG_SDL_ERROR(SDL_SetCursor);
  }
}

auto Window::set_cursor_override(WindowCursor cursor) const -> void {
  ZoneScoped;

  set_cursor(cursor);

  impl->cursor_overridden = true;
}

WindowCursor Window::get_cursor() const { return impl->current_cursor; }

void Window::show_cursor(bool show) const {
  ZoneScoped;

  if (show) {
    if (!SDL_ShowCursor()) {
      LOG_SDL_ERROR(SDL_ShowCursor);
    }
  } else {
    if (!SDL_HideCursor()) {
      LOG_SDL_ERROR(SDL_HideCursor);
    }
  }
}

auto Window::get_surface(VkInstance instance) const -> VkSurfaceKHR {
  VkSurfaceKHR surface = {};
  if (!SDL_Vulkan_CreateSurface(impl->handle, instance, nullptr, &surface)) {
    LOG_SDL_ERROR(SDL_Vulkan_CreateSurface);
    return nullptr;
  }
  return surface;
}

auto Window::get_vulkan_instance_extensions() const -> std::span<const c8* const> {
  u32 count = 0;
  const auto* extensions = SDL_Vulkan_GetInstanceExtensions(&count);
  if (!extensions) {
    LOG_SDL_ERROR(SDL_Vulkan_GetInstanceExtensions);
    return {};
  }

  return {extensions, count};
}

auto Window::get_size_in_pixels() const -> glm::ivec2 {
  i32 real_width;
  i32 real_height;
  SDL_GetWindowSizeInPixels(impl->handle, &real_width, &real_height);

  return {real_width, real_height};
}

auto Window::get_logical_size() const -> glm::ivec2 {
  return {static_cast<i32>(impl->logical_width), static_cast<i32>(impl->logical_height)};
}
auto Window::get_logical_width() const -> u32 { return impl->logical_width; }
auto Window::get_logical_height() const -> u32 { return impl->logical_height; }

auto Window::get_real_size() const -> glm::ivec2 {
  return {static_cast<i32>(impl->width), static_cast<i32>(impl->height)};
}
auto Window::get_real_width() const -> u32 { return impl->width; }
auto Window::get_real_height() const -> u32 { return impl->height; }

auto Window::get_handle() const -> void* { return impl->handle; }

auto Window::set_fullscreen(this const Window& self, bool is_wanted) -> void {
  ZoneScoped;

  if (!SDL_SetWindowFullscreen(self.impl->handle, is_wanted)) {
    LOG_SDL_ERROR(SDL_SetWindowFullscreen);
  }
}

auto Window::is_fullscreen(this const Window& self) -> bool {
  return (SDL_GetWindowFlags(self.impl->handle) & SDL_WINDOW_FULLSCREEN) != 0;
}

auto Window::get_dpi_scale() const -> f32 { return impl->window_dpi_scale; }
auto Window::get_content_scale() const -> f32 { return impl->window_content_scale; }

auto Window::get_refresh_rate() const -> f32 { return impl->refresh_rate; }
} // namespace ox
