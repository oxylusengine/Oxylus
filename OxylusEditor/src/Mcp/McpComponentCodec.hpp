#pragma once

#include <expected>
#include <flecs.h>
#include <simdjson.h>
#include <string>
#include <vector>

#include "Core/UUID.hpp"
#include "Scene/Scene.hpp"
#include "Utils/JsonWriter.hpp"

namespace ox {
// Agents read and write components in a friendlier form than scene files use: enums by name, assets by path, vectors
// as arrays and rotations as euler angles. Applying an edit is left to `Scene::json_to_component`

// writes one JSON object value and adds the assets its fields name to `assets`
auto write_component(
  JsonWriter& writer, flecs::world& world, flecs::id component, const void* data, std::vector<UUID>& assets
) -> void;

// checks every field an agent gave and translates them to what `Scene::json_to_component` reads
auto translate_component_patch(Scene& scene, flecs::id component, simdjson::dom::object patch)
  -> std::expected<std::string, std::string>;

auto write_component_schema(JsonWriter& writer, Scene& scene, flecs::id component) -> void;
} // namespace ox
