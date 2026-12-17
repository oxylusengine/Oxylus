#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "Lexer.hpp"

namespace ox::ecsgen {
struct Field {
  std::string_view name = {};
  bool transient = false;
};

// only the enums renamed with OX_ENUM, `ComponentRegistry::bind` registers the rest on its own
struct EnumName {
  std::string_view type = {};
  std::string_view flecs_name = {};
};

struct Component {
  std::string qualified_name = {};
  std::string_view name = {};
  // empty keeps the struct's name
  std::string_view flecs_name = {};
  bool networked = false;
  // every instance field in declaration order, transient ones too
  std::vector<Field> fields = {};
  std::vector<EnumName> enums = {};
  u32 line = 0;
};

struct ParseResult {
  std::vector<Component> components = {};
  std::vector<Diagnostic> diagnostics = {};
};

// Finds the OX_COMPONENT structs and lists their fields.
//
// This isn't a C++ frontend and doesn't try to be one. It only tells where each member declaration ends and what
// kind it is, never what a type or an initializer means. That is enough because the generated code destructures each
// component into as many names as fields were found here, so the compiler rejects any list that is missing a field or
// has one too many.
//
// The result points into `source`
auto parse(std::string_view source) -> ParseResult;
} // namespace ox::ecsgen
