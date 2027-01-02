#pragma once

#include <ankerl/unordered_dense.h>
#include <expected>
#include <glm/ext/vector_float2.hpp>
#include <string>
#include <unordered_map>
#include <vector>

#include "Core/Keycodes.hpp"
#include "Core/Option.hpp"

namespace ox {
struct Window;

enum class BindingError { ActionNotFound, InvalidInput, ContextNotFound };

enum class InputType : u8 { Any, Keyboard, MouseButton, MouseAxis, GamepadButton, GamepadAxis };

struct InputCode {
  ScanCode scan_code = ScanCode::Unknown;
  MouseCode mouse_code = MouseCode::Left;
  GamepadButtonCode gamepad_button_code = GamepadButtonCode::None;
  GamepadAxisCode gamepad_axis_code = GamepadAxisCode::None;
  MouseAxisCode mouse_axis_code = MouseAxisCode::None;
  ModCode mod_code = ModCode::None;

  // For axes: which direction counts as "pressed"
  enum class AxisDirection { Positive, Negative, Both };
  AxisDirection axis_direction = AxisDirection::Both;

  InputType type;

  InputCode(ScanCode scan_code_ = ScanCode::Unknown, ModCode mod_code_ = ModCode::None)
      : scan_code(scan_code_),
        mod_code(mod_code_),
        type(InputType::Keyboard) {}

  InputCode(MouseCode mouse_code_ = MouseCode::Left, ModCode mod_code_ = ModCode::None)
      : mouse_code(mouse_code_),
        mod_code(mod_code_),
        type(InputType::MouseButton) {}

  InputCode(MouseAxisCode mouse_axis_ = MouseAxisCode::AxisX)
      : mouse_axis_code(mouse_axis_),
        type(InputType::MouseAxis) {}

  InputCode(GamepadButtonCode gamepad_button_code_ = GamepadButtonCode::None, ModCode mod_code_ = ModCode::None)
      : gamepad_button_code(gamepad_button_code_),
        mod_code(mod_code_),
        type(InputType::GamepadButton) {}

  InputCode(
    GamepadAxisCode gamepad_axis_code_ = GamepadAxisCode::None, AxisDirection axis_direction_ = AxisDirection::Both
  )
      : gamepad_axis_code(gamepad_axis_code_),
        axis_direction(axis_direction_),
        type(InputType::GamepadAxis) {}

  bool operator==(const InputCode&) const = default;

  struct Hash {
    usize operator()(const InputCode& ic) const {
      usize h1 = std::hash<i32>{}(static_cast<int>(ic.type));
      usize h2 = {};
      switch (ic.type) {
        case InputType::Any          : break;
        case InputType::Keyboard     : h2 = std::hash<u16>{}(static_cast<u16>(ic.scan_code)); break;
        case InputType::MouseButton  : h2 = std::hash<u16>{}(static_cast<u16>(ic.mouse_code)); break;
        case InputType::MouseAxis    : break;
        case InputType::GamepadButton: h2 = std::hash<u16>{}(static_cast<i16>(ic.gamepad_button_code)); break;
        case InputType::GamepadAxis  : h2 = std::hash<u16>{}(static_cast<i16>(ic.gamepad_axis_code)); break;
      }
      usize h3 = std::hash<u16>{}(static_cast<u16>(ic.mod_code));
      return h1 ^ (h2 << 1) ^ (h3 << 2);
    }
  };
};

enum class ActionType {
  Button, // Digital on/off
  Axis    // Analog -1 to 1
};

struct ActionContext {
  std::string_view action_id = {};
  u32 instance_id = 0;
  glm::vec2 axis_value = {}; // For axis actions
};

struct ActionBinding {
  std::string action_id = {};
  std::vector<InputCode> primary_inputs = {};
  std::vector<InputCode> secondary_inputs = {};
  std::string context = "default";
  std::function<void(const ActionContext&)> on_pressed_callback = nullptr;
  std::function<void(const ActionContext&)> on_released_callback = nullptr;
  std::function<void(const ActionContext&)> on_held_callback = nullptr;
  std::function<void(const ActionContext&)> on_mouse_axis_callback = nullptr;
  std::function<void(const ActionContext&)> on_gamepad_axis_callback = nullptr;

  // Axis-specific settings
  f32 dead_zone = 0.15f;
  f32 sensitivity = 1.0f;
  bool invert = false;
};

class Input {
public:
  constexpr static auto MODULE_NAME = "Input";

  constexpr static auto DEFAULT_INSTANCE_ID = 0_u32;

  enum class CursorState { Disabled = 0x00034003, Normal = 0x00034001, Hidden = 0x00034002 };

  auto init() -> std::expected<void, std::string>;
  auto deinit() -> std::expected<void, std::string>;

  auto update() -> void;

  auto reset_pressed() -> void;
  auto reset() -> void;

  /// Binding
  auto get_bindings(this const Input& self) -> std::unordered_multimap<std::string, ActionBinding>;
  auto get_binding(this const Input& self, std::string_view action_id) -> const ActionBinding*;
  auto get_active_binding(this const Input& self, std::string_view action_id) -> const ActionBinding*;
  auto bind_action(this Input& self, ActionBinding binding) -> std::expected<void, BindingError>;
  auto unbind_action(this Input& self, std::string action_id) -> std::expected<void, BindingError>;
  auto rebind_action(
    this Input& self,
    std::string_view action_id,
    std::vector<InputCode> new_primary,
    std::vector<InputCode> new_secondary = {}
  ) -> std::expected<void, BindingError>;

  auto set_context(this Input& self, std::string_view context) -> void;
  auto push_context(this Input& self, std::string_view context) -> void;
  auto pop_context(this Input& self) -> void;
  auto get_active_context(this const Input& self) -> std::string_view;
  // a persistent context's bindings stay active whatever the active context is
  auto set_context_persistent(this Input& self, std::string_view context, bool is_persistent) -> void;

  auto get_action_pressed(this const Input& self, std::string_view action_id, u32 instance_id = 0) -> bool;
  auto get_action_released(this const Input& self, std::string_view action_id, u32 instance_id = 0) -> bool;
  auto get_action_held(this const Input& self, std::string_view action_id, u32 instance_id = 0) -> bool;
  auto get_action_axis(this const Input& self, std::string_view action_id, u32 instance_id = 0) -> glm::vec2;

  /// Keyboard
  auto get_key_pressed(this const Input& self, const ScanCode key) -> bool;
  auto get_key_released(this const Input& self, const ScanCode key) -> bool;
  auto get_key_held(this const Input& self, const ScanCode key) -> bool;

  // Returns the array of key states with numkeys to index the array.
  auto get_keyboard_state(this const Input& self) -> std::pair<u32, const bool*>;
  auto get_mod_state(this const Input& self) -> ModCode;

  /// Mouse
  auto get_mouse_clicked(this const Input& self, const MouseCode key) -> bool;
  auto get_mouse_released(this const Input& self, const MouseCode key) -> bool;
  auto get_mouse_held(this const Input& self, const MouseCode key) -> bool;
  auto get_mouse_position(this const Input& self) -> glm::vec2;
  auto get_mouse_position_rel(this const Input& self) -> glm::vec2;
  auto get_mouse_offset_x(this const Input& self) -> f32;
  auto get_mouse_offset_y(this const Input& self) -> f32;
  auto get_mouse_scroll_offset_y(this const Input& self) -> f32;
  auto get_mouse_moved(this const Input& self) -> bool;

  auto set_mouse_position_global(float x, float y) -> void;
  auto set_mouse_position_window(const Window& window, glm::vec2 position) -> void;

  auto get_relative_mouse_mode_window(const Window& window) -> bool;
  auto set_relative_mouse_mode_window(const Window& window, bool enabled) -> void;

  /// Gamepad
  auto get_gamepad_repeat_delay(this const Input& self) -> std::chrono::nanoseconds;
  auto set_gamepad_repeat_delay(this Input& self, std::chrono::nanoseconds delay) -> void;
  auto get_gamepad_button_pressed(this const Input& self, u32 instance_id, const GamepadButtonCode button) -> bool;
  auto get_gamepad_button_released(this const Input& self, u32 instance_id, const GamepadButtonCode button) -> bool;
  auto get_gamepad_button_held(this const Input& self, u32 instance_id, const GamepadButtonCode button) -> bool;
  auto get_gamepad_axis(this const Input& self, u32 instance_id, const GamepadAxisCode axis) -> f32;

  // Utility
  static auto get_key_name(KeyCode key) -> std::string_view;
  static auto get_key_code_from_scan_code(ScanCode scan_code) -> KeyCode;
  static auto get_scan_code_from_key_code(KeyCode key_code) -> ScanCode;

private:
  friend struct Window;

  struct InputData {
    ModCode mod_code = {};

    struct KeyboardData {
      ankerl::unordered_dense::map<ScanCode, bool> scancode_pressed = {};
      ankerl::unordered_dense::map<ScanCode, bool> scancode_released = {};
      ankerl::unordered_dense::map<ScanCode, bool> scancode_held = {};
    };

    KeyboardData keyboard_data = {};

    struct MouseData {
      ankerl::unordered_dense::map<MouseCode, bool> mouse_pressed = {};
      ankerl::unordered_dense::map<MouseCode, bool> mouse_released = {};
      ankerl::unordered_dense::map<MouseCode, bool> mouse_held = {};

      glm::vec2 mouse_pos = {};
      glm::vec2 mouse_pos_rel = {};
      f32 mouse_offset_x = {};
      f32 mouse_offset_y = {};
      f32 scroll_offset_y = {};
      bool mouse_moved = false;
    };

    MouseData mouse_data = {};

    struct GamepadData {
      ankerl::unordered_dense::map<GamepadButtonCode, bool> gamepad_pressed = {};
      ankerl::unordered_dense::map<GamepadButtonCode, bool> gamepad_released = {};
      ankerl::unordered_dense::map<GamepadButtonCode, bool> gamepad_held = {};

      ankerl::unordered_dense::map<GamepadAxisCode, f32> gamepad_axises = {};

      u64 next_repeat_time = 0;
    };

    // Gamepad instance ID to data
    ankerl::unordered_dense::map<u32, GamepadData> gamepad_data_map = {};
  };

  InputData input_data = {};

  CursorState cursor_state = CursorState::Normal;

  std::string active_context = "default";
  std::vector<std::string> context_stack = {};
  std::vector<std::string> persistent_contexts = {};
  std::unordered_multimap<std::string, ActionBinding> action_bindings = {};
  std::unordered_multimap<InputCode, std::string, InputCode::Hash> input_to_actions = {};
  std::chrono::nanoseconds gamepad_repeat_delay = std::chrono::nanoseconds(500);
  std::chrono::nanoseconds gamepad_interval = std::chrono::nanoseconds(50);

  auto set_mod(const ModCode mod) -> void;

  auto set_key_pressed(const ScanCode scan_code, const bool state) -> void;
  void set_key_released(const ScanCode scan_code, const bool state);
  void set_key_held(const ScanCode scan_code, const bool state);

  void set_mouse_clicked(const MouseCode key, const bool state);
  void set_mouse_released(const MouseCode key, const bool state);
  void set_mouse_held(const MouseCode key, const bool state);
  void set_mouse_position(const glm::vec2& position);
  void set_mouse_position_rel(const glm::vec2& delta);
  void set_mouse_scroll_offset_y(const f32 offset);
  void set_mouse_moved(bool state);

  auto set_gamepad_button_pressed(u32 instance_id, const GamepadButtonCode button, const bool state) -> void;
  auto set_gamepad_button_released(u32 instance_id, const GamepadButtonCode button, const bool state) -> void;
  auto set_gamepad_axis(u32 instance_id, const GamepadAxisCode axis, f32 value) -> void;

  enum class InputState { None, Pressed, Released, Held };
  struct CallbackInfo {
    f32 axis_value = 0.f;
    glm::vec2 axis_vec2_value = {};
  };
  // with `changed`, only for bindings on that key or button: others can still be pressed or released this frame
  auto do_callback(
    this const Input& self,
    const ActionBinding& binding,
    u32 instance_id,
    InputState state,
    InputType callback_type,
    const option<InputCode>& changed = nullopt
  ) -> void;
  auto check_input_active(this const Input& self, const InputCode& input, u32 instance_id, InputState check_state)
    -> bool;
  auto check_input_axis(this const Input& self, const InputCode& input, const u32 instance_id, InputType check_type)
    -> option<glm::vec2>;

  auto is_context_active(this const Input& self, std::string_view context) -> bool;
  auto find_conflicts(this const Input& self, const ActionBinding& binding) -> std::vector<std::string>;
  auto add_to_reverse_map(this Input& self, const ActionBinding& binding) -> void;
  auto remove_from_reverse_map(this Input& self, const ActionBinding& binding) -> void;
};
} // namespace ox
