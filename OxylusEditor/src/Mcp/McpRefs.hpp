#pragma once

#include <expected>
#include <filesystem>
#include <flecs.h>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "Core/Option.hpp"
#include "Core/Types.hpp"
#include "Core/UUID.hpp"
#include "Mcp/McpArgs.hpp"
#include "Scene/Scene.hpp"

namespace ox {
class Editor;
class EditorScene;

// an open scene, the active one when the argument is left out
struct SceneArg {
  EditorScene* editor_scene = nullptr;
  std::shared_ptr<Scene> scene = {};
};

// an existing file or folder of the project
struct ExistingPath {
  std::filesystem::path path = {};
};

// a path inside the project that may not exist yet
struct ProjectPath {
  std::filesystem::path path = {};
};

// what every tool that works on a scene derives its arguments from. Declared first, so entity and component
// arguments after it resolve in that scene
struct SceneArgs {
  SceneArg scene = {};

  auto declare(this auto& self, auto& args) -> void {
    args.optional("scene", self.scene, "scene id from editor_state, default the active scene");
  }
};

auto active_scene(Editor& editor) -> EditorScene*;

// what the hierarchy shows: a transform and no Hidden tag. Everything else in the world is invisible to MCP
auto is_scene_entity(flecs::entity entity) -> bool;
auto scene_roots(Scene& scene) -> std::vector<flecs::entity>;
auto scene_children(flecs::entity entity) -> std::vector<flecs::entity>;

// `#1234` is a flecs id, anything else is a path `A/B/C` of exact names
auto resolve_entity(Scene& scene, std::string_view ref) -> std::expected<flecs::entity, std::string>;

// empty for an unnamed entity
auto entity_name(flecs::entity entity) -> std::string;
auto entity_path(flecs::entity entity) -> std::string;
auto entity_ref_text(flecs::entity entity) -> std::string;

// a registered type an entity can carry: not an enum, primitive, opaque or container
auto is_component_type(flecs::world& world, flecs::id id) -> bool;
// `TransformComponent`
auto component_name(flecs::id component) -> std::string;
// `Transform`
auto component_display_name(flecs::id component) -> std::string;
auto known_components(Scene& scene) -> std::vector<flecs::id>;

auto resolve_component(Scene& scene, std::string_view name) -> std::expected<flecs::id, std::string>;

// a uuid, or the path of an asset's file: project-relative, absolute, or `assets_dir/...`
auto resolve_asset(std::string_view ref) -> std::expected<UUID, std::string>;

// relative to the project directory, virtual (`assets_dir/...`) or absolute. `..` and symlinks that leave the project
// are rejected
auto resolve_path(Editor& editor, std::string_view text, bool must_exist)
  -> std::expected<std::filesystem::path, std::string>;
// what tools print: relative to the project directory with '/' separators
auto project_relative_text(Editor& editor, const std::filesystem::path& path) -> std::string;

// selects the entity an agent just touched when the follow setting is on
auto follow(Editor& editor, EditorScene& scene, flecs::entity entity) -> void;

// for a tool's `aim`
auto aim_at(const EditorScene& scene, flecs::entity entity) -> AgentAim;
auto aim_at(const std::filesystem::path& path) -> AgentAim;
// the file the asset comes from
auto aim_at(const UUID& asset) -> AgentAim;

template <>
struct ArgType<SceneArg> {
  static auto schema(JsonWriter& writer) -> void {
    writer.key("type");
    writer.raw(R"(["string","integer"])");
  }
  static auto read(ArgContext& context, std::string_view path, simdjson::dom::element value, SceneArg& out)
    -> ArgStatus;
  static auto read_absent(ArgContext& context, std::string_view path, SceneArg& out) -> ArgStatus;
};

template <>
struct ArgType<flecs::entity> {
  static auto schema(JsonWriter& writer) -> void { writer["type"] = "string"; }
  static auto read(ArgContext& context, std::string_view path, simdjson::dom::element value, flecs::entity& out)
    -> ArgStatus;
};

template <>
struct ArgType<flecs::id> {
  static auto schema(JsonWriter& writer) -> void { writer["type"] = "string"; }
  static auto read(ArgContext& context, std::string_view path, simdjson::dom::element value, flecs::id& out)
    -> ArgStatus;
};

template <>
struct ArgType<UUID> {
  static auto schema(JsonWriter& writer) -> void { writer["type"] = "string"; }
  static auto read(ArgContext& context, std::string_view path, simdjson::dom::element value, UUID& out) -> ArgStatus;
};

template <>
struct ArgType<ExistingPath> {
  static auto schema(JsonWriter& writer) -> void { writer["type"] = "string"; }
  static auto read(ArgContext& context, std::string_view path, simdjson::dom::element value, ExistingPath& out)
    -> ArgStatus;
};

template <>
struct ArgType<ProjectPath> {
  static auto schema(JsonWriter& writer) -> void { writer["type"] = "string"; }
  static auto read(ArgContext& context, std::string_view path, simdjson::dom::element value, ProjectPath& out)
    -> ArgStatus;
};
} // namespace ox
