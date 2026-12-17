#include "Mcp/McpComponentCodec.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <flecs/addons/meta.h>
#include <fmt/format.h>
#include <glm/gtc/quaternion.hpp>
#include <glm/trigonometric.hpp>
#include <limits>
#include <span>
#include <utility>

#include "Asset/AssetHandle.hpp"
#include "Asset/AssetManager.hpp"
#include "Core/App.hpp"
#include "Mcp/McpArgs.hpp"
#include "Mcp/McpRefs.hpp"
#include "Scene/EntitySerializer.hpp"
#include "Utils/StringUtils.hpp"

namespace ox {
struct IntegerInfo {
  std::string_view name = {};
  u32 width = 0;
  bool is_signed = false;
};

static auto integer_info(const ecs_primitive_kind_t kind) -> option<IntegerInfo> {
  switch (kind) {
    case EcsByte:
    case EcsU8  : return IntegerInfo{"u8", 1, false};
    case EcsU16 : return IntegerInfo{"u16", 2, false};
    case EcsU32 : return IntegerInfo{"u32", 4, false};
    case EcsU64 :
    case EcsUPtr: return IntegerInfo{"u64", 8, false};
    case EcsI8  : return IntegerInfo{"i8", 1, true};
    case EcsI16 : return IntegerInfo{"i16", 2, true};
    case EcsI32 : return IntegerInfo{"i32", 4, true};
    case EcsI64 :
    case EcsIPtr: return IntegerInfo{"i64", 8, true};
    default     : return nullopt;
  }
}

static auto primitive_name(const ecs_primitive_kind_t kind) -> std::string_view {
  switch (kind) {
    case EcsBool  : return "bool";
    case EcsChar  : return "char";
    case EcsF32   : return "f32";
    case EcsF64   : return "f64";
    case EcsString: return "string";
    case EcsEntity: return "entity";
    case EcsId    : return "component";
    default       : break;
  }

  const auto integer = integer_info(kind);

  return integer.has_value() ? integer->name : "unknown";
}

static auto primitive_kind(const flecs::world& world, const flecs::entity_t type) -> option<ecs_primitive_kind_t> {
  const auto* primitive = ecs_get(world, type, EcsPrimitive);

  return primitive != nullptr ? option<ecs_primitive_kind_t>(primitive->kind) : nullopt;
}

static auto struct_members(const flecs::world& world, const flecs::entity_t type) -> std::span<const ecs_member_t> {
  const auto* info = ecs_get(world, type, EcsStruct);
  if (info == nullptr) {
    return {};
  }

  return {ecs_vec_first_t(&info->members, ecs_member_t), static_cast<usize>(ecs_vec_count(&info->members))};
}

struct EnumInfo {
  IntegerInfo layout = {};
  std::span<const ecs_enum_constant_t> constants = {};

  // a constant's value sign extended to 64 bits, the same as `read` gives for a field
  auto bits_of(this const EnumInfo& self, const ecs_enum_constant_t& constant) -> u64 {
    return self.layout.is_signed ? static_cast<u64>(constant.value) : constant.value_unsigned;
  }

  auto read(this const EnumInfo& self, const void* ptr) -> u64 {
    auto bits = 0_u64;
    std::memcpy(&bits, ptr, self.layout.width);
    if (!self.layout.is_signed) {
      return bits;
    }

    const auto shift = 64 - self.layout.width * 8;

    return static_cast<u64>(static_cast<i64>(bits << shift) >> shift);
  }

  auto write(this const EnumInfo& self, JsonWriter& writer, u64 bits) -> void {
    if (self.layout.is_signed) {
      writer = static_cast<i64>(bits);
    } else {
      writer = bits;
    }
  }
};

static auto enum_info(const flecs::world& world, const flecs::entity_t type) -> EnumInfo {
  auto info = EnumInfo{.layout = {"i32", 4, true}};

  if (const auto* reflected = ecs_get(world, type, EcsEnum)) {
    if (const auto kind = primitive_kind(world, reflected->underlying_type); kind.has_value()) {
      info.layout = integer_info(*kind).value_or(info.layout);
    }
  }

  if (const auto* constants = ecs_get(world, type, EcsConstants)) {
    info.constants = {
      ecs_vec_first_t(&constants->ordered_constants, ecs_enum_constant_t),
      static_cast<usize>(ecs_vec_count(&constants->ordered_constants))
    };
  }

  return info;
}

// `vec3`, `ivec2` and the like for a struct of x, y, z, w numbers, empty for any other type
static auto vector_name(const flecs::world& world, const flecs::entity_t type) -> std::string {
  constexpr std::string_view AXES[] = {"x", "y", "z", "w"};

  const auto members = struct_members(world, type);
  if (members.size() < 2 || members.size() > std::size(AXES)) {
    return {};
  }

  for (usize i = 0; i < members.size(); i++) {
    if (members[i].type != members[0].type || members[i].name != AXES[i] || members[i].count > 1) {
      return {};
    }
  }

  switch (primitive_kind(world, members[0].type).value_or(EcsString)) {
    case EcsF32: return fmt::format("vec{}", members.size());
    case EcsF64: return fmt::format("dvec{}", members.size());
    case EcsI32: return fmt::format("ivec{}", members.size());
    case EcsU32: return fmt::format("uvec{}", members.size());
    default    : return {};
  }
}

// JsonEntitySerializer writes what a scene file needs, this overrides what reads better otherwise
struct ComponentReader : JsonEntitySerializer {
  std::vector<UUID>& assets;

  ComponentReader(flecs::world& world_, JsonWriter& writer_, std::vector<UUID>& assets_)
      : JsonEntitySerializer(world_, writer_),
        assets(assets_) {}

  auto on_entity(std::string_view name, flecs::entity_t* entity) -> void override {
    writer.key(name);
    if (*entity != 0 && ecs_is_alive(world, *entity)) {
      writer.str(entity_ref_text(flecs::entity(world, *entity)));
    } else {
      writer.raw("null");
    }
  }

  auto on_enum(std::string_view name, ecs_meta_op_kind_t, flecs::entity_t type, void* ptr) -> void override {
    const auto info = enum_info(world, type);
    const auto bits = info.read(ptr);
    const auto constant = std::ranges::find_if(info.constants, [&](const auto& candidate) {
      return info.bits_of(candidate) == bits;
    });

    writer.key(name);
    if (constant != info.constants.end()) {
      writer.str(constant->name);
    } else {
      info.write(writer, bits);
    }
  }

  auto on_struct(std::string_view name, flecs::meta::op_t* ops, i32 op_count, void* base) -> void override {
    if (name.empty() || ops[0].type != world.id<glm::quat>()) {
      JsonEntitySerializer::on_struct(name, ops, op_count, base);
      return;
    }

    const auto& rotation = *static_cast<const glm::quat*>(base);
    const auto euler = glm::degrees(glm::eulerAngles(rotation));
    writer.key(name);
    writer.begin_obj();
    writer["x"] = rotation.x;
    writer["y"] = rotation.y;
    writer["z"] = rotation.z;
    writer["w"] = rotation.w;
    writer.key("euler_deg");
    writer.begin_array();
    writer = euler.x;
    writer = euler.y;
    writer = euler.z;
    writer.end_array();
    writer.end_obj();
  }

  auto on_opaque_value(
    std::string_view name, flecs::entity_t field_type, void* field_ptr, flecs::entity_t opaque_type, const void* value
  ) -> void override {
    if (!flecs::entity(world, field_type).has<AssetRefTag>()) {
      JsonEntitySerializer::on_opaque_value(name, field_type, field_ptr, opaque_type, value);
      return;
    }

    const auto& uuid = static_cast<const AssetRef*>(field_ptr)->uuid();
    writer[name] = uuid ? uuid.str() : std::string();
    if (uuid) {
      assets.push_back(uuid);
    }
  }
};

auto write_component(
  JsonWriter& writer, flecs::world& world, const flecs::id component, const void* data, std::vector<UUID>& assets
) -> void {
  ZoneScoped;

  writer.begin_obj();
  if (data != nullptr) {
    auto reader = ComponentReader(world, writer, assets);
    reader.serialize(flecs::entity(world, component.raw_id()), const_cast<void*>(data));
  }
  writer.end_obj();
}

struct PatchTranslator {
  Scene& scene;
  JsonWriter writer = JsonWriter::compact();

  auto value(this PatchTranslator& self, const std::string& path, flecs::entity_t type, simdjson::dom::element value)
    -> ArgStatus;
  auto members(this PatchTranslator& self, const std::string& path, flecs::entity_t type, simdjson::dom::object object)
    -> ArgStatus;
  auto structure(
    this PatchTranslator& self, const std::string& path, flecs::entity_t type, simdjson::dom::element value
  ) -> ArgStatus;
  auto rotation(this PatchTranslator& self, const std::string& path, simdjson::dom::element value) -> ArgStatus;
  auto enumeration(
    this PatchTranslator& self, const std::string& path, flecs::entity_t type, simdjson::dom::element value
  ) -> ArgStatus;
  auto asset(this PatchTranslator& self, const std::string& path, AssetType expected, simdjson::dom::element value)
    -> ArgStatus;
  auto primitive(
    this PatchTranslator& self, const std::string& path, ecs_primitive_kind_t kind, simdjson::dom::element value
  ) -> ArgStatus;
  auto integer(this PatchTranslator& self, const std::string& path, IntegerInfo info, simdjson::dom::element value)
    -> ArgStatus;
};

auto PatchTranslator::members(
  this PatchTranslator& self, const std::string& path, const flecs::entity_t type, const simdjson::dom::object object
) -> ArgStatus {
  const auto fields = struct_members(self.scene.world, type);

  self.writer.begin_obj();
  for (const auto& [key, field_value] : object) {
    const auto field_path = fmt::format("{}.{}", path, key);
    const auto field = std::ranges::find_if(fields, [&key](const ecs_member_t& member) { return key == member.name; });
    if (field == fields.end()) {
      auto valid = std::string();
      for (const auto& member : fields) {
        valid += fmt::format("{}{}", valid.empty() ? "" : ", ", member.name);
      }

      return std::unexpected(fmt::format("{}: unknown field, valid: {}", field_path, valid));
    }

    if (field->count > 1) {
      return std::unexpected(fmt::format("{}: arrays can't be edited", field_path));
    }

    self.writer.key(key);
    if (auto status = self.value(field_path, field->type, field_value); !status) {
      return status;
    }
  }
  self.writer.end_obj();

  return {};
}

auto PatchTranslator::structure(
  this PatchTranslator& self, const std::string& path, const flecs::entity_t type, const simdjson::dom::element value
) -> ArgStatus {
  auto object = simdjson::dom::object();
  if (!value.get(object)) {
    return self.members(path, type, object);
  }

  auto array = simdjson::dom::array();
  const auto vector = vector_name(self.scene.world, type);
  if (vector.empty() || value.get(array)) {
    return type_error(path, "an object", value);
  }

  const auto fields = struct_members(self.scene.world, type);
  if (array.size() != fields.size()) {
    return std::unexpected(fmt::format("{}: a {} has {} numbers, got {}", path, vector, fields.size(), array.size()));
  }

  self.writer.begin_obj();
  for (usize i = 0; i < fields.size(); i++) {
    self.writer.key(fields[i].name);
    if (auto status = self.value(fmt::format("{}[{}]", path, i), fields[i].type, array.at(i)); !status) {
      return status;
    }
  }
  self.writer.end_obj();

  return {};
}

auto PatchTranslator::rotation(this PatchTranslator& self, const std::string& path, const simdjson::dom::element value)
  -> ArgStatus {
  constexpr std::string_view SHAPES = "a rotation is {\"euler_deg\":[x,y,z]}, [x,y,z,w] or {x,y,z,w} with all four";

  auto result = glm::quat();
  auto object = simdjson::dom::object();
  auto euler = simdjson::dom::element();
  if (!value.get(object) && !object.at_key("euler_deg").get(euler) && object.size() == 1) {
    auto degrees = glm::vec3();
    if (auto status = read_numbers(path + ".euler_deg", euler, std::span<f32>(&degrees.x, 3)); !status) {
      return status;
    }

    result = glm::quat(glm::radians(degrees));
  } else {
    constexpr std::string_view AXES[] = {"x", "y", "z", "w"};
    auto array = simdjson::dom::array();
    const auto is_array = !value.get(array);
    if (is_array ? array.size() != 4 : !value.is_object() || object.size() != 4) {
      return std::unexpected(fmt::format("{}: {}", path, SHAPES));
    }

    for (i32 i = 0; i < 4; i++) {
      auto axis = simdjson::dom::element();
      const auto is_missing = is_array ? array.at(static_cast<usize>(i)).get(axis) : object.at_key(AXES[i]).get(axis);
      const auto number = is_missing ? nullopt : json_number(axis);
      if (!number.has_value()) {
        return std::unexpected(fmt::format("{}: {}", path, SHAPES));
      }

      result[i] = static_cast<f32>(*number);
    }
  }

  if (glm::dot(result, result) <= 0.0f) {
    return std::unexpected(fmt::format("{}: a rotation can't be all zero", path));
  }

  self.writer = glm::normalize(result);

  return {};
}

auto PatchTranslator::enumeration(
  this PatchTranslator& self, const std::string& path, const flecs::entity_t type, const simdjson::dom::element value
) -> ArgStatus {
  const auto info = enum_info(self.scene.world, type);
  auto text = std::string_view();
  const auto is_text = !value.get(text);
  const auto number = is_text ? nullopt : json_integer(value);
  if (!is_text && !number.has_value()) {
    return type_error(path, "an enum constant's name", value);
  }

  auto valid = std::string();
  for (const auto& constant : info.constants) {
    if (is_text ? StringUtils::iequals(constant.name, text) : info.bits_of(constant) == static_cast<u64>(*number)) {
      info.write(self.writer, info.bits_of(constant));
      return {};
    }

    valid += fmt::format("{}{}", valid.empty() ? "" : ", ", constant.name);
  }

  return std::unexpected(fmt::format("{}: unknown value {}, valid: {}", path, simdjson::minify(value), valid));
}

auto PatchTranslator::asset(
  this PatchTranslator& self, const std::string& path, const AssetType expected, const simdjson::dom::element value
) -> ArgStatus {
  auto text = std::string_view();
  if (value.is_null() || (!value.get(text) && text.empty())) {
    self.writer = UUID(nullptr).str();
    return {};
  }

  if (!value.is_string()) {
    return type_error(path, "an asset uuid or path, or null", value);
  }

  const auto uuid = resolve_asset(text);
  if (!uuid) {
    return std::unexpected(fmt::format("{}: {}", path, uuid.error()));
  }

  const auto type = App::mod<AssetManager>().get_asset(*uuid)->type;
  if (type != expected) {
    return std::unexpected(
      fmt::format(
        "{}: takes a {}, '{}' is a {}",
        path,
        AssetManager::to_asset_type_sv(expected),
        text,
        AssetManager::to_asset_type_sv(type)
      )
    );
  }

  self.writer = uuid->str();

  return {};
}

auto PatchTranslator::integer(
  this PatchTranslator& self, const std::string& path, const IntegerInfo info, const simdjson::dom::element value
) -> ArgStatus {
  const auto bits = info.width * 8;
  const auto number = json_integer(value);
  if (!number.has_value()) {
    // only a u64 above what an i64 holds gets here as an integer
    auto big = 0_u64;
    if (value.get(big)) {
      return type_error(path, "an integer", value);
    }

    if (info.is_signed || bits < 64) {
      return std::unexpected(fmt::format("{}: {} is out of range for {}", path, big, info.name));
    }

    self.writer = big;

    return {};
  }

  const auto value_bits = info.is_signed ? bits - 1 : bits;
  const auto max = value_bits >= 63 ? std::numeric_limits<i64>::max() : (1_i64 << value_bits) - 1;
  const auto min = info.is_signed ? -max - 1 : 0;
  if (*number < min || *number > max) {
    return std::unexpected(fmt::format("{}: {} is out of range for {}", path, *number, info.name));
  }

  self.writer = *number;

  return {};
}

auto PatchTranslator::primitive(
  this PatchTranslator& self,
  const std::string& path,
  const ecs_primitive_kind_t kind,
  const simdjson::dom::element value
) -> ArgStatus {
  if (const auto info = integer_info(kind); info.has_value()) {
    return self.integer(path, *info, value);
  }

  auto text = std::string_view();
  switch (kind) {
    case EcsBool: {
      auto flag = false;
      if (value.get(flag)) {
        return type_error(path, "a boolean", value);
      }

      self.writer = flag;
    } break;
    case EcsF32:
    case EcsF64: {
      const auto number = json_number(value);
      if (!number.has_value()) {
        return type_error(path, "a number", value);
      }

      if (kind == EcsF32 && !std::isfinite(static_cast<f32>(*number))) {
        return std::unexpected(fmt::format("{}: {} is out of range for f32", path, *number));
      }

      self.writer = *number;
    } break;
    case EcsChar  :
    case EcsString: {
      if (value.get(text) || (kind == EcsChar && text.size() != 1)) {
        return type_error(path, kind == EcsChar ? "a one character string" : "a string", value);
      }

      self.writer = text;
    } break;
    default: return std::unexpected(fmt::format("{}: {} fields can't be edited", path, primitive_name(kind)));
  }

  return {};
}

auto PatchTranslator::value(
  this PatchTranslator& self, const std::string& path, const flecs::entity_t type, const simdjson::dom::element value
) -> ArgStatus {
  auto& world = self.scene.world;
  if (const auto* asset_tag = flecs::entity(world, type).try_get<AssetRefTag>()) {
    return self.asset(path, asset_tag->type, value);
  }

  if (type == world.id<glm::quat>()) {
    return self.rotation(path, value);
  }

  if (type == world.id<std::string>()) {
    return self.primitive(path, EcsString, value);
  }

  if (const auto kind = primitive_kind(world, type); kind.has_value()) {
    return self.primitive(path, *kind, value);
  }

  if (ecs_get(world, type, EcsEnum) != nullptr) {
    return self.enumeration(path, type, value);
  }

  if (ecs_get(world, type, EcsStruct) != nullptr) {
    return self.structure(path, type, value);
  }

  return std::unexpected(fmt::format("{}: this field can't be edited", path));
}

auto translate_component_patch(Scene& scene, const flecs::id component, const simdjson::dom::object patch)
  -> std::expected<std::string, std::string> {
  ZoneScoped;

  if (component == scene.world.id<MeshComponent>() && !patch.at_key("model_uuid").error()) {
    return std::unexpected("MeshComponent.model_uuid: a model is placed as an entity, it can't be swapped in place");
  }

  auto translator = PatchTranslator{.scene = scene};
  if (auto status = translator.members(component_name(component), component.raw_id(), patch); !status) {
    return std::unexpected(std::move(status.error()));
  }

  return translator.writer.stream.str();
}

static auto write_fields(
  JsonWriter& writer, const flecs::world& world, flecs::entity_t type, option<simdjson::dom::object> defaults
) -> void;

static auto write_field(
  JsonWriter& writer,
  const flecs::world& world,
  const ecs_member_t& member,
  const option<simdjson::dom::object> defaults
) -> void {
  auto field_default = simdjson::dom::element();
  const auto has_default = defaults.has_value() && !defaults->at_key(member.name).get(field_default);
  const auto* asset_tag = flecs::entity(world, member.type).try_get<AssetRefTag>();
  const auto kind = primitive_kind(world, member.type);
  const auto vector = vector_name(world, member.type);

  writer.begin_obj();
  writer["name"] = std::string_view(member.name);
  if (member.count > 1) {
    writer["type"] = "array";
    writer["readonly"] = true;
  } else if (asset_tag != nullptr) {
    writer["type"] = "asset";
    writer["asset_type"] = AssetManager::to_asset_type_sv(asset_tag->type);
  } else if (member.type == world.id<glm::quat>()) {
    writer["type"] = "rotation";
  } else if (member.type == world.id<std::string>()) {
    writer["type"] = "string";
  } else if (kind.has_value()) {
    writer["type"] = primitive_name(*kind);
  } else if (!vector.empty()) {
    writer["type"] = vector;
  } else if (ecs_get(world, member.type, EcsEnum) != nullptr) {
    writer["type"] = "enum";
    writer.key("constants");
    writer.begin_array();
    for (const auto& constant : enum_info(world, member.type).constants) {
      writer.str(constant.name);
    }
    writer.end_array();
  } else if (ecs_get(world, member.type, EcsStruct) != nullptr) {
    auto nested = simdjson::dom::object();
    const auto has_nested = has_default && !field_default.get(nested);
    writer["type"] = "struct";
    writer.key("fields");
    write_fields(writer, world, member.type, has_nested ? option<simdjson::dom::object>(nested) : nullopt);
    writer.end_obj();
    return;
  } else {
    writer["type"] = "opaque";
    writer["readonly"] = true;
  }

  if (has_default) {
    writer.key("default");
    writer.raw(simdjson::minify(field_default));
  }
  writer.end_obj();
}

static auto write_fields(
  JsonWriter& writer,
  const flecs::world& world,
  const flecs::entity_t type,
  const option<simdjson::dom::object> defaults
) -> void {
  writer.begin_array();
  for (const auto& member : struct_members(world, type)) {
    write_field(writer, world, member, defaults);
  }
  writer.end_array();
}

auto write_component_schema(JsonWriter& writer, Scene& scene, const flecs::id component) -> void {
  ZoneScoped;

  auto& world = scene.world;
  auto parser = simdjson::dom::parser();
  auto defaults = option<simdjson::dom::object>();

  const auto* type_info = ecs_get_type_info(world, component.raw_id());
  const auto is_tag = type_info == nullptr || type_info->size == 0;
  if (auto* instance = is_tag ? nullptr : ecs_value_new(world, component.raw_id())) {
    auto assets = std::vector<UUID>();
    auto defaults_writer = JsonWriter::compact();
    write_component(defaults_writer, world, component, instance, assets);
    ecs_value_free(world, component.raw_id(), instance);

    auto root = simdjson::dom::object();
    if (!parser.parse(defaults_writer.stream.str()).get(root)) {
      defaults = root;
    }
  }

  writer.begin_obj();
  writer["component"] = component_name(component);
  writer["path"] = component.entity().path().c_str();
  writer["is_tag"] = is_tag;
  writer.key("fields");
  write_fields(writer, world, component.raw_id(), defaults);
  writer.end_obj();
}
} // namespace ox
