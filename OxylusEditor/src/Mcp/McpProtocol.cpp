#include "Mcp/McpProtocol.hpp"

#include <algorithm>
#include <array>
#include <fmt/format.h>
#include <simdjson.h>
#include <simdutf.h>
#include <tracy/Tracy.hpp>

#include "Utils/JsonWriter.hpp"
#include "Utils/StringUtils.hpp"

namespace ox {
constexpr static std::string_view MODERN_VERSION = "2026-07-28";
constexpr static std::array<std::string_view, 4> LEGACY_VERSIONS = {
  "2024-11-05",
  "2025-03-26",
  "2025-06-18",
  "2025-11-25",
};
constexpr static std::string_view META_VERSION_KEY = "io.modelcontextprotocol/protocolVersion";
constexpr static std::string_view META_CAPABILITIES_KEY = "io.modelcontextprotocol/clientCapabilities";
constexpr static std::string_view META_SERVER_INFO_KEY = "io.modelcontextprotocol/serverInfo";
constexpr static std::string_view SERVER_NAME = "oxylus-editor";
constexpr static std::string_view SERVER_TITLE = "Oxylus Editor";
constexpr static std::string_view
  INSTRUCTIONS = "Controls a running Oxylus Editor.\n"
                 "Call editor_state first to orient: project, open scenes, selection, panels, jobs.\n"
                 "Address entities by path like \"Level/Props/Crate\" or by id like \"#1234\".\n"
                 "Use the file_* tools to move and rename project files so sidecars and asset links follow.\n"
                 "Read editor_guide before a multi-step job.\n"
                 "Every scene edit is undoable from the editor.";

constexpr static i32 ERR_PARSE = -32700;
constexpr static i32 ERR_INVALID_REQUEST = -32600;
constexpr static i32 ERR_METHOD_NOT_FOUND = -32601;
constexpr static i32 ERR_INVALID_PARAMS = -32602;
constexpr static i32 ERR_HEADER_MISMATCH = -32020;
constexpr static i32 ERR_UNSUPPORTED_VERSION = -32022;

struct Request {
  // as json text, "null" for a notification
  std::string id = "null";
  std::string_view method = {};
  option<simdjson::dom::object> params = nullopt;
  // speaks the stateless protocol, which repeats its version in every request
  bool is_modern = false;
};

static auto is_legacy_version(std::string_view version) -> bool {
  return std::ranges::contains(LEGACY_VERSIONS, version);
}

static auto begin_response(JsonWriter& writer, std::string_view id) -> void {
  writer.is_pretty = false;
  writer.begin_obj();
  writer.key("jsonrpc");
  writer.str("2.0");
  writer.key("id");
  writer.raw(id);
}

static auto error_reply(
  u32 status, std::string_view id, i32 code, std::string_view message, std::string_view data_json = {}
) -> McpReply {
  JsonWriter writer;
  begin_response(writer, id);
  writer.key("error");
  writer.begin_obj();
  writer["code"] = code;
  writer.key("message");
  writer.str(message);
  if (!data_json.empty()) {
    writer.key("data");
    writer.raw(data_json);
  }
  writer.end_obj();
  writer.end_obj();

  return McpReply{.status = status, .body = writer.stream.str()};
}

template <typename Fn>
static auto result_reply(std::string_view id, bool is_modern, Fn&& write_fields) -> McpReply {
  JsonWriter writer;
  begin_response(writer, id);
  writer.key("result");
  writer.begin_obj();
  if (is_modern) {
    writer.key("resultType");
    writer.str("complete");
  }
  write_fields(writer);
  writer.end_obj();
  writer.end_obj();

  return McpReply{.status = 200, .body = writer.stream.str()};
}

static auto id_to_json(simdjson::dom::element id) -> option<std::string> {
  switch (id.type()) {
    case simdjson::dom::element_type::INT64: {
      i64 value = 0;
      std::ignore = id.get(value);
      return std::to_string(value);
    }
    case simdjson::dom::element_type::UINT64: {
      u64 value = 0;
      std::ignore = id.get(value);
      return std::to_string(value);
    }
    case simdjson::dom::element_type::DOUBLE: {
      f64 value = 0.0;
      std::ignore = id.get(value);
      return fmt::format("{}", value);
    }
    case simdjson::dom::element_type::STRING: {
      std::string_view value;
      std::ignore = id.get(value);
      return "\"" + StringUtils::escape_str(value) + "\"";
    }
    case simdjson::dom::element_type::NULL_VALUE: return std::string("null");
    default                                     : return nullopt;
  }
}

static auto write_tool(JsonWriter& writer, const McpTool& tool) -> void {
  const auto& info = tool.info;
  writer.begin_obj();
  writer["name"] = info.name;
  writer["title"] = info.title;
  writer["description"] = info.description;
  writer.key("inputSchema");
  writer.raw(tool.input_schema);
  writer.key("annotations");
  writer.begin_obj();
  writer["readOnlyHint"] = info.is_read_only;
  writer["destructiveHint"] = info.is_destructive;
  writer["idempotentHint"] = info.is_idempotent;
  writer["openWorldHint"] = false;
  writer.end_obj();
  writer.end_obj();
}

static auto write_cache_hints(JsonWriter& writer) -> void {
  writer["ttlMs"] = 60000;
  writer["cacheScope"] = "private";
}

static auto unsupported_version(const std::string_view id, const std::string_view requested, const bool is_modern)
  -> McpReply {
  auto data = JsonWriter::compact();
  data.begin_obj();
  data.key("supported");
  data.begin_array();
  if (!is_modern) {
    for (const auto version : LEGACY_VERSIONS) {
      data.str(version);
    }
  }

  data.str(MODERN_VERSION);
  data.end_array();
  data["requested"] = requested;
  data.end_obj();

  return error_reply(400, id, ERR_UNSUPPORTED_VERSION, "unsupported protocol version", data.stream.str());
}

// the request, or the reply that ends it here: an error, or the bare 202 for what expects no answer
static auto read_request(const simdjson::dom::element root) -> std::expected<Request, McpReply> {
  if (root.is_array()) {
    return std::unexpected(error_reply(400, "null", ERR_INVALID_REQUEST, "batching is not supported"));
  }

  auto object = simdjson::dom::object();
  if (root.get(object)) {
    return std::unexpected(error_reply(400, "null", ERR_INVALID_REQUEST, "request must be an object"));
  }

  auto request = Request{};
  auto id = simdjson::dom::element();
  const auto has_id = !object.at_key("id").get(id);
  if (has_id) {
    auto text = id_to_json(id);
    if (!text.has_value()) {
      return std::unexpected(error_reply(400, "null", ERR_INVALID_REQUEST, "id must be a string, number or null"));
    }

    request.id = std::move(*text);
  }

  auto method = simdjson::dom::element();
  if (object.at_key("method").get(method)) {
    // the client answering a request, which this server never makes
    const auto is_response = !object.at_key("result").error() || !object.at_key("error").error();
    return std::unexpected(
      is_response ? McpReply{.status = 202} : error_reply(400, request.id, ERR_INVALID_REQUEST, "missing method")
    );
  }

  if (method.get(request.method)) {
    return std::unexpected(error_reply(400, request.id, ERR_INVALID_REQUEST, "method must be a string"));
  }

  if (!has_id) {
    return std::unexpected(McpReply{.status = 202});
  }

  auto params = simdjson::dom::element();
  if (!object.at_key("params").get(params) && !params.is_null()) {
    auto params_object = simdjson::dom::object();
    if (params.get(params_object)) {
      return std::unexpected(error_reply(400, request.id, ERR_INVALID_PARAMS, "params must be an object"));
    }

    request.params = params_object;
  }

  return request;
}

// sets `is_modern`, and is the error reply when the client speaks neither protocol
static auto check_version(Request& request, const option<std::string_view> version_header) -> option<McpReply> {
  auto meta = simdjson::dom::object();
  auto version = simdjson::dom::element();
  request.is_modern = request.method != "initialize" && request.params.has_value() &&
                      !request.params->at_key("_meta").get(meta) && !meta.at_key(META_VERSION_KEY).get(version);

  if (!request.is_modern) {
    const auto is_known = !version_header.has_value() || is_legacy_version(*version_header) ||
                          *version_header == MODERN_VERSION;
    return is_known ? option<McpReply>() : unsupported_version(request.id, *version_header, false);
  }

  if (meta.at_key(META_CAPABILITIES_KEY).error()) {
    return error_reply(400, request.id, ERR_INVALID_PARAMS, "missing _meta clientCapabilities");
  }

  auto version_text = std::string_view();
  std::ignore = version.get(version_text);
  if (version_text != MODERN_VERSION) {
    return unsupported_version(request.id, version_text, true);
  }

  if (version_header.has_value() && *version_header != version_text) {
    return error_reply(400, request.id, ERR_HEADER_MISMATCH, "MCP-Protocol-Version header does not match _meta");
  }

  return nullopt;
}

static auto handle_initialize(const Request& request, const std::string_view server_version) -> McpReply {
  auto client_version = std::string_view();
  const auto is_supported = request.params.has_value() &&
                            !request.params->at_key("protocolVersion").get(client_version) &&
                            is_legacy_version(client_version);

  return result_reply(request.id, false, [&](JsonWriter& writer) {
    writer["protocolVersion"] = is_supported ? client_version : LEGACY_VERSIONS.back();
    writer.key("capabilities");
    writer.raw(R"({"tools":{"listChanged":false}})");
    writer.key("serverInfo");
    writer.begin_obj();
    writer["name"] = SERVER_NAME;
    writer["title"] = SERVER_TITLE;
    writer["version"] = server_version;
    writer.end_obj();
    writer["instructions"] = INSTRUCTIONS;
  });
}

static auto handle_discover(const Request& request, const std::string_view server_version) -> McpReply {
  return result_reply(request.id, true, [&](JsonWriter& writer) {
    writer.key("supportedVersions");
    writer.begin_array();
    writer.str(MODERN_VERSION);
    writer.end_array();
    writer.key("capabilities");
    writer.raw(R"({"tools":{}})");
    writer["instructions"] = INSTRUCTIONS;
    write_cache_hints(writer);
    writer.key("_meta");
    writer.begin_obj();
    writer.key(META_SERVER_INFO_KEY);
    writer.begin_obj();
    writer["name"] = SERVER_NAME;
    writer["version"] = server_version;
    writer.end_obj();
    writer.end_obj();
  });
}

static auto handle_tools_list(const Request& request, const std::span<const McpTool> tools) -> McpReply {
  return result_reply(request.id, request.is_modern, [&](JsonWriter& writer) {
    writer.key("tools");
    writer.begin_array();
    for (const auto& tool : tools) {
      write_tool(writer, tool);
    }
    writer.end_array();

    if (request.is_modern) {
      write_cache_hints(writer);
    }
  });
}

// bad arguments are the tool's to report, an agent sees and corrects those but not a protocol error
static auto handle_tools_call(const Request& request, const std::span<const McpTool> tools) -> McpReply {
  auto name = std::string_view();
  if (!request.params.has_value() || request.params->at_key("name").get(name)) {
    return error_reply(200, request.id, ERR_INVALID_PARAMS, "params.name: expected string");
  }

  const auto tool = std::ranges::find(tools, name, [](const McpTool& candidate) -> std::string_view {
    return candidate.info.name;
  });
  if (tool == tools.end()) {
    return error_reply(200, request.id, ERR_INVALID_PARAMS, fmt::format("unknown tool '{}'", name));
  }

  auto call = McpCallRequest{
    .tool_index = static_cast<usize>(tool - tools.begin()),
    .is_modern = request.is_modern,
    .id = request.id,
  };
  auto arguments = simdjson::dom::element();
  if (!request.params->at_key("arguments").get(arguments) && !arguments.is_null()) {
    call.arguments = simdjson::minify(arguments);
  }

  return McpReply{.call = std::move(call)};
}

auto mcp_handle_post(
  const std::string_view body,
  const option<std::string_view> version_header,
  const std::span<const McpTool> tools,
  const std::string_view server_version
) -> McpReply {
  ZoneScoped;

  auto parser = simdjson::dom::parser();
  auto root = simdjson::dom::element();
  if (parser.parse(body.data(), body.size()).get(root)) {
    return error_reply(400, "null", ERR_PARSE, "parse error");
  }

  auto request = read_request(root);
  if (!request) {
    return std::move(request.error());
  }

  if (auto rejected = check_version(*request, version_header); rejected.has_value()) {
    return std::move(*rejected);
  }

  if (request->method == "initialize") {
    return handle_initialize(*request, server_version);
  }

  if (request->method == "server/discover") {
    return handle_discover(*request, server_version);
  }

  if (request->method == "ping") {
    return result_reply(request->id, request->is_modern, [](JsonWriter&) {});
  }

  if (request->method == "tools/list") {
    return handle_tools_list(*request, tools);
  }

  if (request->method == "tools/call") {
    return handle_tools_call(*request, tools);
  }

  return error_reply(
    request->is_modern ? 404 : 200,
    request->id,
    ERR_METHOD_NOT_FOUND,
    fmt::format("method not found: {}", request->method)
  );
}

auto mcp_tool_response(const McpCallRequest& call, const ToolAnswer& answer) -> std::string {
  ZoneScoped;

  const auto reply = result_reply(call.id, call.is_modern, [&answer](JsonWriter& writer) {
    writer.key("content");
    writer.begin_array();

    writer.begin_obj();
    writer["type"] = "text";
    writer["text"] = answer ? answer->text : answer.error();
    writer.end_obj();

    if (answer && !answer->image_png.empty()) {
      const auto& png = answer->image_png;
      auto encoded = std::string(simdutf::base64_length_from_binary(png.size()), '\0');
      simdutf::binary_to_base64(png.data(), png.size(), encoded.data());

      writer.begin_obj();
      writer["type"] = "image";
      writer["data"] = encoded;
      writer["mimeType"] = "image/png";
      writer.end_obj();
    }

    writer.end_array();

    if (!answer) {
      writer["isError"] = true;
    }
  });

  return reply.body;
}
} // namespace ox
