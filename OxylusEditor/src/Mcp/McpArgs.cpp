#include "Mcp/McpArgs.hpp"

#include <algorithm>
#include <cmath>

namespace ox {
auto page_text(const std::span<const std::string> lines, const PageArgs& page) -> std::string {
  if (lines.empty()) {
    return "nothing found";
  }

  const auto shown = lines.subspan(std::min<usize>(page.offset, lines.size()));
  const auto count = std::min<usize>(page.limit, shown.size());
  auto text = std::string();
  for (const auto& line : shown.first(count)) {
    text += line;
    text += '\n';
  }

  if (count < shown.size()) {
    text += fmt::format("{} more, continue with offset {}\n", shown.size() - count, page.offset + count);
  }

  return text;
}

auto json_type_name(const simdjson::dom::element_type type) -> std::string_view {
  switch (type) {
    case simdjson::dom::element_type::ARRAY     : return "an array";
    case simdjson::dom::element_type::OBJECT    : return "an object";
    case simdjson::dom::element_type::INT64     :
    case simdjson::dom::element_type::UINT64    : return "an integer";
    case simdjson::dom::element_type::DOUBLE    : return "a number";
    case simdjson::dom::element_type::STRING    : return "a string";
    case simdjson::dom::element_type::BOOL      : return "a boolean";
    case simdjson::dom::element_type::NULL_VALUE: return "null";
    default                                     : return "something else";
  }
}

auto type_error(const std::string_view path, const std::string_view expected, const simdjson::dom::element value)
  -> std::unexpected<std::string> {
  return std::unexpected(
    fmt::format(
      "argument '{}': expected {}, got {}",
      path.empty() ? "arguments" : path,
      expected,
      json_type_name(value.type())
    )
  );
}

auto json_integer(const simdjson::dom::element value) -> option<i64> {
  auto integer = 0_i64;
  if (!value.get(integer)) {
    return integer;
  }

  auto number = 0.0;
  if (value.get(number) || std::trunc(number) != number || std::fabs(number) >= 9.0e18) {
    return nullopt;
  }

  return static_cast<i64>(number);
}

auto json_number(const simdjson::dom::element value) -> option<f64> {
  auto number = 0.0;
  if (value.get(number)) {
    return nullopt;
  }

  return number;
}

auto read_numbers(const std::string_view path, const simdjson::dom::element value, const std::span<f32> out)
  -> ArgStatus {
  auto array = simdjson::dom::array();
  if (value.get(array) || array.size() != out.size()) {
    return std::unexpected(fmt::format("argument '{}': expected an array of {} numbers", path, out.size()));
  }

  for (usize i = 0; i < out.size(); i++) {
    const auto number = json_number(array.at(i));
    if (!number.has_value()) {
      return type_error(fmt::format("{}[{}]", path, i), "a number", array.at(i));
    }

    out[i] = static_cast<f32>(*number);
  }

  return {};
}

auto check_limits(const std::string_view path, const std::string_view what, const f64 value, const ArgLimits limits)
  -> ArgStatus {
  if (value < limits.min) {
    return std::unexpected(fmt::format("argument '{}': {} {} is below {}", path, what, value, limits.min));
  }

  if (value > limits.max) {
    return std::unexpected(fmt::format("argument '{}': {} {} is above {}", path, what, value, limits.max));
  }

  return {};
}

auto write_limits(
  JsonWriter& writer, const std::string_view min_key, const std::string_view max_key, const ArgLimits limits
) -> void {
  if (std::isfinite(limits.min)) {
    writer[min_key] = limits.min;
  }

  if (std::isfinite(limits.max)) {
    writer[max_key] = limits.max;
  }
}

auto ArgReader::path_of(this const ArgReader& self, const std::string_view name) -> std::string {
  return self.path.empty() ? std::string(name) : fmt::format("{}.{}", self.path, name);
}

auto ArgReader::keep(this ArgReader& self, const ArgStatus& status) -> void {
  if (!status && self.error.empty()) {
    self.error = status.error();
  }
}

auto ArgReader::finish(this const ArgReader& self) -> ArgStatus {
  // a misspelled key goes first, it is usually why a required one is missing
  for (const auto& [key, _] : self.object) {
    if (std::ranges::contains(self.names, key)) {
      continue;
    }

    auto valid = std::string();
    for (const auto name : self.names) {
      valid += fmt::format("{}{}", valid.empty() ? "" : ", ", name);
    }

    return std::unexpected(
      valid.empty() ? fmt::format("unknown argument '{}', this tool takes none", self.path_of(key))
                    : fmt::format("unknown argument '{}', valid: {}", self.path_of(key), valid)
    );
  }

  if (!self.error.empty()) {
    return std::unexpected(self.error);
  }

  return {};
}

auto ArgType<bool>::read(ArgContext&, const std::string_view path, const simdjson::dom::element value, bool& out)
  -> ArgStatus {
  if (value.get(out)) {
    return type_error(path, "a boolean", value);
  }

  return {};
}

auto ArgType<std::string>::read(
  ArgContext&, const std::string_view path, const simdjson::dom::element value, std::string& out
) -> ArgStatus {
  auto text = std::string_view();
  if (value.get(text)) {
    return type_error(path, "a string", value);
  }

  out = text;

  return {};
}

auto ArgType<simdjson::dom::object>::read(
  ArgContext&, const std::string_view path, const simdjson::dom::element value, simdjson::dom::object& out
) -> ArgStatus {
  if (value.get(out)) {
    return type_error(path, "an object", value);
  }

  return {};
}
} // namespace ox
