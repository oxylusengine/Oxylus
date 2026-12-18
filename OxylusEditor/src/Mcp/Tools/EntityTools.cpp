#include <algorithm>
#include <ankerl/unordered_dense.h>
#include <flecs/addons/meta.h>
#include <fmt/format.h>
#include <functional>
#include <ranges>
#include <tracy/Tracy.hpp>

#include "Actions/EntityActions.hpp"
#include "Asset/AssetManager.hpp"
#include "Core/App.hpp"
#include "Editor.hpp"
#include "Mcp/McpArgs.hpp"
#include "Mcp/McpComponentCodec.hpp"
#include "Mcp/McpRefs.hpp"
#include "Mcp/McpTools.hpp"
#include "Panels/SceneHierarchyPanel.hpp"
#include "Utils/SceneManager.hpp"
#include "Utils/StringUtils.hpp"

namespace ox {
constexpr static f64 MAX_EDITS = 200.0;
constexpr static usize MAX_CURSOR_STOPS = 6;

// component name to the fields to set
using ComponentPatches = NamedArgs<simdjson::dom::object>;

template <>
struct ArgEnum<EntityPreset> {
  constexpr static auto VALUES = [] {
    auto values = std::array<std::pair<std::string_view, EntityPreset>, ENTITY_PRESETS.size()>{};
    std::ranges::transform(ENTITY_PRESETS, values.begin(), [](const EntityPresetInfo& info) {
      return std::pair(info.name, info.preset);
    });

    return values;
  }();
};

// one tool call's edits, which land in the undo history as one step
struct EntityEdit {
  Editor& editor;
  EditorScene& editor_scene;
  EditTransaction tx;
  std::string report = {};
  flecs::entity last = flecs::entity::null();
  // the first few entities, which the agent cursor goes past afterwards
  std::vector<AgentAim> cursor_stops = {};

  auto touch(this EntityEdit& self, const std::string_view verb, const flecs::entity entity) -> void {
    self.last = entity;
    if (self.cursor_stops.size() < MAX_CURSOR_STOPS) {
      self.cursor_stops.push_back(aim_at(self.editor_scene, entity));
    }

    self.report += fmt::format("{} {}\n", verb, entity_ref_text(entity));
  }
};

// runs `edit`, which returns an error to undo everything it did
template <typename Fn>
static auto edit_entities(Editor& editor, const SceneArg& scene, const std::string_view tool, Fn&& edit) -> ToolResult {
  auto state = EntityEdit{
    .editor = editor,
    .editor_scene = *scene.editor_scene,
    .tx = begin_edit(editor, *scene.scene, fmt::format("mcp: {}", tool)),
  };

  if (const auto status = std::forward<Fn>(edit)(state); !status) {
    const auto is_undone = state.tx.rollback();
    return std::unexpected(
      fmt::format(
        "{}. {}",
        status.error(),
        is_undone ? "Nothing was applied"
                  : "The scene is in Play mode, so the edits before this one were applied and can't be undone"
      )
    );
  }

  if (!state.tx.is_recording) {
    state.report += "note: the scene is in Play mode, this edit is not undoable and is lost at Stop\n";
  }

  state.tx.commit();
  editor.agent_cursor.visit(std::move(state.cursor_stops));
  if (state.last.id() != 0 && state.last.is_alive()) {
    follow(editor, state.editor_scene, state.last);
  }

  return state.report;
}

static auto patch_component(
  EntityEdit& edit, const flecs::entity entity, const flecs::id component, const simdjson::dom::object patch
) -> ArgStatus {
  if (patch.size() == 0) {
    return {};
  }

  const auto json = translate_component_patch(edit.tx.scene, component, patch);
  if (!json) {
    return std::unexpected(json.error());
  }

  return set_component_fields(edit.tx, entity, component, *json);
}

static auto patch_components(
  EntityEdit& edit, const flecs::entity entity, const ComponentPatches& patches, const bool can_add
) -> ArgStatus {
  for (const auto& [name, patch] : patches.items) {
    const auto component = resolve_component(edit.tx.scene, name);
    if (!component) {
      return std::unexpected(component.error());
    }

    if (can_add && !entity.has(*component)) {
      if (auto added = add_component(edit.tx, entity, *component); !added) {
        return added;
      }
    }

    if (auto patched = patch_component(edit, entity, *component, patch); !patched) {
      return patched;
    }
  }

  return {};
}

using ComponentNames = ankerl::unordered_dense::map<flecs::entity_t, std::string>;

static auto component_names(Scene& scene) -> ComponentNames {
  auto names = ComponentNames();
  for (const auto component : known_components(scene)) {
    names.emplace(component.raw_id(), component_display_name(component));
  }

  return names;
}

struct EntityTreeArgs : SceneArgs {
  option<flecs::entity> root = nullopt;
  u32 depth = 0;
  std::string filter = {};
  bool components = true;
  PageArgs page = {.limit = 500};

  auto declare(this auto& self, auto& args) -> void {
    self.SceneArgs::declare(args);
    args.optional("root", self.root, "entity path or #id to start from, default all roots");
    args.optional("depth", self.depth, "levels to show, 1 is only the root, 0 is all of them");
    args.optional("filter", self.filter, "case-insensitive name substring, matches are shown with their ancestors");
    args.optional("components", self.components, "list component names");
    self.page.declare(args);
  }

  auto aim(this const EntityTreeArgs&, Editor& editor) -> AgentAim {
    return {.spot = PanelSpot{.window_id = editor.editor_panel_registry.get<SceneHierarchyPanel>().get_id()}};
  }
};

struct TreeWalk {
  const EntityTreeArgs& args;
  ComponentNames names = {};
  std::vector<std::string> lines = {};

  auto line(this const TreeWalk& self, flecs::entity entity, u32 level) -> std::string;
  // true when the entity or anything under it matches the filter, which is when it is listed
  auto visit(this TreeWalk& self, flecs::entity entity, u32 level) -> bool;
};

auto TreeWalk::line(this const TreeWalk& self, const flecs::entity entity, const u32 level) -> std::string {
  auto text = fmt::format("{:{}}#{} {}", "", level * 2, entity.id(), entity_name(entity));
  if (!entity.enabled()) {
    text += " (disabled)";
  }

  if (!self.args.components) {
    return text;
  }

  auto components = std::string();
  entity.each([&](const flecs::id id) {
    if (const auto found = self.names.find(id.raw_id()); found != self.names.end()) {
      components += fmt::format("{}{}", components.empty() ? "" : ", ", found->second);
    }
  });

  return components.empty() ? text : fmt::format("{} [{}]", text, components);
}

auto TreeWalk::visit(this TreeWalk& self, const flecs::entity entity, const u32 level) -> bool {
  const auto position = self.lines.size();
  self.lines.push_back(self.line(entity, level));

  auto is_listed = StringUtils::icontains(entity_name(entity), self.args.filter);
  if (self.args.depth == 0 || level + 1 < self.args.depth) {
    for (const auto child : scene_children(entity)) {
      is_listed = self.visit(child, level + 1) || is_listed;
    }
  }

  if (!is_listed) {
    self.lines.resize(position);
  }

  return is_listed;
}

static auto entity_tree(Editor&, const EntityTreeArgs& args) -> ToolResult {
  ZoneScoped;

  auto& scene = *args.scene.scene;
  auto walk = TreeWalk{.args = args, .names = component_names(scene)};
  const auto roots = args.root.has_value() ? std::vector{*args.root} : scene_roots(scene);
  for (const auto root : roots) {
    walk.visit(root, 0);
  }

  return page_text(walk.lines, args.page);
}

struct EntityFindArgs : SceneArgs {
  std::string name = {};
  std::vector<flecs::id> components = {};
  PageArgs page = {.limit = 100};

  auto declare(this auto& self, auto& args) -> void {
    self.SceneArgs::declare(args);
    args.optional("name", self.name, "case-insensitive name substring");
    args.optional("components", self.components, "component names the entity must all have");
    self.page.declare(args);
  }

  auto aim(this const EntityFindArgs&, Editor& editor) -> AgentAim {
    return {.spot = PanelSpot{.window_id = editor.editor_panel_registry.get<SceneHierarchyPanel>().get_id()}};
  }
};

static auto entity_find(Editor&, const EntityFindArgs& args) -> ToolResult {
  ZoneScoped;

  auto lines = std::vector<std::string>();
  const auto visit = [&args, &lines](const auto& visit_next, const flecs::entity entity) -> void {
    const auto has_all = std::ranges::all_of(args.components, [entity](const flecs::id id) { return entity.has(id); });
    if (has_all && StringUtils::icontains(entity_name(entity), args.name)) {
      lines.push_back(entity_ref_text(entity));
    }

    for (const auto child : scene_children(entity)) {
      visit_next(visit_next, child);
    }
  };

  for (const auto root : scene_roots(*args.scene.scene)) {
    visit(visit, root);
  }

  return page_text(lines, args.page);
}

struct EntityGetArgs : SceneArgs {
  std::vector<flecs::entity> entities = {};
  std::vector<flecs::id> components = {};

  auto declare(this auto& self, auto& args) -> void {
    self.SceneArgs::declare(args);
    args.required("entities", self.entities, "entity paths or #ids", {.min = 1, .max = 50});
    args.optional("components", self.components, "only return these components, default all");
  }

  auto aim(this const EntityGetArgs& self, Editor&) -> AgentAim {
    return aim_at(*self.scene.editor_scene, self.entities.front());
  }
};

static auto write_entity(
  JsonWriter& writer,
  Scene& scene,
  const flecs::entity entity,
  const ComponentNames& names,
  const std::span<const flecs::id> wanted,
  std::vector<UUID>& assets
) -> void {
  writer.begin_obj();
  writer["id"] = fmt::format("#{}", entity.id());
  writer["path"] = entity_path(entity);
  writer["enabled"] = entity.enabled();

  writer.key("parent");
  if (const auto parent = entity.parent(); is_scene_entity(parent)) {
    writer.str(entity_ref_text(parent));
  } else {
    writer.raw("null");
  }

  writer.key("children");
  writer.begin_array();
  for (const auto child : scene_children(entity)) {
    writer.str(entity_ref_text(child));
  }
  writer.end_array();

  auto tags = std::vector<std::string>();
  writer.key("components");
  writer.begin_obj();
  entity.each([&](const flecs::id id) {
    if (!id.is_entity()) {
      return;
    }

    if (!names.contains(id.raw_id())) {
      const auto type = id.entity();
      if (!type.has<flecs::Component>() && !std::string_view(type.path().c_str()).starts_with("::flecs")) {
        tags.push_back(entity_name(type));
      }

      return;
    }

    if (!wanted.empty() && !std::ranges::contains(wanted, id.raw_id(), &flecs::id::raw_id)) {
      return;
    }

    writer.key(component_name(id));
    write_component(writer, scene.world, id, ecs_get_id(scene.world, entity.id(), id.raw_id()), assets);
  });
  writer.end_obj();

  writer.key("tags");
  writer.begin_array();
  for (const auto& tag : tags) {
    writer.str(tag);
  }
  writer.end_array();
  writer.end_obj();
}

static auto entity_get(Editor&, const EntityGetArgs& args) -> ToolResult {
  ZoneScoped;

  auto& scene = *args.scene.scene;
  const auto names = component_names(scene);
  auto assets = std::vector<UUID>();

  auto writer = JsonWriter::compact();
  writer.begin_obj();
  writer.key("entities");
  writer.begin_array();
  for (const auto entity : args.entities) {
    write_entity(writer, scene, entity, names, args.components, assets);
  }
  writer.end_array();

  auto seen = ankerl::unordered_dense::set<UUID>();
  writer.key("assets");
  writer.begin_obj();
  for (const auto& uuid : assets) {
    const auto asset = App::mod<AssetManager>().get_asset(uuid);
    if (!asset || !seen.insert(uuid).second) {
      continue;
    }

    writer.key(uuid.str());
    writer.begin_obj();
    writer["type"] = AssetManager::to_asset_type_sv(asset->type);
    writer["path"] = (asset->source_path.empty() ? asset->path : asset->source_path).generic_string();
    writer.end_obj();
  }
  writer.end_obj();
  writer.end_obj();

  return writer.stream.str();
}

// entity references inside items stay text, they can name an entity an earlier item made
struct CreateItem {
  std::string name = {};
  option<std::string> parent = nullopt;
  option<EntityPreset> preset = nullopt;
  option<UUID> asset = nullopt;
  ComponentPatches components = {};

  auto declare(this auto& self, auto& args) -> void {
    args.optional("name", self.name, "entity name, made unique among its siblings");
    args.optional("parent", self.parent, "parent path or #id, may be an entity made earlier in this call");
    args.optional("preset", self.preset, "components to start with, default empty");
    args.optional("asset", self.asset, "model or particle system to place, by uuid or path, instead of a preset");
    args.optional(
      "components",
      self.components,
      "{Component: {field: value}}, adds missing components, see component_types"
    );
  }

  // where the entity is going to show up
  auto world_position(this const CreateItem& self, Editor& editor, Scene& scene) -> glm::vec3 {
    auto position = glm::vec3(0.0f);
    for (const auto& [component_text, fields] : self.components.items) {
      const auto component = resolve_component(scene, component_text);
      const auto is_transform = component.has_value() && component->raw_id() == scene.world.id<TransformComponent>();
      auto value = simdjson::dom::element();
      if (is_transform && !fields["position"].get(value)) {
        auto context = ArgContext{.editor = editor, .scene = &scene};
        std::ignore = ArgType<glm::vec3>::read(context, component_text, value, position);
      }
    }

    if (!self.parent.has_value()) {
      return position;
    }

    const auto parent_entity = resolve_entity(scene, *self.parent);

    return parent_entity.has_value() ? glm::vec3(Scene::get_world_transform(*parent_entity) * glm::vec4(position, 1.0f))
                                     : position;
  }
};

struct EntityCreateArgs : SceneArgs {
  std::vector<CreateItem> entities = {};

  auto declare(this auto& self, auto& args) -> void {
    self.SceneArgs::declare(args);
    args.required("entities", self.entities, "entities to create, in order", {.min = 1, .max = MAX_EDITS});
  }

  auto aim(this const EntityCreateArgs& self, Editor& editor) -> AgentAim {
    const auto& first = self.entities.front();
    const auto position = first.world_position(editor, *self.scene.scene);

    return {
      .spot = WorldSpot{.scene = self.scene.editor_scene->get_id(), .position = position},
      .subject = first.name,
    };
  }
};

static auto create_item(EntityEdit& edit, const CreateItem& item) -> ArgStatus {
  if (item.preset.has_value() && item.asset.has_value()) {
    return std::unexpected("give either a preset or an asset, not both");
  }

  auto parent = flecs::entity::null();
  if (item.parent.has_value()) {
    const auto resolved = resolve_entity(edit.tx.scene, *item.parent);
    if (!resolved) {
      return std::unexpected(resolved.error());
    }

    parent = *resolved;
  }

  auto entity = item.asset.has_value()
                  ? create_entity_from_asset(edit.tx, *item.asset, parent)
                  : create_entity(edit.tx, item.name, parent, item.preset.value_or(EntityPreset::Empty));
  if (!entity) {
    return std::unexpected(entity.error());
  }

  if (item.asset.has_value() && !item.name.empty() && entity_name(*entity) != item.name) {
    const auto unique_name = edit.tx.scene.safe_entity_name(item.name, parent);
    if (auto renamed = rename_entity(edit.tx, *entity, unique_name); !renamed) {
      return renamed;
    }
  }

  if (auto patched = patch_components(edit, *entity, item.components, true); !patched) {
    return patched;
  }

  edit.touch("created", *entity);

  return {};
}

static auto entity_create(Editor& editor, const EntityCreateArgs& args) -> ToolResult {
  ZoneScoped;

  return edit_entities(editor, args.scene, "entity_create", [&args](EntityEdit& edit) -> ArgStatus {
    for (usize i = 0; i < args.entities.size(); i++) {
      if (const auto created = create_item(edit, args.entities[i]); !created) {
        return std::unexpected(fmt::format("entities[{}]: {}", i, created.error()));
      }
    }

    return {};
  });
}

struct CopyItem {
  flecs::id component = {};
  std::string from = {};

  auto declare(this auto& self, auto& args) -> void {
    args.required("component", self.component, "component name");
    args.required("from", self.from, "entity to copy its values from, path or #id");
  }
};

struct UpdateItem {
  std::string entity = {};
  option<std::string> name = nullopt;
  Nullable<std::string> parent = {};
  option<bool> enabled = nullopt;
  std::vector<flecs::id> remove = {};
  std::vector<flecs::id> add = {};
  std::vector<flecs::id> reset = {};
  std::vector<CopyItem> copy = {};
  ComponentPatches set = {};

  auto declare(this auto& self, auto& args) -> void {
    args.required("entity", self.entity, "path or #id, as it is before this item");
    args.optional("name", self.name, "new name");
    args.optional("parent", self.parent, "new parent, null moves it to the root");
    args.optional("enabled", self.enabled, "enable or disable the entity");
    args.optional("remove", self.remove, "components to remove");
    args.optional("add", self.add, "components to add with default values");
    args.optional("reset", self.reset, "components to put back to default values");
    args.optional("copy", self.copy, "components to copy from another entity, added when missing");
    args.optional("set", self.set, "{Component: {field: value}}, only the given fields change, see component_types");
  }
};

struct EntityUpdateArgs : SceneArgs {
  std::vector<UpdateItem> entities = {};

  auto declare(this auto& self, auto& args) -> void {
    self.SceneArgs::declare(args);
    args.required("entities", self.entities, "edits to apply, in order", {.min = 1, .max = MAX_EDITS});
  }

  auto aim(this const EntityUpdateArgs& self, Editor&) -> AgentAim {
    const auto entity = resolve_entity(*self.scene.scene, self.entities.front().entity);

    return entity.has_value() ? aim_at(*self.scene.editor_scene, *entity) : AgentAim{};
  }
};

static auto update_item(EntityEdit& edit, const UpdateItem& item) -> ArgStatus {
  auto& tx = edit.tx;

  const auto resolved = resolve_entity(tx.scene, item.entity);
  if (!resolved) {
    return std::unexpected(resolved.error());
  }

  const auto entity = *resolved;
  if (item.name.has_value()) {
    if (auto renamed = rename_entity(tx, entity, *item.name); !renamed) {
      return renamed;
    }
  }

  if (item.parent.is_given) {
    const auto parent = item.parent.value.empty() ? flecs::entity::null() : resolve_entity(tx.scene, item.parent.value);
    if (!parent) {
      return std::unexpected(parent.error());
    }

    if (auto reparented = reparent_entity(tx, entity, *parent); !reparented) {
      return reparented;
    }
  }

  if (item.enabled.has_value()) {
    if (auto toggled = set_entity_enabled(tx, entity, *item.enabled); !toggled) {
      return toggled;
    }
  }

  const auto for_each_component = [&tx,
                                   entity](const std::span<const flecs::id> components, auto* action) -> ArgStatus {
    for (const auto component : components) {
      if (auto done = action(tx, entity, component); !done) {
        return done;
      }
    }

    return {};
  };

  if (auto removed = for_each_component(item.remove, remove_component); !removed) {
    return removed;
  }

  if (auto added = for_each_component(item.add, add_component); !added) {
    return added;
  }

  if (auto reset = for_each_component(item.reset, reset_component); !reset) {
    return reset;
  }

  for (const auto& [component, from] : item.copy) {
    const auto source = resolve_entity(tx.scene, from);
    if (!source) {
      return std::unexpected(source.error());
    }

    if (auto pasted = paste_component(tx, *source, entity, component); !pasted) {
      return pasted;
    }
  }

  if (auto patched = patch_components(edit, entity, item.set, false); !patched) {
    return patched;
  }

  edit.touch("updated", entity);

  return {};
}

static auto entity_update(Editor& editor, const EntityUpdateArgs& args) -> ToolResult {
  ZoneScoped;

  return edit_entities(editor, args.scene, "entity_update", [&args](EntityEdit& edit) -> ArgStatus {
    for (usize i = 0; i < args.entities.size(); i++) {
      const auto& item = args.entities[i];
      if (const auto updated = update_item(edit, item); !updated) {
        return std::unexpected(fmt::format("entities[{}] '{}': {}", i, item.entity, updated.error()));
      }
    }

    return {};
  });
}

struct EntityDeleteArgs : SceneArgs {
  std::vector<flecs::entity> entities = {};

  auto declare(this auto& self, auto& args) -> void {
    self.SceneArgs::declare(args);
    args.required("entities", self.entities, "entity paths or #ids", {.min = 1, .max = MAX_EDITS});
  }

  auto aim(this const EntityDeleteArgs& self, Editor&) -> AgentAim {
    return aim_at(*self.scene.editor_scene, self.entities.front());
  }
};

static auto entity_delete(Editor& editor, const EntityDeleteArgs& args) -> ToolResult {
  ZoneScoped;

  return edit_entities(editor, args.scene, "entity_delete", [&args](EntityEdit& edit) -> ArgStatus {
    for (const auto entity : args.entities) {
      if (!entity.is_alive()) {
        edit.report += fmt::format("skipped #{}, it went with its parent\n", entity.id());
        continue;
      }

      const auto label = entity_ref_text(entity);
      if (auto deleted = delete_entity(edit.tx, entity); !deleted) {
        return deleted;
      }

      edit.report += fmt::format("deleted {}\n", label);
    }

    return {};
  });
}

struct EntityDuplicateArgs : SceneArgs {
  flecs::entity entity = flecs::entity::null();
  u32 count = 1;
  glm::vec3 offset = {};

  auto declare(this auto& self, auto& args) -> void {
    self.SceneArgs::declare(args);
    args.required("entity", self.entity, "path or #id");
    args.optional("count", self.count, "copies to make", {.min = 1, .max = 100});
    args.optional("offset", self.offset, "added to the position of each successive copy");
  }

  auto aim(this const EntityDuplicateArgs& self, Editor&) -> AgentAim {
    return aim_at(*self.scene.editor_scene, self.entity);
  }
};

static auto entity_duplicate(Editor& editor, const EntityDuplicateArgs& args) -> ToolResult {
  ZoneScoped;

  return edit_entities(editor, args.scene, "entity_duplicate", [&args](EntityEdit& edit) -> ArgStatus {
    const auto& world = edit.tx.scene.world;
    for (u32 i = 1; i <= args.count; i++) {
      const auto copy = duplicate_entity(edit.tx, args.entity);
      if (!copy) {
        return std::unexpected(copy.error());
      }

      if (const auto* transform = copy->try_get<TransformComponent>(); transform && args.offset != glm::vec3(0.0f)) {
        auto writer = JsonWriter::compact();
        writer.begin_obj();
        writer["position"] = transform->position + args.offset * static_cast<f32>(i);
        writer.end_obj();

        const auto component = flecs::id(world, world.id<TransformComponent>());
        if (auto moved = set_component_fields(edit.tx, *copy, component, writer.stream.str()); !moved) {
          return moved;
        }
      }

      edit.touch("created", *copy);
    }

    return {};
  });
}

struct ComponentTypesArgs : SceneArgs {
  std::vector<flecs::id> names = {};

  auto declare(this auto& self, auto& args) -> void {
    self.SceneArgs::declare(args);
    args.optional("names", self.names, "components to describe, omit to list all of them");
  }
};

static auto component_types(Editor&, const ComponentTypesArgs& args) -> ToolResult {
  ZoneScoped;

  auto& scene = *args.scene.scene;
  if (!args.names.empty()) {
    auto writer = JsonWriter::compact();
    writer.begin_array();
    for (const auto component : args.names) {
      write_component_schema(writer, scene, component);
    }
    writer.end_array();

    return writer.stream.str();
  }

  auto out = std::string();
  for (const auto component : known_components(scene)) {
    const auto* members = ecs_get(scene.world, component.raw_id(), EcsStruct);
    const auto field_count = members != nullptr ? ecs_vec_count(&members->members) : 0;
    out += fmt::format("{} ({} fields)\n", component_name(component), field_count);
  }

  return out;
}

auto register_entity_tools(McpServer& server) -> void {
  ZoneScoped;

  add_tool(
    server,
    {
      .name = "entity_tree",
      .title = "Entity tree",
      .description = "Outline of the scene hierarchy, one line per entity: indentation per depth, '#id name', "
                     "'(disabled)' and the component names in brackets.",
      .is_read_only = true,
      .is_idempotent = true,
    },
    entity_tree
  );

  add_tool(
    server,
    {
      .name = "entity_find",
      .title = "Find entities",
      .description = "Finds scene entities by name and components. Returns one '#id path' line per match in hierarchy "
                     "order.",
      .is_read_only = true,
      .is_idempotent = true,
    },
    entity_find
  );

  add_tool(
    server,
    {
      .name = "entity_get",
      .title = "Get entities",
      .description = "Reads entities in full. Returns {\"entities\":[{id,path,enabled,parent,children,"
                     "components:{Name:{fields}},tags}],\"assets\":{uuid:{type,path}}} where assets names every "
                     "asset the returned components reference.",
      .is_read_only = true,
      .is_idempotent = true,
    },
    entity_get
  );

  add_tool(
    server,
    {
      .name = "entity_create",
      .title = "Create entities",
      .description = "Creates entities in one undo step, from a preset or by placing a model or particle system asset, "
                     "each with optional component values. Returns 'created #id path' per entity. If any item fails "
                     "nothing is applied.",
    },
    entity_create
  );

  add_tool(
    server,
    {
      .name = "entity_update",
      .title = "Update entities",
      .description = "Edits entities and their components in one undo step. Per entity the order is name, parent, "
                     "enabled, remove, add, reset, copy, set. Returns 'updated #id path' per entity. If any item "
                     "fails nothing is applied.",
    },
    entity_update
  );

  add_tool(
    server,
    {
      .name = "entity_delete",
      .title = "Delete entities",
      .description =
        "Deletes entities with all their children in one undo step. Returns 'deleted #id path' per entity.",
      .is_destructive = true,
    },
    entity_delete
  );

  add_tool(
    server,
    {
      .name = "entity_duplicate",
      .title = "Duplicate entity",
      .description = "Duplicates an entity with its children, optionally as a row of copies. Returns 'created #id "
                     "path' per copy.",
    },
    entity_duplicate
  );

  add_tool(
    server,
    {
      .name = "component_types",
      .title = "Component types",
      .description = "Without names, lists every component as 'Name (N fields)'. With names returns their schemas as "
                     "JSON: fields in order with type, enum constants, default value and asset type.",
      .is_read_only = true,
      .is_idempotent = true,
    },
    component_types
  );
}
} // namespace ox
