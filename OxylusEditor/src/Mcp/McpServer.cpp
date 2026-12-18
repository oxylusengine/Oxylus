#include "Mcp/McpServer.hpp"

#include <algorithm>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <mutex>
#include <tracy/Tracy.hpp>
#include <utility>

#include "Core/App.hpp"
#include "Core/Version.hpp"
#include "Editor.hpp"
#include "Mcp/McpHttp.hpp"
#include "Mcp/McpProtocol.hpp"
#include "OS/OS.hpp"
#include "Utils/JsonWriter.hpp"
#include "Utils/StringUtils.hpp"

namespace ox {
constexpr static std::string_view STOPPING = "the editor MCP server is stopping";
constexpr static std::string_view DISCOVERY_FILE = ".oxeditor/mcp.json";

struct McpPendingCall {
  McpCallRequest request = {};
  std::promise<std::string> promise = {};
  std::chrono::steady_clock::time_point started = {};
  ToolPoll poll = {};
  bool is_aimed = false;

  auto answer(this McpPendingCall& self, const ToolAnswer& result) -> void {
    self.promise.set_value(mcp_tool_response(self.request, result));
  }
};

struct ServerSettings {
  bool is_enabled = false;
  i32 port = 0;
  std::string token = {};

  auto operator==(const ServerSettings&) const -> bool = default;
};

// `mcp.json` in the open project, which tells oxmcp and scripts where the server listens
struct DiscoveryFile {
  std::filesystem::path path = {};
  u16 port = 0;

  auto sync(this DiscoveryFile& self, std::filesystem::path wanted, u16 wanted_port, bool is_token_required) -> void;
  auto remove(this DiscoveryFile& self) -> void;
};

struct McpServer::State {
  // guards the two members the http thread shares, everything else is the main thread's
  std::mutex mutex = {};
  std::vector<McpPendingCall> queue = {};
  bool is_accepting = false;

  // accepted but not started, in order
  std::deque<McpPendingCall> waiting = {};
  std::vector<McpPendingCall> pending = {};
  option<ServerSettings> applied = nullopt;
  DiscoveryFile discovery = {};
};

static auto port_override() -> option<u16> {
  const auto* app = App::get();
  if (app == nullptr) {
    return nullopt;
  }

  const auto& args = app->get_command_line_args();
  const auto index = args.get_index("--mcp-port");
  if (!index.has_value()) {
    return nullopt;
  }

  const auto value = args.get(index.value() + 1);
  if (!value.has_value()) {
    return nullopt;
  }

  const auto parsed = StringUtils::parse_integer<u16>(value->arg_str);
  if (!parsed.has_value() || parsed.value() == 0) {
    return nullopt;
  }

  return parsed;
}

auto DiscoveryFile::remove(this DiscoveryFile& self) -> void {
  if (!self.path.empty()) {
    auto error = std::error_code();
    std::filesystem::remove(self.path, error);
  }

  self = {};
}

auto DiscoveryFile::sync(
  this DiscoveryFile& self, std::filesystem::path wanted, const u16 wanted_port, const bool is_token_required
) -> void {
  if (wanted == self.path && wanted_port == self.port) {
    return;
  }

  self.remove();
  if (wanted.empty()) {
    return;
  }

  auto error = std::error_code();
  std::filesystem::create_directories(wanted.parent_path(), error);

  auto writer = JsonWriter{};
  writer.begin_obj();
  writer["url"] = fmt::format("http://127.0.0.1:{}/mcp", wanted_port);
  writer["port"] = wanted_port;
  writer["pid"] = os::process_id();
  writer["token_required"] = is_token_required;
  writer["editor_version"] = engine_build_info().full_version;
  writer.end_obj();

  auto file = std::ofstream(wanted, std::ios::binary | std::ios::trunc);
  file << writer.stream.str() << '\n';

  self.path = std::move(wanted);
  self.port = wanted_port;
}

McpServer::McpServer() : state(std::make_unique<State>()) {}

McpServer::~McpServer() { stop(); }

auto McpServer::start(this McpServer& self, u16 port, std::string token) -> std::expected<u16, std::string> {
  ZoneScoped;

  if (self.is_running) {
    self.stop();
  }

  {
    std::unique_lock lock(self.state->mutex);
    self.state->is_accepting = true;
  }

  self.http = std::make_unique<McpHttp>();

  const auto started = self.http->start(self, port, std::move(token), engine_build_info().version);
  if (!started) {
    std::unique_lock lock(self.state->mutex);
    self.state->is_accepting = false;
    self.http.reset();
    return std::unexpected(started.error());
  }

  self.bound_port = started.value();
  self.is_running = true;
  self.last_error.clear();
  return started.value();
}

auto McpServer::stop(this McpServer& self) -> void {
  ZoneScoped;

  self.held_assets.clear();
  if (!self.http && !self.is_running) {
    return;
  }

  auto unanswered = std::exchange(self.state->pending, {});
  std::ranges::move(self.state->waiting, std::back_inserter(unanswered));
  self.state->waiting.clear();
  {
    std::unique_lock lock(self.state->mutex);
    self.state->is_accepting = false;
    std::ranges::move(self.state->queue, std::back_inserter(unanswered));
    self.state->queue.clear();
  }

  for (auto& call : unanswered) {
    call.answer(std::unexpected(std::string(STOPPING)));
  }

  if (self.http) {
    self.http->stop();
    self.http.reset();
  }

  self.state->discovery.remove();

  self.is_running = false;
  self.bound_port = 0;
}

auto McpServer::submit_and_wait(this McpServer& self, McpCallRequest request, std::chrono::milliseconds cap)
  -> std::string {
  ZoneScoped;

  auto call = McpPendingCall{.request = request};
  auto future = call.promise.get_future();

  {
    std::unique_lock lock(self.state->mutex);
    if (!self.state->is_accepting) {
      return mcp_tool_response(request, std::unexpected(std::string(STOPPING)));
    }

    self.state->queue.emplace_back(std::move(call));
  }

  if (future.wait_for(cap) == std::future_status::timeout) {
    return mcp_tool_response(
      request,
      std::unexpected(std::string("the editor did not answer, it may be busy or frozen"))
    );
  }

  return future.get();
}

static auto apply_settings(McpServer& server, McpServer::State& state, const EditorCVar& cvars) -> void {
  auto wanted = ServerSettings{
    .is_enabled = cvars.cvar_mcp_enabled.as_bool(),
    .port = cvars.cvar_mcp_port.get(),
    .token = cvars.cvar_mcp_token.get(),
  };
  if (state.applied == wanted) {
    return;
  }

  const auto is_first = !state.applied.has_value();
  state.applied = wanted;

  server.stop();
  server.last_error.clear();
  if (!wanted.is_enabled) {
    return;
  }

  const auto configured_port = static_cast<u16>(std::clamp(wanted.port, 1, 65535));
  const auto port = is_first ? port_override().value_or(configured_port) : configured_port;
  const auto started = server.start(port, std::move(wanted.token));
  if (!started) {
    server.last_error = started.error();
    OX_LOG_ERROR("MCP server failed to start: {}", started.error());
    return;
  }

  OX_LOG_INFO("MCP server listening on http://127.0.0.1:{}/mcp", started.value());
}

// true once the call was answered
static auto poll_call(const McpServer& server, McpPendingCall& call) -> bool {
  if (const auto result = call.poll(); result.has_value()) {
    call.answer(*result);
    return true;
  }

  const auto timeout = std::chrono::milliseconds(server.tools[call.request.tool_index].info.timeout_ms);
  if (std::chrono::steady_clock::now() - call.started < timeout) {
    return false;
  }

  call.answer(std::unexpected(fmt::format("timed out after {} ms, the work is still running", timeout.count())));

  return true;
}

auto McpServer::is_working(this const McpServer& self) -> bool {
  return !self.state->waiting.empty() || !self.state->pending.empty();
}

// false while an edit has to wait for the cursor to get where it will happen
static auto move_cursor(Editor& editor, const McpTool& tool, McpPendingCall& call, const usize backlog) -> bool {
  if (!editor.editor_cvar.cvar_mcp_cursor.as_bool()) {
    return true;
  }

  auto& cursor = editor.agent_cursor;
  if (!call.is_aimed) {
    call.is_aimed = true;
    cursor.aim(tool.info.title, tool.aim(editor, call.request.arguments), backlog);
  }

  if (tool.info.is_read_only) {
    return true;
  }

  if (!cursor.has_arrived()) {
    return false;
  }

  cursor.click();

  return true;
}

auto McpServer::pump(this McpServer& self, Editor& editor) -> void {
  ZoneScoped;

  apply_settings(self, *self.state, editor.editor_cvar);
  if (!self.is_running) {
    return;
  }

  std::erase_if(self.state->pending, [&self](McpPendingCall& call) { return poll_call(self, call); });

  auto& waiting = self.state->waiting;
  {
    std::unique_lock lock(self.state->mutex);
    std::ranges::move(self.state->queue, std::back_inserter(waiting));
    self.state->queue.clear();
  }

  while (!waiting.empty()) {
    const auto& tool = self.tools[waiting.front().request.tool_index];
    if (!move_cursor(editor, tool, waiting.front(), waiting.size() - 1)) {
      break;
    }

    auto call = std::move(waiting.front());
    waiting.pop_front();

    auto result = tool.call(editor, call.request.arguments);
    if (!result) {
      call.answer(std::unexpected(std::move(result.error())));
      continue;
    }

    if (!result->poll) {
      call.answer(std::move(*result));
      continue;
    }

    call.poll = std::move(result->poll);
    call.started = std::chrono::steady_clock::now();
    self.state->pending.push_back(std::move(call));
  }

  const auto& project_dir = editor.active_project->get_project_directory();
  self.state->discovery.sync(
    project_dir.empty() ? std::filesystem::path() : project_dir / DISCOVERY_FILE,
    self.bound_port,
    !self.state->applied->token.empty()
  );
}
} // namespace ox
