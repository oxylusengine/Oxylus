#include "Parser.hpp"

#include <algorithm>
#include <format>
#include <initializer_list>
#include <span>
#include <utility>

namespace ox::ecsgen {
enum class DeclarationKind : u8 {
  Field,
  ArrayField,
  BitField,
  FunctionPointerField,
  Function,
  Enum,
  // nested types, aliases, statics, templates, friends
  Other,
};

struct Declaration {
  DeclarationKind kind = DeclarationKind::Other;
  // what it declares, empty when that doesn't matter
  std::string_view name = {};
};

static auto is_any_of(const std::string_view text, std::initializer_list<std::string_view> options) -> bool {
  return std::ranges::contains(options, text);
}

static auto is_marker(const Token& token) -> bool {
  return is_any_of(token.text, {"OX_COMPONENT", "OX_TRANSIENT", "OX_ENUM"});
}

static auto is_open_bracket(const Token& token) -> bool {
  return token.kind == TokenKind::Punct && is_any_of(token.text, {"(", "[", "{"});
}

static auto is_string(const Token& token) -> bool {
  return token.kind == TokenKind::Literal && token.text.starts_with('"');
}

static auto unquoted(const Token& token) -> std::string_view { return token.text.substr(1, token.text.size() - 2); }

// The first error in a component gives up on that component, the functions that can hit one return false
struct Parser {
  std::span<const Token> tokens = {};
  usize pos = 0;
  std::vector<std::string_view> namespaces = {};
  ParseResult result = {};

  auto peek(this const Parser& self, const usize offset = 0) -> const Token& {
    return self.tokens[std::min(self.pos + offset, self.tokens.size() - 1)];
  }

  auto is(this const Parser& self, const std::string_view text, const usize offset = 0) -> bool {
    return self.peek(offset).text == text;
  }

  auto accept(this Parser& self, const std::string_view text) -> bool {
    if (!self.is(text))
      return false;

    self.pos += 1;

    return true;
  }

  auto error(this Parser& self, const u32 line, std::string message) -> bool {
    self.result.diagnostics.push_back({.line = line, .message = std::move(message)});

    return false;
  }

  auto unexpected(this Parser& self, const std::string_view expected) -> bool {
    return self.error(self.peek().line, std::format("expected {}, found '{}'", expected, self.peek().text));
  }

  // one token, or a whole bracket group
  auto step(this Parser& self) -> void {
    self.pos = is_open_bracket(self.peek()) ? self.peek().match + 1 : self.pos + 1;
  }

  // the end of the struct body or of the file, no declaration runs past either
  auto at_body_end(this const Parser& self) -> bool { return self.is("}") || self.peek().kind == TokenKind::End; }

  auto skip_past_semicolon(this Parser& self) -> bool {
    while (!self.is(";")) {
      if (self.at_body_end())
        return self.unexpected("';'");

      self.step();
    }

    self.pos += 1;

    return true;
  }

  // ends after a `{}` body or a `;`, whichever comes first
  auto skip_past_body(this Parser& self) -> bool {
    while (!self.is(";") && !self.is("{")) {
      if (self.at_body_end())
        return self.unexpected("';' or a body");

      self.step();
    }

    self.step();

    return true;
  }

  // a `<` in front of a declared name always opens template arguments, comparisons there need parentheses
  auto skip_template_arguments(this Parser& self) -> bool {
    const auto line = self.peek().line;
    auto depth = 0_sz;
    do {
      if (self.at_body_end() || self.is(";"))
        return self.error(line, "'<' is never closed");

      if (self.is("<"))
        depth += 1;
      else if (self.is(">"))
        depth -= 1;

      self.step();
    } while (depth > 0);

    return true;
  }

  // Reads one member declaration and moves past it. What it is follows from the first token that ends its specifiers
  // and name: `(` makes it a function, `=`, `{` or `;` a field, and so on
  auto parse_declaration(this Parser& self, Declaration& declaration) -> bool {
    const auto begin = self.pos;
    const auto keyword = self.peek().text;
    auto identifier_count = 0_sz;
    auto is_static = false;

    while (!is_any_of(self.peek().text, {";", "=", "{", ":", ",", "(", "operator"})) {
      const auto& token = self.peek();
      if (self.at_body_end())
        return self.unexpected("';'");

      if (token.kind == TokenKind::Directive)
        return self.error(token.line, "preprocessor lines aren't supported between the fields of a component");

      if (is_marker(token))
        return self.error(token.line, std::format("{} goes in front of the whole declaration", token.text));

      if (self.is("<")) {
        if (!self.skip_template_arguments())
          return false;

        continue;
      }

      if (self.is("[") && !self.is("[", 1))
        break;

      if (token.kind == TokenKind::Identifier) {
        is_static |= token.text == "static";
        identifier_count += 1;
        declaration.name = token.text;
      }

      self.step();
      if (
        is_any_of(token.text, {"alignas", "decltype", "explicit", "requires", "__attribute__", "__declspec"}) &&
        self.is("(")
      )
        self.step();
    }

    const auto& stop = self.peek();

    if (is_any_of(keyword, {"using", "typedef", "static_assert"}))
      return self.skip_past_semicolon();

    if (is_any_of(keyword, {"template", "friend"}))
      return self.skip_past_body();

    if (is_any_of(keyword, {"enum", "struct", "class", "union"})) {
      const auto is_forward_declaration = stop.text == ";" && self.pos - begin == 2;
      if (is_any_of(stop.text, {"{", ":"}) || is_forward_declaration) {
        declaration.kind = keyword == "enum" ? DeclarationKind::Enum : DeclarationKind::Other;
        if (!self.skip_past_body())
          return false;

        // an opaque declaration ended with its own `;`
        if (self.tokens[self.pos - 1].text == ";" || self.accept(";"))
          return true;

        return self.error(self.peek().line, "declare a nested type and the field that uses it separately");
      }
    }

    if (is_any_of(stop.text, {"(", "operator"})) {
      const auto is_pointer = stop.text == "(" && (self.is("*", 1) || self.is("&", 1));
      if (!is_pointer) {
        declaration.kind = DeclarationKind::Function;
        // the name before `operator` is its return type
        if (stop.text == "operator")
          declaration.name = {};

        return self.skip_past_body();
      }

      if (!is_static)
        declaration.kind = DeclarationKind::FunctionPointerField;

      return self.skip_past_semicolon();
    }

    if (is_static)
      return self.skip_past_semicolon();

    // at least a type and a name
    if (identifier_count < 2)
      return self.unexpected("a field declaration");

    if (stop.text == ",")
      return self.error(stop.line, "declare one field per line");

    declaration.kind = stop.text == "["   ? DeclarationKind::ArrayField
                       : stop.text == ":" ? DeclarationKind::BitField
                                          : DeclarationKind::Field;
    return self.skip_past_semicolon();
  }

  auto parse_member(this Parser& self, Component& component) -> bool {
    if (self.accept(";"))
      return true;

    if (is_any_of(self.peek().text, {"public", "protected", "private"}) && self.is(":", 1)) {
      self.pos += 2;

      return true;
    }

    const auto line = self.peek().line;
    const auto is_transient = self.accept("OX_TRANSIENT");
    const auto is_renamed_enum = !is_transient && self.accept("OX_ENUM");
    auto enum_name = std::string_view{};
    if (is_renamed_enum) {
      if (!self.is("(") || !is_string(self.peek(1)) || !self.is(")", 2))
        return self.error(line, "OX_ENUM takes the enum's name, like OX_ENUM(\"LightType\")");

      enum_name = unquoted(self.peek(1));
      self.step();
    }

    auto declaration = Declaration{};
    if (!self.parse_declaration(declaration))
      return false;

    if (is_renamed_enum) {
      if (declaration.kind != DeclarationKind::Enum)
        return self.error(line, "OX_ENUM only applies to enums");

      component.enums.push_back({.type = declaration.name, .flecs_name = enum_name});

      return true;
    }

    switch (declaration.kind) {
      case DeclarationKind::Function:
        // flecs and the engine rely on designated initializers
        if (declaration.name == component.name)
          return self.error(line, "components are aggregates, they can't have constructors or destructors");

        [[fallthrough]];
      case DeclarationKind::Enum :
      case DeclarationKind::Other: return !is_transient || self.error(line, "OX_TRANSIENT only applies to fields");
      case DeclarationKind::ArrayField:
        if (!is_transient)
          return self.error(line, "array fields aren't serialized, wrap the array in a struct or mark it OX_TRANSIENT");

        break;
      case DeclarationKind::BitField:
        if (!is_transient)
          return self.error(line, "bit-fields aren't serialized, use a plain field or mark it OX_TRANSIENT");

        break;
      case DeclarationKind::FunctionPointerField:
        if (!is_transient)
          return self.error(line, "function pointers aren't serialized, mark it OX_TRANSIENT");

        break;
      case DeclarationKind::Field: break;
    }

    component.fields.push_back({.name = declaration.name, .transient = is_transient});

    return true;
  }

  // `(networked, name = "Name")`
  auto parse_component_arguments(this Parser& self, Component& component) -> bool {
    if (!self.accept("("))
      return self.unexpected("'(' after OX_COMPONENT");

    while (!self.accept(")")) {
      if (self.accept("networked")) {
        component.networked = true;
      } else if (self.is("name") && self.is("=", 1) && is_string(self.peek(2))) {
        component.flecs_name = unquoted(self.peek(2));
        self.pos += 3;
      } else {
        return self.unexpected("networked or name = \"...\"");
      }

      if (!self.accept(",") && !self.is(")"))
        return self.unexpected("',' or ')'");
    }

    return true;
  }

  auto parse_component_header(this Parser& self, Component& component) -> bool {
    if (!self.parse_component_arguments(component))
      return false;

    if (!self.accept("struct"))
      return self.unexpected("a struct after OX_COMPONENT");

    if (self.accept("alignas"))
      self.step();

    if (self.peek().kind != TokenKind::Identifier)
      return self.unexpected("the component's name");

    component.name = self.peek().text;
    self.pos += 1;
    self.accept("final");
    if (self.is(":"))
      return self.error(self.peek().line, "components can't have base classes");

    return self.is("{") || self.unexpected("'{'");
  }

  auto parse_component(this Parser& self) -> void {
    auto component = Component{.line = self.peek().line};
    self.pos += 1;
    if (!self.parse_component_header(component)) {
      // past the body it may have, so its markers aren't reported as misplaced too
      while (!self.at_body_end() && !self.is(";") && !self.is("{"))
        self.step();
      if (!self.at_body_end())
        self.step();

      return;
    }

    const auto body_end = self.peek().match;
    self.pos += 1;
    while (self.pos < body_end) {
      if (!self.parse_member(component)) {
        self.pos = body_end + 1;

        return;
      }
    }

    self.pos = body_end + 1;
    if (std::ranges::all_of(component.fields, &Field::transient)) {
      self.error(component.line, std::format("{} has no field to serialize", component.name));

      return;
    }

    for (const auto& scope : self.namespaces)
      component.qualified_name += std::format("::{}", scope);
    component.qualified_name += std::format("::{}", component.name);
    self.result.components.push_back(std::move(component));
  }

  // only steps into namespaces, every other brace group is skipped whole
  auto parse_file(this Parser& self) -> void {
    // how many names each open namespace brace added, `namespace a::b {` adds two
    auto open_namespaces = std::vector<usize>{};

    while (self.peek().kind != TokenKind::End) {
      if (self.is("OX_COMPONENT")) {
        self.parse_component();
      } else if (self.accept("namespace")) {
        const auto previous_count = self.namespaces.size();
        while (self.peek().kind == TokenKind::Identifier || self.is("::")) {
          if (!self.is("::") && !self.is("inline"))
            self.namespaces.push_back(self.peek().text);

          self.pos += 1;
        }

        if (self.accept("{"))
          open_namespaces.push_back(self.namespaces.size() - previous_count);
        else
          self.namespaces.resize(previous_count);
      } else if (self.accept("}")) {
        self.namespaces.resize(self.namespaces.size() - open_namespaces.back());
        open_namespaces.pop_back();
      } else {
        const auto begin = self.pos;
        self.step();
        for (const auto& token : self.tokens.subspan(begin, self.pos - begin)) {
          if (token.text == "OX_COMPONENT")
            self.error(token.line, "OX_COMPONENT only works on a struct at namespace scope");
          else if (is_marker(token))
            self.error(token.line, std::format("{} only works inside an OX_COMPONENT struct", token.text));
        }
      }
    }
  }
};

auto parse(const std::string_view source) -> ParseResult {
  auto lexed = lex(source);
  if (!lexed.diagnostics.empty())
    return {.diagnostics = std::move(lexed.diagnostics)};

  auto parser = Parser{.tokens = lexed.tokens};
  parser.parse_file();

  return std::move(parser.result);
}
} // namespace ox::ecsgen
