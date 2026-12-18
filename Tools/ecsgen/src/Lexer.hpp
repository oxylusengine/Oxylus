#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "Core/Types.hpp"

namespace ox::ecsgen {
// a whole preprocessor line is one `Directive` token, nothing in here expands macros
enum class TokenKind : u8 { Identifier, Literal, Punct, Directive, End };

struct Token {
  TokenKind kind = TokenKind::End;
  std::string_view text = {};
  u32 line = 0;
  // index of the bracket on the other side of a (), [] or {} pair
  usize match = 0;
};

struct Diagnostic {
  u32 line = 0;
  std::string message = {};
};

struct LexResult {
  // ends with an `End` token. Every bracket is matched unless there are diagnostics
  std::vector<Token> tokens = {};
  std::vector<Diagnostic> diagnostics = {};
};

// the tokens point into `source`
auto lex(std::string_view source) -> LexResult;
} // namespace ox::ecsgen
