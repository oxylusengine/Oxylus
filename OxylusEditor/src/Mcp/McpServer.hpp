#pragma once

#include <chrono>
#include <expected>
#include <memory>
#include <string>
#include <vector>

#include "Asset/AssetHandle.hpp"
#include "Core/Types.hpp"
#include "Mcp/McpTool.hpp"

namespace ox {
class McpHttp;
struct McpCallRequest;

class McpServer {
public:
  McpServer();
  ~McpServer();

  McpServer(const McpServer&) = delete;
  auto operator=(const McpServer&) -> McpServer& = delete;

  // filled by `add_tool` in McpArgs.hpp, immutable once the server has started
  std::vector<McpTool> tools = {};
  u16 bound_port = 0;
  bool is_running = false;
  std::string last_error = {};
  // what agents asked to keep loaded, let go in `stop`
  std::vector<AssetRef> held_assets = {};

  auto start(this McpServer& self, u16 port, std::string token) -> std::expected<u16, std::string>;
  auto stop(this McpServer& self) -> void;

  auto pump(this McpServer& self, Editor& editor) -> void;
  // a call is still running or held back for the agent cursor
  auto is_working(this const McpServer& self) -> bool;

  // called from the HTTP thread, blocks until the main thread has answered or the cap passes
  auto submit_and_wait(this McpServer& self, McpCallRequest request, std::chrono::milliseconds cap) -> std::string;

  struct State;

private:
  std::unique_ptr<McpHttp> http;
  std::unique_ptr<State> state;
};
} // namespace ox
