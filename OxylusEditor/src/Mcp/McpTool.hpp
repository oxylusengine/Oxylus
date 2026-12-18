#pragma once

#include <expected>
#include <functional>
#include <string>
#include <string_view>

#include "Core/Option.hpp"
#include "Core/Types.hpp"
#include "Mcp/AgentCursor.hpp"

namespace ox {
class Editor;

struct McpContent {
  std::string text = {};
  std::string image_png = {};

  McpContent() = default;
  McpContent(std::string text_) : text(std::move(text_)) {}
  McpContent(std::string text_, std::string image_png_) : text(std::move(text_)), image_png(std::move(image_png_)) {}
};

// the error is shown to the agent as a failed tool call
using ToolAnswer = std::expected<McpContent, std::string>;

// asked once a frame until it has an answer, for work that outlasts the call
using ToolPoll = std::function<option<ToolAnswer>()>;

struct McpResult : McpContent {
  using McpContent::McpContent;

  ToolPoll poll = {};

  static auto pending(ToolPoll poll) -> McpResult {
    auto result = McpResult();
    result.poll = std::move(poll);
    return result;
  }
};

using ToolResult = std::expected<McpResult, std::string>;

struct McpToolInfo {
  std::string name = {};
  std::string title = {};
  std::string description = {};
  bool is_read_only = false;
  bool is_destructive = false;
  bool is_idempotent = false;
  u32 timeout_ms = 30000;
};

// made by `add_tool` in McpArgs.hpp, which derives the schema and the parsing from the handler's argument struct
struct McpTool {
  McpToolInfo info = {};
  std::string input_schema = {};
  std::function<ToolResult(Editor&, std::string_view arguments)> call = {};
  // where the call is going to act, for the agent cursor. Nowhere when the arguments don't parse
  std::function<AgentAim(Editor&, std::string_view arguments)> aim = {};
};
} // namespace ox
