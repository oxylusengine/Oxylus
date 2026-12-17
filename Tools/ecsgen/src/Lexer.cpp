#include "Lexer.hpp"

#include <algorithm>
#include <format>

namespace ox::ecsgen {
static auto is_digit(const c8 c) -> bool { return c >= '0' && c <= '9'; }

static auto is_identifier_char(const c8 c) -> bool {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || is_digit(c);
}

struct Lexer {
  std::string_view source = {};
  usize pos = 0;
  u32 line = 1;
  LexResult result = {};

  auto at(this const Lexer& self, const std::string_view text) -> bool {
    return self.source.substr(self.pos).starts_with(text);
  }

  auto at_end(this const Lexer& self) -> bool { return self.pos >= self.source.size(); }

  // the only way forward, so the line count can't miss a newline
  auto advance(this Lexer& self, const usize count) -> void {
    const auto skipped = self.source.substr(self.pos, count);
    self.line += static_cast<u32>(std::ranges::count(skipped, '\n'));
    self.pos += skipped.size();
  }

  // past the next `text`, or to the end of the file when there is none
  auto advance_past(this Lexer& self, const std::string_view text) -> bool {
    const auto found = self.source.find(text, self.pos);
    self.advance(found == std::string_view::npos ? self.source.size() : found + text.size() - self.pos);

    return found != std::string_view::npos;
  }

  auto error(this Lexer& self, const u32 line, std::string message) -> void {
    self.result.diagnostics.push_back({.line = line, .message = std::move(message)});
  }

  auto skip_block_comment(this Lexer& self) -> void {
    const auto line = self.line;
    self.advance(2);
    if (!self.advance_past("*/"))
      self.error(line, "unterminated block comment");
  }

  auto skip_directive(this Lexer& self) -> void {
    while (!self.at_end() && !self.at("\n")) {
      if (self.at("//")) {
        self.advance(std::min(self.source.find('\n', self.pos), self.source.size()) - self.pos);
      } else if (self.at("/*")) {
        self.skip_block_comment();
      } else if (self.at("\\\r\n")) {
        self.advance(3);
      } else if (self.at("\\\n")) {
        self.advance(2);
      } else {
        self.advance(1);
      }
    }
  }

  auto skip_quoted(this Lexer& self) -> void {
    const auto line = self.line;
    const auto quote = self.source.substr(self.pos, 1);
    self.advance(1);
    while (!self.at_end() && !self.at(quote) && !self.at("\n"))
      self.advance(self.at("\\") ? 2 : 1);

    if (!self.at(quote))
      self.error(line, "unterminated literal");

    self.advance(1);
  }

  auto skip_raw_string(this Lexer& self) -> void {
    const auto line = self.line;
    const auto open = self.source.find('(', self.pos);
    if (open == std::string_view::npos) {
      self.error(line, "unterminated raw string");
      self.advance(self.source.size());

      return;
    }

    const auto delimiter = self.source.substr(self.pos + 1, open - self.pos - 1);
    if (!self.advance_past(std::format("){}\"", delimiter)))
      self.error(line, "unterminated raw string");
  }

  // a digit separator or the sign of an exponent belongs to the number in front of it
  auto skip_number(this Lexer& self) -> void {
    while (!self.at_end()) {
      const auto c = self.source[self.pos];
      const auto previous = self.pos > 0 ? self.source[self.pos - 1] : '\0';
      const auto is_exponent_sign = (c == '+' || c == '-') && std::string_view("eEpP").contains(previous);
      if (!is_identifier_char(c) && c != '.' && c != '\'' && !is_exponent_sign)
        return;

      self.advance(1);
    }
  }

  auto run(this Lexer& self) -> void {
    auto is_line_start = true;
    while (!self.at_end()) {
      const auto c = self.source[self.pos];
      if (std::string_view(" \t\r\n\f\v").contains(c)) {
        is_line_start |= c == '\n';
        self.advance(1);
        continue;
      }

      if (self.at("//")) {
        self.advance_past("\n");
        is_line_start = true;
        continue;
      }

      if (self.at("/*")) {
        self.skip_block_comment();
        continue;
      }

      const auto begin = self.pos;
      const auto line = self.line;
      auto kind = TokenKind::Punct;
      if (c == '#' && is_line_start) {
        kind = TokenKind::Directive;
        self.skip_directive();
      } else if (
        is_digit(c) || (c == '.' && self.pos + 1 < self.source.size() && is_digit(self.source[self.pos + 1]))
      ) {
        kind = TokenKind::Literal;
        self.skip_number();
      } else if (c == '"' || c == '\'') {
        kind = TokenKind::Literal;
        self.skip_quoted();
      } else if (is_identifier_char(c)) {
        kind = TokenKind::Identifier;
        while (!self.at_end() && is_identifier_char(self.source[self.pos]))
          self.advance(1);

        // R, u8R, uR, UR and LR prefix a raw string
        if (self.at("\"") && self.source[self.pos - 1] == 'R') {
          kind = TokenKind::Literal;
          self.skip_raw_string();
        }
      } else {
        // `>>` stays two tokens, it closes two template argument lists far more often than it shifts
        self.advance(self.at("::") || self.at("->") ? 2 : 1);
      }

      is_line_start = false;
      self.result.tokens.push_back({.kind = kind, .text = self.source.substr(begin, self.pos - begin), .line = line});
    }

    self.result.tokens.push_back({.kind = TokenKind::End, .text = "end of file", .line = self.line});
  }

  auto match_brackets(this Lexer& self) -> void {
    auto& tokens = self.result.tokens;
    auto open = std::vector<usize>{};
    for (usize i = 0; i < tokens.size(); i++) {
      if (tokens[i].kind != TokenKind::Punct)
        continue;

      const auto text = tokens[i].text;
      if (text == "(" || text == "[" || text == "{") {
        open.push_back(i);
        continue;
      }

      if (text != ")" && text != "]" && text != "}")
        continue;

      const auto expected = text == ")" ? "(" : text == "]" ? "[" : "{";
      if (open.empty() || tokens[open.back()].text != expected) {
        self.error(tokens[i].line, std::format("'{}' closes nothing", text));

        return;
      }

      tokens[i].match = open.back();
      tokens[open.back()].match = i;
      open.pop_back();
    }

    if (!open.empty())
      self.error(tokens[open.back()].line, std::format("'{}' is never closed", tokens[open.back()].text));
  }
};

auto lex(const std::string_view source) -> LexResult {
  auto lexer = Lexer{.source = source};
  lexer.run();
  if (lexer.result.diagnostics.empty())
    lexer.match_brackets();

  return std::move(lexer.result);
}
} // namespace ox::ecsgen
