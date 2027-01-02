#include <algorithm>
#include <cctype>
#include <string>
#include <utility>
#include <vector>

#include "Core/App.hpp"
#include "DotNetHosts.hpp"
#include "Render/Window.hpp"
#include "UI/ImGuiRenderer.hpp"
#include "UI/RuntimeConsole.hpp"
#include "Utils/Timestep.hpp"

namespace ox {
static auto resize_handler = HandlerId{};
static auto is_subscribed = false;
static auto console_commands = std::vector<std::string>();

static auto window_size(OxWindowSize* size) -> void {
  *size = {};
  if (!App::get() || !App::has_window()) {
    return;
  }

  const auto& window = App::get_window();
  const auto pixels = window.get_size_in_pixels();
  const auto logical = window.get_logical_size();
  *size = OxWindowSize{.pixels_x = pixels.x, .pixels_y = pixels.y, .logical_x = logical.x, .logical_y = logical.y};
}

static auto window_is_fullscreen() -> bool {
  return App::get() && App::has_window() && App::get_window().is_fullscreen();
}

static auto window_set_fullscreen(bool is_wanted) -> void {
  if (App::get() && App::has_window()) {
    App::get_window().set_fullscreen(is_wanted);
  }
}

static auto time_max_frame_time() -> f64 { return App::get() ? App::get_timestep().get_max_frame_time() : -1.0; }

// the app owns its timestep mutable, only the accessor hands it out const
static auto time_set_max_frame_time(f64 millis) -> void {
  if (App::get()) {
    const_cast<Timestep&>(App::get_timestep()).set_max_frame_time(millis);
  }
}

static auto time_reset_max_frame_time() -> void {
  if (App::get()) {
    const_cast<Timestep&>(App::get_timestep()).reset_max_frame_time();
  }
}

static auto app_quit() -> void {
  if (App::get()) {
    App::get()->should_stop();
  }
}

static auto runtime_console() -> RuntimeConsole* {
  if (!App::get() || !App::has_mod<ImGuiRenderer>()) {
    return nullptr;
  }

  return App::mod<ImGuiRenderer>().get_console();
}

static auto console_register(OxStringView name, OxStringView description, i32 binding) -> OxStatus {
  auto* console = runtime_console();
  if (!console) {
    return OxStatus::NotFound;
  }

  const auto command = std::string(name.data, name.length);
  const auto is_blank = [](char c) { return std::isspace(static_cast<unsigned char>(c)) != 0; };
  if (command.empty() || std::ranges::any_of(command, is_blank)) {
    OX_LOG_WARN("Couldn't register console command '{}': a name can't be empty or contain whitespace", command);
    return OxStatus::InvalidArgument;
  }

  if (console->has_command(command)) {
    OX_LOG_WARN("Couldn't register console command '{}': the name is taken", command);
    return OxStatus::InvalidArgument;
  }

  console->register_command(
    command,
    {},
    [binding](const RuntimeConsole::ParsedCommandValue& value) {
      if (const auto* managed = managed_api()) {
        const auto& text = value.as_string();
        managed->console_command(binding, OxStringView{.data = text.data(), .length = text.size()});
      }
    },
    std::string(description.data, description.length)
  );
  console_commands.push_back(command);
  return OxStatus::Ok;
}

static auto console_unregister(OxStringView name) -> void {
  const auto command = std::string(name.data, name.length);
  const auto it = std::ranges::find(console_commands, command);
  if (it == console_commands.end()) {
    return;
  }

  console_commands.erase(it);
  if (auto* console = runtime_console()) {
    console->unregister_command(command);
  }
}

auto subscribe_window_events() -> void {
  if (is_subscribed || !App::get()) {
    return;
  }

  const auto handler = App::get_event_system().subscribe<WindowResizeEvent>([](const WindowResizeEvent& event) {
    if (const auto* managed = managed_api()) {
      managed->window_resized(event.width, event.height);
    }
  });
  if (handler) {
    resize_handler = *handler;
    is_subscribed = true;
  }
}

auto release_window_events() -> void {
  if (!is_subscribed || !App::get()) {
    return;
  }

  std::ignore = App::get_event_system().unsubscribe<WindowResizeEvent>(resize_handler);
  is_subscribed = false;
}

auto release_console() -> void {
  if (auto* console = runtime_console()) {
    for (const auto& command : console_commands) {
      console->unregister_command(command);
    }
  }

  console_commands.clear();
}

auto fill_app_api(OxNativeApi& api) -> void {
  api.window_size = window_size;
  api.window_is_fullscreen = window_is_fullscreen;
  api.window_set_fullscreen = window_set_fullscreen;
  api.time_max_frame_time = time_max_frame_time;
  api.time_set_max_frame_time = time_set_max_frame_time;
  api.time_reset_max_frame_time = time_reset_max_frame_time;
  api.app_quit = app_quit;
  api.console_register = console_register;
  api.console_unregister = console_unregister;
}
} // namespace ox
