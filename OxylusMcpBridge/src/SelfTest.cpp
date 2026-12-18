#include "SelfTest.hpp"

#include <array>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <simdjson.h>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#ifdef OX_PLATFORM_WINDOWS
  #include <process.h>
#else
  #include <unistd.h>
#endif

namespace ox {
constexpr static std::string_view PROTOCOL_VERSION = "2025-06-18";
constexpr static std::string_view DISCOVER_VERSION = "2026-07-28";
constexpr static std::string_view SCENE_ERROR = "scene";
constexpr static std::string_view PROJECT_ERROR = "no project is open";
constexpr static std::string_view CSHARP_ERROR = "C# scripting is not compiled into this editor";

constexpr static std::array<std::string_view, 11> MUTATION_STEPS = {
  "entity_create",
  "entity_update",
  "entity_get after update",
  "editor_history undo",
  "entity_get after undo",
  "editor_history redo",
  "entity_get after redo",
  "entity_delete",
  "editor_history undo of delete",
  "entity_get after undo of delete",
  "entity_delete cleanup",
};

struct ToolInfo {
  std::string name = {};
  bool is_read_only = false;
  bool has_required = false;
  bool has_timeout = false;
};

struct ToolResult {
  // the call came back as a normal JSON-RPC result
  bool is_ok = false;
  // the tool itself reported an error
  bool is_error = false;
  std::string text = {};
  std::string reason = {};
};

static auto current_process_id() -> i32 {
#ifdef OX_PLATFORM_WINDOWS
  return static_cast<i32>(_getpid());
#else
  return static_cast<i32>(getpid());
#endif
}

static auto read_tool_info(simdjson::dom::element tool) -> option<ToolInfo> {
  std::string_view name;
  simdjson::dom::object schema;
  if (tool["name"].get(name) || tool["inputSchema"].get(schema)) {
    return nullopt;
  }

  ToolInfo info = {.name = std::string(name)};
  bool is_read_only = false;
  if (!tool["annotations"]["readOnlyHint"].get(is_read_only)) {
    info.is_read_only = is_read_only;
  }

  simdjson::dom::array required;
  info.has_required = !schema["required"].get(required) && required.size() > 0;
  info.has_timeout = schema["properties"]["timeout_ms"].error() == simdjson::SUCCESS;

  return info;
}

// the ref after "created #id " in an entity_create answer
static auto read_created_ref(std::string_view text) -> option<std::string> {
  const auto hash = text.find('#');
  const auto path_start = hash == std::string_view::npos ? std::string_view::npos : text.find(' ', hash);
  if (path_start == std::string_view::npos) {
    return nullopt;
  }

  const auto ref = text.substr(path_start + 1);

  return std::string(ref.substr(0, ref.find_first_of("\r\n")));
}

// a position is an {x,y,z} object, a plain array is accepted too
static auto read_position(std::string_view text) -> option<std::array<f64, 3>> {
  simdjson::dom::parser parser;
  simdjson::dom::element root;
  if (parser.parse(text.data(), text.size()).get(root)) {
    return nullopt;
  }

  constexpr std::array<std::string_view, 3> object_axes = {"x", "y", "z"};
  constexpr std::array<std::string_view, 3> array_axes = {"0", "1", "2"};
  const auto base = std::string_view("/entities/0/components/TransformComponent/position/");

  std::array<f64, 3> position = {};
  for (usize i = 0; i < position.size(); i++) {
    const auto is_missing = root.at_pointer(std::string(base) + std::string(object_axes[i])).get(position[i]) &&
                            root.at_pointer(std::string(base) + std::string(array_axes[i])).get(position[i]);
    if (is_missing) {
      return nullopt;
    }
  }

  return position;
}

struct SelfTest {
  Endpoint endpoint = {};
  Options options = {};
  i32 next_id = 1;
  i32 pass_count = 0;
  i32 fail_count = 0;
  bool has_project = false;
  bool is_scene_open = false;
  bool is_scene_playing = false;

  auto pass(this SelfTest& self, std::string_view name) -> void {
    self.pass_count += 1;
    std::cout << "PASS " << name << std::endl;
  }

  auto fail(this SelfTest& self, std::string_view name, std::string_view reason) -> void {
    self.fail_count += 1;
    std::cout << "FAIL " << name << ": " << reason << std::endl;
  }

  auto skip(this const SelfTest& self, std::string_view name, std::string_view reason) -> void {
    std::cout << "SKIP " << name << ": " << reason << std::endl;
  }

  auto check(this SelfTest& self, std::string_view name, bool is_ok, std::string_view reason) -> bool {
    if (is_ok) {
      self.pass(name);
    } else {
      self.fail(name, reason);
    }

    return is_ok;
  }

  auto rpc(this SelfTest& self, std::string_view method, std::string_view params, std::span<const Header> headers = {})
    -> Reply {
    const auto body = R"({"jsonrpc":"2.0","id":)" + std::to_string(self.next_id++) + R"(,"method":)" +
                      json_quote(method) + R"(,"params":)" + std::string(params) + "}";

    return post_with_retry(self.endpoint, self.options, body);
  }

  auto call_tool(this SelfTest& self, std::string_view name, std::string_view arguments) -> ToolResult {
    const auto params = R"({"name":)" + json_quote(name) + R"(,"arguments":)" + std::string(arguments) + "}";
    const auto reply = self.rpc("tools/call", params);
    if (!reply.is_connected) {
      return ToolResult{.reason = "no answer from the editor at " + self.endpoint.url + " (" + reply.error + ")"};
    }

    simdjson::dom::parser parser;
    simdjson::dom::element root;
    if (parser.parse(reply.body.data(), reply.body.size()).get(root)) {
      return ToolResult{.reason = "HTTP " + std::to_string(reply.status) + ", the body is not JSON"};
    }

    simdjson::dom::element error;
    if (!root["error"].get(error)) {
      std::string_view message;
      std::ignore = error["message"].get(message);

      return ToolResult{.reason = "json-rpc error: " + std::string(message)};
    }

    ToolResult result = {.is_ok = true};
    std::string_view text;
    if (!root["result"]["content"].at(0)["text"].get(text)) {
      result.text = std::string(text);
    }

    bool is_error = false;
    if (!root["result"]["isError"].get(is_error)) {
      result.is_error = is_error;
    }

    return result;
  }

  // is_ok on the result means the tool succeeded
  auto call_ok(this SelfTest& self, std::string_view step, std::string_view name, std::string_view arguments)
    -> ToolResult {
    auto result = self.call_tool(name, arguments);
    const auto is_succeeded = result.is_ok && !result.is_error;
    self.check(step, is_succeeded, result.is_ok ? result.text : result.reason);
    result.is_ok = is_succeeded;

    return result;
  }

  auto is_environment_error(this const SelfTest& self, std::string_view text) -> bool {
    return (!self.has_project && text.contains(PROJECT_ERROR)) || (!self.is_scene_open && text.contains(SCENE_ERROR)) ||
           text.contains(CSHARP_ERROR);
  }

  auto check_position(this SelfTest& self, std::string_view step, const std::string& ref, std::array<f64, 3> wanted)
    -> void {
    const auto result = self.call_tool(
      "entity_get",
      R"({"entities":[)" + json_quote(ref) + R"(],"components":["TransformComponent"]})"
    );
    const auto position = result.is_ok && !result.is_error ? read_position(result.text) : nullopt;
    if (!position.has_value()) {
      self.fail(step, "could not read TransformComponent.position of " + ref);
      return;
    }

    const auto is_match = std::abs((*position)[0] - wanted[0]) < 1e-4 && std::abs((*position)[1] - wanted[1]) < 1e-4 &&
                          std::abs((*position)[2] - wanted[2]) < 1e-4;
    c8 got[96];
    std::snprintf(got, sizeof(got), "position is [%g, %g, %g]", (*position)[0], (*position)[1], (*position)[2]);
    self.check(step, is_match, got);
  }

  auto is_initialize_reply(this const SelfTest& self, const Reply& reply) -> bool {
    simdjson::dom::parser parser;
    simdjson::dom::element root;
    std::string_view negotiated;
    if (parser.parse(reply.body.data(), reply.body.size()).get(root)) {
      return false;
    }

    return !root["result"]["protocolVersion"].get(negotiated) && negotiated == PROTOCOL_VERSION &&
           root["result"]["serverInfo"]["name"].error() == simdjson::SUCCESS;
  }

  auto run_protocol(this SelfTest& self) -> bool {
    const auto params = R"({"protocolVersion":")" + std::string(PROTOCOL_VERSION) +
                        R"(","capabilities":{},"clientInfo":{"name":"oxmcp-selftest","version":")" +
                        std::string(BRIDGE_VERSION) + R"("}})";
    const auto initialize = self.rpc("initialize", params);
    if (!initialize.is_connected) {
      self.fail("initialize", "no answer from the editor at " + self.endpoint.url + " (" + initialize.error + ")");
      return false;
    }

    const auto is_initialized = self.is_initialize_reply(initialize);
    const auto reason = "HTTP " + std::to_string(initialize.status) + ": " + initialize.body.substr(0, 200);
    if (!self.check("initialize", is_initialized, reason)) {
      return false;
    }

    const auto initialized = post_with_retry(
      self.endpoint,
      self.options,
      R"({"jsonrpc":"2.0","method":"notifications/initialized"})"
    );
    self.check("notifications/initialized", initialized.is_connected && initialized.status == 202, "expected HTTP 202");

    return true;
  }

  auto run_tools_list(this SelfTest& self, std::vector<ToolInfo>& tools) -> void {
    const auto reply = self.rpc("tools/list", "{}");
    simdjson::dom::parser parser;
    simdjson::dom::element root;
    simdjson::dom::array list;
    if (
      !reply.is_connected || parser.parse(reply.body.data(), reply.body.size()).get(root) ||
      root["result"]["tools"].get(list)
    ) {
      self.fail("tools/list", "no tools array in the reply");
      return;
    }

    std::string problem;
    for (const auto tool : list) {
      auto info = read_tool_info(tool);
      if (!info.has_value()) {
        problem = "a tool is missing name or inputSchema";
        continue;
      }

      tools.push_back(std::move(*info));
    }

    if (tools.empty()) {
      problem = "the tool list is empty";
    }

    self.check("tools/list", problem.empty(), problem);
  }

  auto run_discover(this SelfTest& self) -> void {
    const std::array<Header, 1> headers = {
      Header{.name = "MCP-Protocol-Version", .value = std::string(DISCOVER_VERSION)}
    };
    const auto params = R"({"_meta":{"io.modelcontextprotocol/protocolVersion":")" + std::string(DISCOVER_VERSION) +
                        R"(","io.modelcontextprotocol/clientCapabilities":{}}})";
    const auto reply = self.rpc("server/discover", params, headers);

    simdjson::dom::parser parser;
    simdjson::dom::element root;
    simdjson::dom::array versions;
    const auto is_ok = reply.is_connected && !parser.parse(reply.body.data(), reply.body.size()).get(root) &&
                       !root["result"]["supportedVersions"].get(versions) && versions.size() > 0;
    self.check("server/discover", is_ok, "no supportedVersions in the reply, HTTP " + std::to_string(reply.status));
  }

  auto run_read_only_tools(this SelfTest& self, std::span<const ToolInfo> tools) -> void {
    for (const auto& tool : tools) {
      if (!tool.is_read_only || tool.has_required || tool.name == "editor_state") {
        continue;
      }

      const auto step = "tool " + tool.name;
      const auto result = self.call_tool(tool.name, tool.has_timeout ? R"({"timeout_ms":1000})" : "{}");
      if (!result.is_ok) {
        self.fail(step, result.reason);
      } else if (result.is_error && self.is_environment_error(result.text)) {
        self.skip(step, result.text.substr(0, 100));
      } else if (result.is_error) {
        self.fail(step, result.text.substr(0, 300));
      } else {
        self.pass(step);
      }
    }
  }

  // a bad argument must come back as a tool error, not as a JSON-RPC error
  auto run_bad_argument(this SelfTest& self) -> void {
    const auto result = self.call_tool("entity_tree", R"({"nope":1})");
    if (!result.is_ok) {
      self.fail("bad argument is a tool error", result.reason);
      return;
    }

    self.check("bad argument is a tool error", result.is_error, "entity_tree accepted an unknown argument");
  }

  auto run_state(this SelfTest& self) -> void {
    const auto state = self.call_tool("editor_state", "{}");
    if (!state.is_ok || state.is_error) {
      self.fail("editor_state", state.is_ok ? state.text : state.reason);
      return;
    }

    simdjson::dom::parser parser;
    simdjson::dom::element root;
    simdjson::dom::array scenes;
    if (parser.parse(state.text.data(), state.text.size()).get(root) || root["scenes"].get(scenes)) {
      self.fail("editor_state", "not JSON with a scenes array: " + state.text.substr(0, 200));
      return;
    }

    simdjson::dom::element project;
    self.has_project = !root["project"].get(project) && !project.is_null();
    for (const auto scene : scenes) {
      bool is_active = false;
      std::string_view scene_state;
      if (scene["active"].get(is_active) || !is_active) {
        continue;
      }

      self.is_scene_open = true;
      self.is_scene_playing = !scene["state"].get(scene_state) && scene_state == "Play";
    }

    self.pass("editor_state");
  }

  auto skip_mutations(this const SelfTest& self, std::string_view reason) -> void {
    for (const auto step : MUTATION_STEPS) {
      self.skip(step, reason);
    }
  }

  // changes the position, then undoes and redoes it
  auto run_update_history(this SelfTest& self, const std::string& ref) -> void {
    const auto update = self.call_ok(
      "entity_update",
      "entity_update",
      R"({"entities":[{"entity":)" + json_quote(ref) + R"(,"set":{"TransformComponent":{"position":[1,2,3]}}}]})"
    );
    if (!update.is_ok) {
      return;
    }

    self.check_position("entity_get after update", ref, {1.0, 2.0, 3.0});
    if (self.call_ok("editor_history undo", "editor_history", R"({"action":"undo"})").is_ok) {
      self.check_position("entity_get after undo", ref, {0.0, 0.0, 0.0});
    }

    if (self.call_ok("editor_history redo", "editor_history", R"({"action":"redo"})").is_ok) {
      self.check_position("entity_get after redo", ref, {1.0, 2.0, 3.0});
    }
  }

  // deletes the entity and undoes it, true when the entity is gone at the end
  auto run_delete_history(this SelfTest& self, const std::string& ref) -> bool {
    const auto entities = R"({"entities":[)" + json_quote(ref) + "]}";
    if (!self.call_ok("entity_delete", "entity_delete", entities).is_ok) {
      return false;
    }

    if (!self.call_ok("editor_history undo of delete", "editor_history", R"({"action":"undo"})").is_ok) {
      return true;
    }

    self.check_position("entity_get after undo of delete", ref, {1.0, 2.0, 3.0});

    return false;
  }

  auto run_mutations(this SelfTest& self) -> void {
    if (!self.is_scene_open) {
      self.skip_mutations("no scene is open");
      return;
    }

    if (self.is_scene_playing) {
      self.skip_mutations("the scene is playing, edits there are not undoable");
      return;
    }

    const auto name = "mcp_selftest_" + std::to_string(current_process_id());
    const auto created = self.call_ok(
      "entity_create",
      "entity_create",
      R"({"entities":[{"name":)" + json_quote(name) + "}]}"
    );
    if (!created.is_ok) {
      return;
    }

    const auto ref = read_created_ref(created.text);
    if (!ref.has_value()) {
      self.fail("entity_create", "could not read the created entity from: " + created.text.substr(0, 200));
      return;
    }

    self.run_update_history(*ref);
    const auto is_deleted = self.run_delete_history(*ref);
    if (is_deleted) {
      self.skip("entity_delete cleanup", "already deleted");
    } else {
      self.call_ok("entity_delete cleanup", "entity_delete", R"({"entities":[)" + json_quote(*ref) + "]}");
    }

    std::cout << "note: the undo history now has the selftest steps" << std::endl;
  }

  auto run(this SelfTest& self) -> i32 {
    if (!self.run_protocol()) {
      return 1;
    }

    std::vector<ToolInfo> tools;
    self.run_tools_list(tools);
    self.run_discover();
    self.run_state();
    self.run_read_only_tools(tools);
    self.run_bad_argument();
    self.run_mutations();

    std::cout << self.pass_count << " passed, " << self.fail_count << " failed" << std::endl;

    return self.fail_count == 0 ? 0 : 1;
  }
};

auto run_selftest(const Endpoint& endpoint, const Options& options) -> i32 {
  SelfTest test = {.endpoint = endpoint, .options = options};

  return test.run();
}
} // namespace ox
