#include <algorithm>
#include <fmt/format.h>
#include <memory>
#include <simdjson.h>
#include <span>
#include <string>
#include <tracy/Tracy.hpp>
#include <utility>
#include <variant>
#include <vector>

#include "Actions/AssetActions.hpp"
#include "Actions/FileActions.hpp"
#include "Asset/AssetHandle.hpp"
#include "Asset/AssetImporter.hpp"
#include "Asset/AssetManager.hpp"
#include "Asset/Material.hpp"
#include "Asset/Model.hpp"
#include "Asset/Texture.hpp"
#include "Cinematic/Cinematic.hpp"
#include "Core/App.hpp"
#include "Core/VFS.hpp"
#include "Editor.hpp"
#include "Mcp/McpArgs.hpp"
#include "Mcp/McpRefs.hpp"
#include "Mcp/McpServer.hpp"
#include "Mcp/McpTools.hpp"
#include "Panels/ContentPanel.hpp"
#include "Render/Utils/TextureFormat.hpp"
#include "Utils/JsonWriter.hpp"

namespace ox {
constexpr static u32 THUMBNAIL_TIMEOUT_MS = 30000;
constexpr static u32 IMPORT_TIMEOUT_MS = 300000;
constexpr static u32 LOAD_TIMEOUT_MS = 120000;

// the types asset_create makes, valued as their `AssetType`
enum class NewAssetType : u32 {
  Material = std::to_underlying(AssetType::Material),
  ParticleSystem = std::to_underlying(AssetType::ParticleSystem),
  Cinematic = std::to_underlying(AssetType::Cinematic),
};

template <>
struct ArgEnum<AssetType> {
  constexpr static std::pair<std::string_view, AssetType> VALUES[] = {
    {"Shader", AssetType::Shader},
    {"Model", AssetType::Model},
    {"Texture", AssetType::Texture},
    {"Material", AssetType::Material},
    {"Font", AssetType::Font},
    {"Scene", AssetType::Scene},
    {"Audio", AssetType::Audio},
    {"Script", AssetType::Script},
    {"Terrain", AssetType::Terrain},
    {"ParticleSystem", AssetType::ParticleSystem},
    {"Skeleton", AssetType::Skeleton},
    {"Animation", AssetType::Animation},
    {"Cinematic", AssetType::Cinematic},
    {"UI", AssetType::UI},
  };
};

template <>
struct ArgEnum<NewAssetType> {
  constexpr static std::pair<std::string_view, NewAssetType> VALUES[] = {
    {"Material", NewAssetType::Material},
    {"ParticleSystem", NewAssetType::ParticleSystem},
    {"Cinematic", NewAssetType::Cinematic},
  };
};

template <>
struct ArgEnum<AlphaMode> {
  constexpr static std::pair<std::string_view, AlphaMode> VALUES[] = {
    {"Opaque", AlphaMode::Opaque},
    {"Mask", AlphaMode::Mask},
    {"Blend", AlphaMode::Blend},
  };
};

template <>
struct ArgEnum<SamplingMode> {
  constexpr static std::pair<std::string_view, SamplingMode> VALUES[] = {
    {"LinearRepeated", SamplingMode::LinearRepeated},
    {"LinearClamped", SamplingMode::LinearClamped},
    {"NearestRepeated", SamplingMode::NearestRepeated},
    {"NearestClamped", SamplingMode::NearestClamped},
    {"LinearRepeatedAnisotropy", SamplingMode::LinearRepeatedAnisotropy},
  };
};

template <>
struct ArgEnum<ShadingModel> {
  constexpr static std::pair<std::string_view, ShadingModel> VALUES[] = {
    {"Standard", ShadingModel::Standard},
    {"Water", ShadingModel::Water},
  };
};

static auto asset_type_of(const UUID& uuid) -> AssetType {
  const auto asset = App::mod<AssetManager>().get_asset(uuid);

  return asset ? asset->type : AssetType::None;
}

// a material's texture slot, `U` is `const UUID` when it is only written
template <typename U>
struct TextureSlot {
  U& uuid;
};

template <typename U>
struct ArgType<TextureSlot<U>> {
  constexpr static bool TAKES_NULL = true;

  static auto schema(JsonWriter& writer) -> void {
    writer.key("type");
    writer.raw(R"(["string","null"])");
  }

  static auto write(JsonWriter& writer, const TextureSlot<U>& slot) -> void {
    if (slot.uuid) {
      writer.str(slot.uuid.str());
    } else {
      writer.raw("null");
    }
  }

  static auto read(ArgContext&, std::string_view path, simdjson::dom::element value, TextureSlot<U>& out) -> ArgStatus {
    if (value.is_null()) {
      out.uuid = UUID(nullptr);

      return {};
    }

    auto text = std::string_view();
    if (value.get(text)) {
      return type_error(path, "a texture uuid or path, or null", value);
    }

    const auto uuid = resolve_asset(text);
    if (!uuid) {
      return std::unexpected(fmt::format("argument '{}': {}", path, uuid.error()));
    }

    if (const auto type = asset_type_of(*uuid); type != AssetType::Texture) {
      return std::unexpected(
        fmt::format(
          "argument '{}': '{}' is a {} asset, a texture is needed",
          path,
          text,
          AssetManager::to_asset_type_sv(type)
        )
      );
    }

    out.uuid = *uuid;

    return {};
  }
};

struct MaterialArgs {
  Material value = {};

  auto declare(this auto& self, auto& args) -> void {
    auto& material = self.value;
    args.optional("albedo_color", material.albedo_color, "rgba, multiplies the albedo texture");
    args.optional("uv_size", material.uv_size, "uv scale");
    args.optional("uv_offset", material.uv_offset, "uv offset");
    args.optional("emissive_color", material.emissive_color, "rgb, multiplies the emissive texture");
    args.optional(
      "roughness_factor",
      material.roughness_factor,
      "multiplies the G channel of metallic_roughness_texture",
      {.min = 0.0, .max = 1.0}
    );
    args.optional(
      "metallic_factor",
      material.metallic_factor,
      "multiplies the B channel of metallic_roughness_texture",
      {.min = 0.0, .max = 1.0}
    );
    args.optional("normal_scale", material.normal_scale, "normal map strength", {.min = 0.0, .max = 4.0});
    args
      .optional("occlusion_strength", material.occlusion_strength, "occlusion map strength", {.min = 0.0, .max = 1.0});
    args.optional("alpha_mode", material.alpha_mode, "how alpha is used");
    args.optional("alpha_cutoff", material.alpha_cutoff, "for alpha_mode Mask", {.min = 0.0, .max = 1.0});
    args.optional("sampling_mode", material.sampling_mode, "texture filtering and wrapping");
    args.optional("flip_normal_y", material.flip_normal_y, "for DirectX style normal maps");
    args.optional("double_sided", material.double_sided, "render back faces");
    args.optional(
      "transmission_factor",
      material.transmission_factor,
      "light passing through, glass and water",
      {.min = 0.0, .max = 1.0}
    );
    args.optional("ior", material.ior, "index of refraction", {.min = 1.0, .max = 3.0});
    args.optional(
      "thickness_factor",
      material.thickness_factor,
      "volume thickness for refraction and attenuation",
      {.min = 0.0, .max = 1000.0}
    );
    args.optional("attenuation_color", material.attenuation_color, "rgb");
    args.optional("attenuation_distance", material.attenuation_distance, "0 is none", {.min = 0.0, .max = 1000.0});
    args.optional("shading_model", material.shading_model, "Water adds the water_ fields");
    args.optional("water_scatter_color", material.water_scatter_color, "rgb, for shading_model Water");
    args.optional("water_flow", material.water_flow, "uv per second, for shading_model Water");
    args.optional(
      "water_detail_scale",
      material.water_detail_scale,
      "detail normal tiling, for shading_model Water",
      {.min = 0.0, .max = 100.0}
    );
    args.optional(
      "water_shore_fade",
      material.water_shore_fade,
      "depth over which the shore fades, for shading_model Water",
      {.min = 0.0, .max = 100.0}
    );
    texture(args, "albedo_texture", material.albedo_texture, "srgb");
    texture(args, "normal_texture", material.normal_texture, "tangent space normal map");
    texture(args, "emissive_texture", material.emissive_texture, "srgb");
    texture(args, "metallic_roughness_texture", material.metallic_roughness_texture, "roughness in G, metallic in B");
    texture(args, "occlusion_texture", material.occlusion_texture, "ambient occlusion in R");
    texture(args, "transmission_texture", material.transmission_texture, "factor times R");
    texture(args, "thickness_texture", material.thickness_texture, "factor times G");
  }

  template <typename U>
  static auto texture(auto& args, std::string_view name, U& uuid, std::string_view description) -> void {
    auto slot = TextureSlot<U>{.uuid = uuid};
    args.optional(name, slot, description);
  }
};

// material fields in the shape asset_get shows, read onto the live material by asset_update
struct MaterialPatch {
  simdjson::dom::element value = {};
};

template <>
struct ArgType<MaterialPatch> {
  static auto schema(JsonWriter& writer) -> void { write_arg_schema<MaterialArgs>(writer); }

  static auto read(ArgContext& context, std::string_view path, simdjson::dom::element value, MaterialPatch& out)
    -> ArgStatus {
    // checked here on a default material, so a bad field fails the call before anything loads
    auto checked = MaterialArgs{};
    if (auto status = ArgType<MaterialArgs>::read(context, path, value, checked); !status) {
      return status;
    }

    out.value = value;

    return {};
  }
};

static auto asset_path_text(Editor& editor, const Asset& asset) -> std::string {
  const auto& vfs = App::get_vfs();
  if (!asset.source_path.empty()) {
    return project_relative_text(editor, vfs.to_physical(asset.source_path));
  }

  if (const auto source = asset_source(asset.uuid); !source.path.empty()) {
    return fmt::format("{}#{}", project_relative_text(editor, source.path), source.name);
  }

  return project_relative_text(editor, vfs.to_physical(asset.path));
}

static auto is_held(Editor& editor, const UUID& uuid) -> bool {
  return std::ranges::contains(editor.mcp_server.held_assets, uuid, &AssetRef::uuid);
}

// keeps one reference for MCP, at most one per asset
static auto hold_asset(Editor& editor, const UUID& uuid) -> std::expected<void, std::string> {
  if (is_held(editor, uuid)) {
    return {};
  }

  auto ref = AssetRef::acquire(uuid);
  if (!ref.is_loaded()) {
    return std::unexpected(fmt::format("asset {} could not be loaded, log_read has the reason", uuid.str()));
  }

  editor.mcp_server.held_assets.push_back(std::move(ref));

  return {};
}

// an edit needs something loaded to land on
static auto ensure_loaded(Editor& editor, const UUID& uuid) -> std::expected<void, std::string> {
  if (App::mod<AssetManager>().is_loaded(uuid)) {
    return {};
  }

  return hold_asset(editor, uuid);
}

struct AssetListArgs {
  option<AssetType> type = nullopt;
  option<ProjectPath> path_prefix = nullopt;
  bool loaded_only = false;
  PageArgs page = {};

  auto declare(this auto& self, auto& args) -> void {
    args.optional("type", self.type, "only assets of this type");
    args.optional("path_prefix", self.path_prefix, "only this file or folder and what is inside it");
    args.optional("loaded_only", self.loaded_only, "only assets that are loaded right now");
    self.page.declare(args);
  }

  auto aim(this const AssetListArgs&, Editor& editor) -> AgentAim {
    return {.spot = PanelSpot{.window_id = editor.editor_panel_registry.get<ContentPanel>().get_id()}};
  }
};

static auto asset_list(Editor& editor, const AssetListArgs& args) -> ToolResult {
  ZoneScoped;

  const auto prefix = args.path_prefix.has_value() ? project_relative_text(editor, args.path_prefix->path)
                                                   : std::string();

  struct Row {
    std::string path = {};
    std::string line = {};
  };

  auto rows = std::vector<Row>();
  for (const auto& asset : App::mod<AssetManager>().get_registry_snapshot()) {
    if (args.type.has_value() && asset.type != *args.type) {
      continue;
    }

    if (args.loaded_only && !asset.is_loaded()) {
      continue;
    }

    auto path = asset_path_text(editor, asset);
    if (!prefix.empty() && path != prefix && !path.starts_with(prefix + "/")) {
      continue;
    }

    auto line = fmt::format("{} {} {}", asset.uuid.str(), AssetManager::to_asset_type_sv(asset.type), path);
    if (asset.is_loaded()) {
      line += fmt::format(" loaded refs={}", asset.ref_count);
    }

    rows.push_back({.path = std::move(path), .line = std::move(line)});
  }

  std::ranges::sort(rows, [](const Row& lhs, const Row& rhs) {
    return lhs.path != rhs.path ? lhs.path < rhs.path : lhs.line < rhs.line;
  });

  auto lines = std::vector<std::string>();
  lines.reserve(rows.size());
  for (auto& row : rows) {
    lines.push_back(std::move(row.line));
  }

  return page_text(lines, args.page);
}

struct AssetArgs {
  UUID asset = UUID(nullptr);

  auto declare(this auto& self, auto& args) -> void {
    args.required("asset", self.asset, "asset uuid or the path of its file");
  }

  auto aim(this const AssetArgs& self, Editor&) -> AgentAim { return aim_at(self.asset); }
};

static auto write_uuid_list(JsonWriter& writer, std::string_view key, std::span<const UUID> uuids) -> void {
  writer.key(key);
  writer.begin_array();
  for (const auto& uuid : uuids) {
    writer.str(uuid.str());
  }
  writer.end_array();
}

static auto write_material(JsonWriter& writer, const Material& material) -> void {
  const auto args = MaterialArgs{.value = material};
  auto out = ArgWriter{.writer = writer};
  writer.begin_obj();
  args.declare(out);
  writer.end_obj();
}

static auto write_asset_details(JsonWriter& writer, const UUID& uuid, const AssetType type, const bool is_loaded)
  -> void {
  auto& asset_man = App::mod<AssetManager>();
  switch (type) {
    case AssetType::Material: {
      if (is_loaded) {
        if (const auto material = asset_man.get_material(uuid)) {
          writer.key("material");
          write_material(writer, *material);
        }
      } else if (
        const auto pending = asset_man.get_pending_load_info(uuid); std::holds_alternative<Material>(pending)
      ) {
        writer.key("material");
        write_material(writer, std::get<Material>(pending));
      }
    } break;
    case AssetType::ParticleSystem: {
      if (const auto system = asset_man.get_particle_system(uuid)) {
        writer.key("document");
        system->to_json(writer);
      }
    } break;
    case AssetType::Cinematic: {
      if (const auto cinematic = asset_man.get_cinematic(uuid)) {
        writer.key("document");
        cinematic->to_json(writer);
      }
    } break;
    case AssetType::Model: {
      const auto model = asset_man.get_model(uuid);
      if (!model) {
        break;
      }

      writer["mesh_count"] = static_cast<u64>(model->gpu_meshes.size());
      write_uuid_list(writer, "materials", model->materials);
      write_uuid_list(writer, "textures", model->textures);
      write_uuid_list(writer, "animations", model->animations);
      if (model->skeleton_uuid) {
        writer["skeleton"] = model->skeleton_uuid.str();
      }
    } break;
    case AssetType::Texture: {
      const auto texture = asset_man.get_texture(uuid);
      if (!texture) {
        break;
      }

      const auto extent = texture->get_extent();
      writer["width"] = extent.width;
      writer["height"] = extent.height;
      writer["mip_levels"] = texture->get_level_count();
      writer["format"] = format_name(texture->get_format());
    } break;
    default: break;
  }
}

static auto asset_get(Editor& editor, const AssetArgs& args) -> ToolResult {
  ZoneScoped;

  auto asset = Asset{};
  {
    const auto guard = App::mod<AssetManager>().get_asset(args.asset);
    if (!guard) {
      return std::unexpected(fmt::format("asset {} is not registered anymore", args.asset.str()));
    }

    asset = *guard.value;
  }

  const auto is_loaded = asset.is_loaded();
  auto writer = JsonWriter::compact();
  writer.begin_obj();
  writer["uuid"] = args.asset.str();
  writer["type"] = AssetManager::to_asset_type_sv(asset.type);
  writer["path"] = asset_path_text(editor, asset);
  writer["pack"] = project_relative_text(editor, App::get_vfs().to_physical(asset.path));
  writer["ref_count"] = asset.ref_count;
  writer["loaded"] = is_loaded;
  if (is_held(editor, args.asset)) {
    writer["held_by_mcp"] = true;
  }

  write_asset_details(writer, args.asset, asset.type, is_loaded);
  writer.end_obj();

  return writer.stream.str();
}

struct AssetImportArgs {
  ExistingPath path = {};

  auto declare(this auto& self, auto& args) -> void {
    args.required("path", self.path, "source file inside the asset directory");
  }

  auto aim(this const AssetImportArgs& self, Editor&) -> AgentAim { return aim_at(self.path.path); }
};

static auto asset_import(Editor& editor, const AssetImportArgs& args) -> ToolResult {
  ZoneScoped;

  const auto uuid = import_file(editor, args.path.path);
  if (!uuid) {
    return std::unexpected(uuid.error());
  }

  return fmt::format(
    "{} {} {}",
    uuid->str(),
    AssetManager::to_asset_type_sv(asset_type_of(*uuid)),
    project_relative_text(editor, args.path.path)
  );
}

struct AssetCreateArgs {
  NewAssetType type = NewAssetType::Material;
  ProjectPath path = {};

  auto declare(this auto& self, auto& args) -> void {
    args.required("type", self.type, "what to create");
    args.required("path", self.path, "file to create, inside the asset directory");
  }

  auto aim(this const AssetCreateArgs& self, Editor&) -> AgentAim { return aim_at(self.path.path); }
};

static auto asset_create(Editor& editor, const AssetCreateArgs& args) -> ToolResult {
  ZoneScoped;

  const auto type = static_cast<AssetType>(std::to_underlying(args.type));
  const auto& path = args.path.path;
  const auto created = create_asset_file(editor, path.parent_path(), type, path.filename().string());
  if (!created) {
    return std::unexpected(created.error());
  }

  editor.agent_cursor.visit({aim_at(created->path)});

  return fmt::format(
    "{} {} {}",
    created->uuid.str(),
    AssetManager::to_asset_type_sv(type),
    project_relative_text(editor, created->path)
  );
}

struct AssetUpdateArgs : AssetArgs {
  option<MaterialPatch> material = nullopt;
  option<simdjson::dom::element> document = nullopt;

  auto declare(this auto& self, auto& args) -> void {
    self.AssetArgs::declare(args);
    args.optional("material", self.material, "material fields to change, the others keep their value");
    args.optional(
      "document",
      self.document,
      "whole json document of a particle system or cinematic, as asset_get shows it, as an object or a string"
    );
  }
};

static auto update_material_fields(Editor& editor, const UUID& uuid, const simdjson::dom::element patch) -> ToolResult {
  if (const auto loaded = ensure_loaded(editor, uuid); !loaded) {
    return std::unexpected(loaded.error());
  }

  auto args = MaterialArgs{};
  {
    const auto material = App::mod<AssetManager>().get_material(uuid);
    if (!material) {
      return std::unexpected("the asset is not a loaded material");
    }

    args.value = material.copy();
  }

  auto context = ArgContext{.editor = editor};
  if (auto status = ArgType<MaterialArgs>::read(context, "material", patch, args); !status) {
    return std::unexpected(std::move(status.error()));
  }

  if (const auto updated = update_material(editor, uuid, args.value); !updated) {
    return std::unexpected(updated.error());
  }

  auto object = simdjson::dom::object();
  (void)patch.get(object);
  auto keys = std::string();
  for (const auto& [key, _] : object) {
    keys += fmt::format("{}{}", keys.empty() ? "" : ", ", key);
  }

  auto writer = JsonWriter::compact();
  write_material(writer, args.value);

  const auto* save_hint = asset_save_path(uuid) ? "not saved to disk yet, asset_save writes it"
                                                : "lasts until the editor closes: the material is embedded in a model, "
                                                  "change the model file and asset_import it to keep this";

  return fmt::format("updated {}: {}\n{}\n{}", uuid.str(), keys, save_hint, writer.stream.view());
}

static auto replace_document(Editor& editor, const UUID& uuid, const AssetType type, const simdjson::dom::element value)
  -> ToolResult {
  if (const auto loaded = ensure_loaded(editor, uuid); !loaded) {
    return std::unexpected(loaded.error());
  }

  auto text = std::string_view();
  const auto document = value.get(text) ? simdjson::minify(value) : std::string(text);
  if (const auto set = set_asset_document(uuid, document); !set) {
    return std::unexpected(set.error());
  }

  return fmt::format(
    "replaced the {} document of {}, not saved to disk yet, asset_save writes it",
    AssetManager::to_asset_type_sv(type),
    uuid.str()
  );
}

static auto asset_update(Editor& editor, const AssetUpdateArgs& args) -> ToolResult {
  ZoneScoped;

  if (args.material.has_value() == args.document.has_value()) {
    return std::unexpected("give exactly one of 'material' or 'document'");
  }

  const auto type = asset_type_of(args.asset);
  if (args.material.has_value()) {
    if (type != AssetType::Material) {
      return std::unexpected(
        fmt::format("'material' needs a material asset, this is a {}", AssetManager::to_asset_type_sv(type))
      );
    }

    return update_material_fields(editor, args.asset, args.material->value);
  }

  if (type != AssetType::ParticleSystem && type != AssetType::Cinematic) {
    return std::unexpected(
      fmt::format("'document' needs a particle system or cinematic, this is a {}", AssetManager::to_asset_type_sv(type))
    );
  }

  return replace_document(editor, args.asset, type, *args.document);
}

static auto asset_save(Editor& editor, const AssetArgs& args) -> ToolResult {
  ZoneScoped;

  const auto path = save_asset(editor, args.asset);
  if (!path) {
    return std::unexpected(path.error());
  }

  return fmt::format("saved {} to {}", args.asset.str(), project_relative_text(editor, *path));
}

struct AssetLoadArgs : AssetArgs {
  bool unload = false;

  auto declare(this auto& self, auto& args) -> void {
    self.AssetArgs::declare(args);
    args.optional("unload", self.unload, "let go of MCP's reference instead of taking one");
  }
};

static auto asset_load(Editor& editor, const AssetLoadArgs& args) -> ToolResult {
  ZoneScoped;

  auto& held = editor.mcp_server.held_assets;
  if (!args.unload) {
    const auto was_held = is_held(editor, args.asset);
    if (const auto loaded = hold_asset(editor, args.asset); !loaded) {
      return std::unexpected(loaded.error());
    }

    return fmt::format("{} {}, MCP holds it", was_held ? "already loaded" : "loaded", args.asset.str());
  }

  const auto entry = std::ranges::find(held, args.asset, &AssetRef::uuid);
  if (entry == held.end()) {
    return std::unexpected("MCP holds no reference to this asset, only what asset_load loaded can be released");
  }

  held.erase(entry);
  const auto asset = App::mod<AssetManager>().get_asset(args.asset);
  const auto others = asset ? asset->ref_count : 0;

  return others == 0 ? fmt::format("released {}, it unloads at the end of the frame", args.asset.str())
                     : fmt::format("released {}, {} other reference(s) keep it loaded", args.asset.str(), others);
}

struct AssetThumbnailArgs : AssetArgs {
  u32 size = 256;

  auto declare(this auto& self, auto& args) -> void {
    self.AssetArgs::declare(args);
    args.optional("size", self.size, "edge length in pixels", {.min = 16, .max = 1024});
  }
};

static auto asset_thumbnail(Editor& editor, const AssetThumbnailArgs& args) -> ToolResult {
  ZoneScoped;

  const auto type = asset_type_of(args.asset);
  if (type != AssetType::Model && type != AssetType::Material && type != AssetType::Texture) {
    return std::unexpected(
      fmt::format(
        "{} assets have no thumbnail, models, materials and textures do",
        AssetManager::to_asset_type_sv(type)
      )
    );
  }

  const auto capture = editor.thumbnail_manager.capture_png(args.asset, args.size);
  auto caption = fmt::format(
    "{} {} at up to {}x{}",
    args.asset.str(),
    AssetManager::to_asset_type_sv(type),
    args.size,
    args.size
  );

  return McpResult::pending([capture, caption]() -> option<ToolAnswer> {
    if (!capture->is_ready()) {
      return nullopt;
    }

    if (!capture->result) {
      return ToolAnswer(std::unexpected(capture->result.error()));
    }

    return ToolAnswer(McpContent(caption, std::move(*capture->result)));
  });
}

auto register_asset_tools(McpServer& server) -> void {
  ZoneScoped;

  add_tool(
    server,
    {
      .name = "asset_list",
      .title = "List assets",
      .description = "One line per registered asset sorted by path: 'uuid Type path', with 'loaded refs=N' when it is "
                     "loaded. A model's materials and textures show as 'model path#slot name'.",
      .is_read_only = true,
      .is_idempotent = true,
    },
    asset_list
  );

  add_tool(
    server,
    {
      .name = "asset_get",
      .title = "Get asset",
      .description = "JSON about one asset: type, path, pack, ref_count, loaded. Materials add their fields in the "
                     "shape asset_update takes, loaded particle systems and cinematics their document, models their "
                     "mesh count and child uuids, textures size and format.",
      .is_read_only = true,
      .is_idempotent = true,
    },
    asset_get
  );

  add_tool(
    server,
    {
      .name = "asset_import",
      .title = "Import file",
      .description = "Imports a model, texture, audio or other source file and registers everything it produces, "
                     "returns 'uuid Type path'. Blocks the editor until done, importing again updates the same asset.",
      .is_idempotent = true,
      .timeout_ms = IMPORT_TIMEOUT_MS,
    },
    asset_import
  );

  add_tool(
    server,
    {
      .name = "asset_create",
      .title = "Create asset",
      .description = "Creates an asset file with default values and its sidecar, returns 'uuid Type path'. The type's "
                     "extension is appended when the name lacks it.",
    },
    asset_create
  );

  add_tool(
    server,
    {
      .name = "asset_update",
      .title = "Update asset",
      .description = "Edits a material's fields, or replaces a particle system's or cinematic's whole document, in "
                     "memory and loading it if needed. Not undoable, nothing reaches disk until asset_save, and an "
                     "editor panel with the asset open can overwrite the change.",
    },
    asset_update
  );

  add_tool(
    server,
    {
      .name = "asset_save",
      .title = "Save asset",
      .description = "Writes a loaded material, particle system, cinematic, scene or terrain asset and its sidecar to "
                     "its file. Materials of an imported model have no file of their own.",
      .is_idempotent = true,
    },
    asset_save
  );

  add_tool(
    server,
    {
      .name = "asset_load",
      .title = "Load or unload asset",
      .description = "Loads an asset and keeps it loaded for MCP until unload=true or the server stops. Unloading only "
                     "lets go of MCP's reference, the asset stays while anything else holds it.",
      .timeout_ms = LOAD_TIMEOUT_MS,
    },
    asset_load
  );

  add_tool(
    server,
    {
      .name = "asset_thumbnail",
      .title = "Asset thumbnail",
      .description = "Renders a PNG preview of a model, material (on a sphere) or texture, returns it as an image.",
      .is_read_only = true,
      .timeout_ms = THUMBNAIL_TIMEOUT_MS,
    },
    asset_thumbnail
  );
}
} // namespace ox
