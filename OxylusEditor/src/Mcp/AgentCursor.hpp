#pragma once

#include <chrono>
#include <deque>
#include <filesystem>
#include <flecs.h>
#include <glm/vec2.hpp>
#include <glm/vec3.hpp>
#include <imgui.h>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "Core/Option.hpp"
#include "Core/Types.hpp"

namespace ox {
class Editor;
enum class SceneID : u64;

struct EntitySpot {
  SceneID scene = {};
  flecs::entity_t entity = 0;
};

struct WorldSpot {
  SceneID scene = {};
  glm::vec3 position = {};
};

// uv over the image of the viewport that shows the scene
struct ViewSpot {
  SceneID scene = {};
  glm::vec2 uv = {0.5f, 0.5f};
};

struct FileSpot {
  std::filesystem::path path = {};
};

struct PanelSpot {
  std::string window_id = {};
};

// where an agent works. Looked up on screen every frame, because panels, cameras and entities move. Nothing in here
// keeps a scene alive, a spot that is gone leaves the cursor where it is
using AgentSpot = std::variant<std::monostate, EntitySpot, WorldSpot, ViewSpot, FileSpot, PanelSpot>;

struct AgentAim {
  AgentSpot spot = {};
  // what is worked on, shown next to the cursor after the tool's title
  std::string subject = {};
};

// shows the person at the editor what an agent is doing. The server moves it to where a tool is about to act and holds
// an edit back until it got there
class AgentCursor {
public:
  // `backlog` calls wait behind this one, which makes the cursor hurry
  auto aim(this AgentCursor& self, std::string_view action, AgentAim aim, usize backlog) -> void;
  // also true after a short while, so a hidden window or a slow frame never holds an agent up for long
  auto has_arrived(this const AgentCursor& self) -> bool;
  auto click(this AgentCursor& self) -> void;
  // goes past what an edit touched, until the next `aim`
  auto visit(this AgentCursor& self, std::vector<AgentAim> touched) -> void;

  // panels call these right after drawing the item that stands for an entity or a file
  auto mark_item(this AgentCursor& self, flecs::entity entity) -> void;
  auto mark_item(this AgentCursor& self, const std::filesystem::path& path) -> void;

  // last in the frame, above everything else
  auto draw(this AgentCursor& self, Editor& editor, bool is_busy) -> void;

private:
  using Clock = std::chrono::steady_clock;

  std::string action = {};
  AgentAim target = {};
  std::deque<AgentAim> stops = {};
  // the target's item, when a panel drew it this frame
  option<ImVec2> marked = nullopt;

  option<glm::vec2> position = nullopt;
  glm::vec2 velocity = {};
  f32 smooth_time = 0.0f;
  bool is_there = true;
  Clock::time_point aimed_at = {};
  Clock::time_point arrived_at = {};

  f32 opacity = 0.0f;
  f32 ripple = 1.0f;

  auto set_target(this AgentCursor& self, AgentAim aim) -> void;
  auto next_stop(this AgentCursor& self) -> void;
  auto mark_last_item(this AgentCursor& self) -> void;
  auto locate(this const AgentCursor& self, Editor& editor) -> option<ImVec2>;
  auto move(this AgentCursor& self, glm::vec2 destination, f32 delta) -> void;
  auto draw_shape(this const AgentCursor& self, bool is_busy) -> void;
};
} // namespace ox
