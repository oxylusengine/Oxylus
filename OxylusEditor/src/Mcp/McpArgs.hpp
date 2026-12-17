#pragma once

#include <concepts>
#include <expected>
#include <fmt/format.h>
#include <glm/vec2.hpp>
#include <glm/vec3.hpp>
#include <glm/vec4.hpp>
#include <limits>
#include <simdjson.h>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Core/Option.hpp"
#include "Core/Types.hpp"
#include "Mcp/McpServer.hpp"
#include "Utils/JsonWriter.hpp"
#include "Utils/StringUtils.hpp"

namespace ox {
class Scene;

// A tool's arguments are a plain struct with one `declare`, which both the json schema and the parser come from:
//
//   struct TreeArgs : SceneArgs {
//     option<flecs::entity> root = nullopt;
//     u32 limit = 500;
//
//     auto declare(this auto& self, auto& args) -> void {
//       self.SceneArgs::declare(args);
//       args.optional("root", self.root, "entity to start from, default all roots");
//       args.optional("limit", self.limit, "lines to return", {.min = 1, .max = 5000});
//     }
//   };
//
// An optional member that isn't an `option` keeps its value when left out, which the schema shows as the default. What
// a member's type accepts is up to its `ArgType`. McpRefs.hpp has the ones for scenes, entities, components and assets

using ArgStatus = std::expected<void, std::string>;

// of the value for numbers, of the item count for lists
struct ArgLimits {
  f64 min = -std::numeric_limits<f64>::infinity();
  f64 max = std::numeric_limits<f64>::infinity();
};

struct ArgContext {
  Editor& editor;
  // set once a `SceneArg` was read, which is why `SceneArgs::declare` comes first
  Scene* scene = nullptr;
};

// - `schema(JsonWriter&)` writes the keys of the value's schema, "type" and the like
// - `write(JsonWriter&, const T&)`, only if there is one, writes a value, which also shows defaults in the schema
// - `read(ArgContext&, path, element, T&)` parses, its error names `path`
// - `read_absent(ArgContext&, path, T&)`, only if there is one, runs when an optional argument is left out
template <typename T>
struct ArgType;

// the names an enum argument takes, as `constexpr static std::pair<std::string_view, E> VALUES[]`
template <typename E>
struct ArgEnum;

// for a field where null means something other than leaving it out, `value` stays default constructed on null
template <typename T>
struct Nullable {
  bool is_given = false;
  T value = {};
};

// an object used as a map, in the order the keys were given
template <typename T>
struct NamedArgs {
  std::vector<std::pair<std::string, T>> items = {};
};

struct NoArgs {
  auto declare(this auto&, auto&) -> void {}
};

// what every listing tool takes, shown by `page_text`
struct PageArgs {
  u32 limit = 200;
  u32 offset = 0;

  auto declare(this auto& self, auto& args) -> void {
    args.optional("limit", self.limit, "lines to return", {.min = 1, .max = 5000});
    args.optional("offset", self.offset, "lines to skip, a cut off listing ends with the offset to go on from");
  }
};

auto page_text(std::span<const std::string> lines, const PageArgs& page) -> std::string;

auto json_type_name(simdjson::dom::element_type type) -> std::string_view;
auto type_error(std::string_view path, std::string_view expected, simdjson::dom::element value)
  -> std::unexpected<std::string>;
// takes a float without a fraction too
auto json_integer(simdjson::dom::element value) -> option<i64>;
auto json_number(simdjson::dom::element value) -> option<f64>;
auto read_numbers(std::string_view path, simdjson::dom::element value, std::span<f32> out) -> ArgStatus;
auto check_limits(std::string_view path, std::string_view what, f64 value, ArgLimits limits) -> ArgStatus;
auto write_limits(JsonWriter& writer, std::string_view min_key, std::string_view max_key, ArgLimits limits) -> void;

struct ArgSchema {
  JsonWriter& writer;
  std::vector<std::string_view> required_names = {};

  template <typename T>
  auto required(
    this ArgSchema& self, std::string_view name, const T& member, std::string_view description, ArgLimits limits = {}
  ) -> void {
    self.required_names.push_back(name);
    self.property(name, member, description, limits);
  }

  template <typename T>
  auto optional(
    this ArgSchema& self, std::string_view name, const T& member, std::string_view description, ArgLimits limits = {}
  ) -> void {
    self.property(name, member, description, limits, true);
  }

private:
  template <typename T>
  auto property(
    this ArgSchema& self,
    std::string_view name,
    const T& member,
    std::string_view description,
    ArgLimits limits,
    bool has_default = false
  ) -> void {
    using Type = ArgType<T>;

    self.writer.key(name);
    self.writer.begin_obj();
    Type::schema(self.writer);
    self.writer["description"] = description;
    if constexpr (requires { Type::limits(self.writer, limits); }) {
      Type::limits(self.writer, limits);
    }

    if constexpr (requires { Type::write(self.writer, member); }) {
      if (has_default) {
        self.writer.key("default");
        Type::write(self.writer, member);
      }
    }

    self.writer.end_obj();
  }
};

struct ArgReader {
  ArgContext& context;
  simdjson::dom::object object;
  std::string path = {};
  std::vector<std::string_view> names = {};
  std::string error = {};

  template <typename T>
  auto required(this ArgReader& self, std::string_view name, T& member, std::string_view, ArgLimits limits = {})
    -> void {
    if (!self.read(name, member, limits) && self.error.empty()) {
      self.error = fmt::format("argument '{}' is required", self.path_of(name));
    }
  }

  template <typename T>
  auto optional(this ArgReader& self, std::string_view name, T& member, std::string_view, ArgLimits limits = {})
    -> void {
    if (self.read(name, member, limits) || !self.error.empty()) {
      return;
    }

    if constexpr (requires { ArgType<T>::read_absent(self.context, self.path, member); }) {
      self.keep(ArgType<T>::read_absent(self.context, self.path_of(name), member));
    }
  }

  // the first thing that went wrong, a key nothing declared included
  auto finish(this const ArgReader& self) -> ArgStatus;

private:
  auto path_of(this const ArgReader& self, std::string_view name) -> std::string;
  auto keep(this ArgReader& self, const ArgStatus& status) -> void;

  // false when the argument was left out. Null counts as left out, except for a `Nullable`
  template <typename T>
  auto read(this ArgReader& self, std::string_view name, T& member, ArgLimits limits) -> bool {
    using Type = ArgType<T>;

    self.names.push_back(name);
    simdjson::dom::element value;
    if (!self.error.empty() || self.object.at_key(name).get(value)) {
      return false;
    }

    if (value.is_null() && !requires { Type::TAKES_NULL; }) {
      return false;
    }

    const auto value_path = self.path_of(name);
    auto status = Type::read(self.context, value_path, value, member);
    if constexpr (requires { Type::check(value_path, member, limits); }) {
      if (status) {
        status = Type::check(value_path, member, limits);
      }
    }

    self.keep(status);

    return true;
  }
};

template <typename T>
concept ArgStruct = requires(T value, ArgReader& reader) { value.declare(reader); };

// writes a struct's current values in the shape a tool takes them, for reading something back that another tool edits
struct ArgWriter {
  JsonWriter& writer;

  template <typename T>
  auto optional(this ArgWriter& self, std::string_view name, const T& member, std::string_view, ArgLimits = {})
    -> void {
    self.writer.key(name);
    ArgType<T>::write(self.writer, member);
  }
};

template <ArgStruct T>
auto write_arg_schema(JsonWriter& writer) -> void {
  auto defaults = T{};
  auto schema = ArgSchema{.writer = writer};

  writer["type"] = "object";
  writer.key("properties");
  writer.begin_obj();
  defaults.declare(schema);
  writer.end_obj();

  if (!schema.required_names.empty()) {
    writer.key("required");
    writer.begin_array();
    for (const auto name : schema.required_names) {
      writer.str(name);
    }
    writer.end_array();
  }

  writer["additionalProperties"] = false;
}

template <ArgStruct T>
struct ArgType<T> {
  static auto schema(JsonWriter& writer) -> void { write_arg_schema<T>(writer); }

  static auto read(ArgContext& context, std::string_view path, simdjson::dom::element value, T& out) -> ArgStatus {
    auto object = simdjson::dom::object();
    if (value.get(object)) {
      return type_error(path, "an object", value);
    }

    auto reader = ArgReader{.context = context, .object = object, .path = std::string(path)};
    out.declare(reader);

    return reader.finish();
  }
};

template <>
struct ArgType<bool> {
  static auto schema(JsonWriter& writer) -> void { writer["type"] = "boolean"; }
  static auto write(JsonWriter& writer, bool value) -> void { writer = value; }
  static auto read(ArgContext&, std::string_view path, simdjson::dom::element value, bool& out) -> ArgStatus;
};

template <>
struct ArgType<std::string> {
  static auto schema(JsonWriter& writer) -> void { writer["type"] = "string"; }
  static auto read(ArgContext&, std::string_view path, simdjson::dom::element value, std::string& out) -> ArgStatus;
};

template <std::integral T>
struct ArgType<T> {
  static auto schema(JsonWriter& writer) -> void { writer["type"] = "integer"; }
  static auto limits(JsonWriter& writer, ArgLimits limits) -> void {
    write_limits(writer, "minimum", "maximum", limits);
  }
  static auto write(JsonWriter& writer, T value) -> void { writer.raw(fmt::format("{}", value)); }

  static auto read(ArgContext&, std::string_view path, simdjson::dom::element value, T& out) -> ArgStatus {
    const auto integer = json_integer(value);
    if (!integer.has_value()) {
      return type_error(path, "an integer", value);
    }

    if (!std::in_range<T>(*integer)) {
      return std::unexpected(fmt::format("argument '{}': {} is out of range", path, *integer));
    }

    out = static_cast<T>(*integer);

    return {};
  }

  static auto check(std::string_view path, T value, ArgLimits limits) -> ArgStatus {
    return check_limits(path, "value", static_cast<f64>(value), limits);
  }
};

template <std::floating_point T>
struct ArgType<T> {
  static auto schema(JsonWriter& writer) -> void { writer["type"] = "number"; }
  static auto limits(JsonWriter& writer, ArgLimits limits) -> void {
    write_limits(writer, "minimum", "maximum", limits);
  }
  static auto write(JsonWriter& writer, T value) -> void { writer.raw(fmt::format("{}", value)); }

  static auto read(ArgContext&, std::string_view path, simdjson::dom::element value, T& out) -> ArgStatus {
    const auto number = json_number(value);
    if (!number.has_value()) {
      return type_error(path, "a number", value);
    }

    out = static_cast<T>(*number);

    return {};
  }

  static auto check(std::string_view path, T value, ArgLimits limits) -> ArgStatus {
    return check_limits(path, "value", static_cast<f64>(value), limits);
  }
};

template <glm::length_t N>
struct ArgType<glm::vec<N, f32>> {
  static auto schema(JsonWriter& writer) -> void {
    writer["type"] = "array";
    writer.key("items");
    writer.raw(R"({"type":"number"})");
    writer["minItems"] = N;
    writer["maxItems"] = N;
  }

  static auto read(ArgContext&, std::string_view path, simdjson::dom::element value, glm::vec<N, f32>& out)
    -> ArgStatus {
    return read_numbers(path, value, std::span<f32>(&out.x, static_cast<usize>(N)));
  }

  static auto write(JsonWriter& writer, const glm::vec<N, f32>& value) -> void {
    writer.begin_array();
    for (glm::length_t i = 0; i < N; i++) {
      writer = value[i];
    }
    writer.end_array();
  }
};

template <typename E>
  requires std::is_enum_v<E>
struct ArgType<E> {
  static auto schema(JsonWriter& writer) -> void {
    writer["type"] = "string";
    writer.key("enum");
    writer.begin_array();
    for (const auto& [name, _] : ArgEnum<E>::VALUES) {
      writer.str(name);
    }
    writer.end_array();
  }

  static auto write(JsonWriter& writer, E value) -> void {
    for (const auto& [name, candidate] : ArgEnum<E>::VALUES) {
      if (candidate == value) {
        writer.str(name);
        return;
      }
    }

    writer.raw("null");
  }

  static auto read(ArgContext&, std::string_view path, simdjson::dom::element value, E& out) -> ArgStatus {
    auto text = std::string_view();
    if (value.get(text)) {
      return type_error(path, "a string", value);
    }

    auto valid = std::string();
    for (const auto& [name, candidate] : ArgEnum<E>::VALUES) {
      if (StringUtils::iequals(name, text)) {
        out = candidate;
        return {};
      }

      valid += fmt::format("{}{}", valid.empty() ? "" : ", ", name);
    }

    return std::unexpected(fmt::format("argument '{}': unknown value '{}', valid: {}", path, text, valid));
  }
};

// any json object, for what only the live scene can check, such as component fields
template <>
struct ArgType<simdjson::dom::object> {
  static auto schema(JsonWriter& writer) -> void { writer["type"] = "object"; }
  static auto read(ArgContext&, std::string_view path, simdjson::dom::element value, simdjson::dom::object& out)
    -> ArgStatus;
};

// any json value
template <>
struct ArgType<simdjson::dom::element> {
  static auto schema(JsonWriter&) -> void {}
  static auto read(ArgContext&, std::string_view, simdjson::dom::element value, simdjson::dom::element& out)
    -> ArgStatus {
    out = value;

    return {};
  }
};

// `option` is an alias that picks its storage per type, so it is matched by what it can do
template <typename T>
concept ArgOption = requires(T value) {
  value.has_value();
  value = nullopt;
};

template <ArgOption T>
struct ArgType<T> {
  using Value = std::remove_cvref_t<decltype(*std::declval<T&>())>;
  using Type = ArgType<Value>;

  static auto schema(JsonWriter& writer) -> void { Type::schema(writer); }

  static auto limits(JsonWriter& writer, ArgLimits limits) -> void {
    if constexpr (requires { Type::limits(writer, limits); }) {
      Type::limits(writer, limits);
    }
  }

  static auto read(ArgContext& context, std::string_view path, simdjson::dom::element value, T& out) -> ArgStatus {
    auto parsed = Value{};
    auto status = Type::read(context, path, value, parsed);
    if (status) {
      out = std::move(parsed);
    }

    return status;
  }

  static auto check(std::string_view path, const T& value, ArgLimits limits) -> ArgStatus {
    if constexpr (requires { Type::check(path, *value, limits); }) {
      if (value.has_value()) {
        return Type::check(path, *value, limits);
      }
    }

    return {};
  }
};

template <typename T>
struct ArgType<Nullable<T>> {
  constexpr static bool TAKES_NULL = true;

  static auto schema(JsonWriter& writer) -> void {
    writer.key("anyOf");
    writer.begin_array();
    writer.begin_obj();
    ArgType<T>::schema(writer);
    writer.end_obj();
    writer.raw(R"({"type":"null"})");
    writer.end_array();
  }

  static auto read(ArgContext& context, std::string_view path, simdjson::dom::element value, Nullable<T>& out)
    -> ArgStatus {
    out.is_given = true;

    return value.is_null() ? ArgStatus{} : ArgType<T>::read(context, path, value, out.value);
  }
};

template <typename T>
struct ArgType<std::vector<T>> {
  static auto schema(JsonWriter& writer) -> void {
    writer["type"] = "array";
    writer.key("items");
    writer.begin_obj();
    ArgType<T>::schema(writer);
    writer.end_obj();
  }

  static auto limits(JsonWriter& writer, ArgLimits limits) -> void {
    write_limits(writer, "minItems", "maxItems", limits);
  }

  static auto read(ArgContext& context, std::string_view path, simdjson::dom::element value, std::vector<T>& out)
    -> ArgStatus {
    auto array = simdjson::dom::array();
    if (value.get(array)) {
      return type_error(path, "an array", value);
    }

    for (const auto item : array) {
      const auto item_path = fmt::format("{}[{}]", path, out.size());
      if (const auto status = ArgType<T>::read(context, item_path, item, out.emplace_back()); !status) {
        return status;
      }
    }

    return {};
  }

  static auto check(std::string_view path, const std::vector<T>& value, ArgLimits limits) -> ArgStatus {
    return check_limits(path, "item count", static_cast<f64>(value.size()), limits);
  }
};

template <typename T>
struct ArgType<NamedArgs<T>> {
  static auto schema(JsonWriter& writer) -> void {
    writer["type"] = "object";
    writer.key("additionalProperties");
    writer.begin_obj();
    ArgType<T>::schema(writer);
    writer.end_obj();
  }

  static auto read(ArgContext& context, std::string_view path, simdjson::dom::element value, NamedArgs<T>& out)
    -> ArgStatus {
    auto object = simdjson::dom::object();
    if (value.get(object)) {
      return type_error(path, "an object", value);
    }

    for (const auto& [key, item] : object) {
      auto& [name, parsed] = out.items.emplace_back(std::string(key), T{});
      if (const auto status = ArgType<T>::read(context, fmt::format("{}.{}", path, name), item, parsed); !status) {
        return status;
      }
    }

    return {};
  }
};

// the parser owns what the arguments' json members point into, so it has to outlive them
template <ArgStruct Args>
auto parse_args(Editor& editor, const std::string_view arguments, simdjson::dom::parser& parser)
  -> std::expected<Args, std::string> {
  auto root = simdjson::dom::element();
  if (const auto error = parser.parse(arguments.data(), arguments.size()).get(root)) {
    return std::unexpected(fmt::format("the arguments are not valid json: {}", simdjson::error_message(error)));
  }

  auto context = ArgContext{.editor = editor};
  auto args = Args{};
  if (auto status = ArgType<Args>::read(context, {}, root, args); !status) {
    return std::unexpected(std::move(status.error()));
  }

  return args;
}

// arguments that know where the tool acts have an `aim`
template <typename Args>
concept AimedArgs = requires(const Args& args, Editor& editor) {
  { args.aim(editor) } -> std::same_as<AgentAim>;
};

template <ArgStruct Args>
auto add_tool(McpServer& server, McpToolInfo info, ToolResult (*handler)(Editor&, const Args&)) -> void {
  auto writer = JsonWriter::compact();
  writer.begin_obj();
  write_arg_schema<Args>(writer);
  writer.end_obj();

  server.tools.push_back(
    McpTool{
      .info = std::move(info),
      .input_schema = writer.stream.str(),
      .call = [handler](Editor& editor, std::string_view arguments) -> ToolResult {
        auto parser = simdjson::dom::parser();
        const auto args = parse_args<Args>(editor, arguments, parser);
        if (!args) {
          return std::unexpected(args.error());
        }

        return handler(editor, *args);
      },
      .aim = [](Editor& editor, std::string_view arguments) -> AgentAim {
        if constexpr (AimedArgs<Args>) {
          auto parser = simdjson::dom::parser();
          if (const auto args = parse_args<Args>(editor, arguments, parser); args.has_value()) {
            return args->aim(editor);
          }
        }

        return {};
      },
    }
  );
}
} // namespace ox
