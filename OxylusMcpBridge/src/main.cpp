#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <simdjson.h>
#include <string>
#include <string_view>

#ifdef OX_PLATFORM_WINDOWS
  #include <fcntl.h>
  #include <io.h>
#endif

#include "Endpoint.hpp"
#include "Launch.hpp"
#include "SelfTest.hpp"

namespace ox {
constexpr static i32 ERR_PARSE = -32700;
constexpr static i32 ERR_UNREACHABLE = -32000;

constexpr static std::string_view HELP_TEXT = R"(oxmcp, stdio bridge to the Oxylus editor's MCP server

usage: oxmcp [options]

Reads newline-delimited JSON-RPC from stdin, forwards each message to the editor's
HTTP endpoint and writes the replies to stdout. Logs go to stderr.

options:
  --url <url>        full endpoint, for example http://127.0.0.1:7780/mcp
  --port <n>         endpoint on 127.0.0.1:<n>
  --project <path>   project directory or .oxproj, the endpoint is read from
                     <project dir>/.oxeditor/mcp.json
                     (without any of the three: http://127.0.0.1:7780/mcp)
  --token <t>        bearer token, or set OXYLUS_MCP_TOKEN
  --launch           when the endpoint is unreachable at startup, start OxylusEditor
                     (next to oxmcp) on --project and wait up to 180 s for it
  --selftest         talk to the editor, print PASS/FAIL/SKIP per step and exit,
                     nonzero if any step failed. Edits the open scene, see undo history
  --version          print the version
  --help             print this text

Claude Code over HTTP:
  claude mcp add --transport http oxylus http://127.0.0.1:7780/mcp

Claude Code over stdio:
  claude mcp add oxylus -- <path>/oxmcp --project .

Any stdio client:
  {"mcpServers":{"oxylus":{"command":"<path>/oxmcp","args":["--project","."]}}}
)";

static auto takes_value(std::string_view flag) -> bool {
  return flag == "--url" || flag == "--port" || flag == "--project" || flag == "--token";
}

static auto apply_flag(Options& options, std::string_view flag, std::string_view value) -> bool {
  if (flag == "--url") {
    options.url = value;
  } else if (flag == "--port") {
    const auto port = parse_int(value);
    if (!port.has_value() || *port == 0 || *port > 65535) {
      log_line("--port needs a number from 1 to 65535");

      return false;
    }

    options.port = static_cast<u16>(*port);
  } else if (flag == "--project") {
    options.project = value;
  } else if (flag == "--token") {
    options.token = value;
  } else if (flag == "--launch") {
    options.is_launch = true;
  } else if (flag == "--selftest") {
    options.is_selftest = true;
  } else if (flag == "--help" || flag == "-h") {
    options.is_help = true;
  } else if (flag == "--version") {
    options.is_version = true;
  } else {
    log_line("unknown option " + std::string(flag) + ", see --help");

    return false;
  }

  return true;
}

static auto parse_options(i32 argc, c8** argv, Options& options) -> bool {
  for (i32 i = 1; i < argc; i++) {
    const std::string_view flag = argv[i];
    if (takes_value(flag) && i + 1 >= argc) {
      log_line("missing value for " + std::string(flag));

      return false;
    }

    const std::string_view value = takes_value(flag) ? argv[++i] : std::string_view();
    if (!apply_flag(options, flag, value)) {
      return false;
    }
  }

  if (options.token.empty()) {
    if (const auto* env_token = std::getenv(TOKEN_ENV.data()); env_token != nullptr) {
      options.token = env_token;
    }
  }

  return true;
}

static auto write_stdout_line(std::string line) -> void {
  std::ranges::replace(line, '\n', ' ');
  std::ranges::replace(line, '\r', ' ');
  while (!line.empty() && line.back() == ' ') {
    line.pop_back();
  }

  line += '\n';
  std::fwrite(line.data(), 1, line.size(), stdout);
  std::fflush(stdout);
}

static auto error_line(std::string_view id_json, i32 code, std::string_view message) -> std::string {
  return R"({"jsonrpc":"2.0","id":)" + std::string(id_json) + R"(,"error":{"code":)" + std::to_string(code) +
         R"(,"message":)" + json_quote(message) + "}}";
}

static auto unreachable_message(const Endpoint& endpoint) -> std::string {
  return "the Oxylus editor is not running or not reachable at " + endpoint.url +
         ", start it (oxmcp --launch) and retry";
}

static auto interrupted_message(const Endpoint& endpoint, std::string_view error) -> std::string {
  return "the connection to the Oxylus editor at " + endpoint.url + " failed after the request was sent (" +
         std::string(error) +
         "), so it may have reached the editor and been applied, check the editor's state before " + "sending it again";
}

// the request id as JSON, or nullopt when the line is a notification or not a request
static auto read_request_id(const simdjson::dom::element& root) -> option<std::string> {
  simdjson::dom::object object;
  simdjson::dom::element id_element;
  simdjson::dom::element method_element;
  if (root.get(object) || object["id"].get(id_element) || object["method"].get(method_element)) {
    return nullopt;
  }

  return simdjson::minify(id_element);
}

static auto forward_reply(const Reply& reply, const Endpoint& endpoint, const option<std::string>& id_json) -> void {
  if (!reply.is_connected) {
    if (id_json.has_value()) {
      const auto message = reply.is_unsent ? unreachable_message(endpoint) : interrupted_message(endpoint, reply.error);
      write_stdout_line(error_line(*id_json, ERR_UNREACHABLE, message));
    }

    return;
  }

  const auto first = reply.body.find_first_not_of(" \t\r\n");
  if (reply.status == 202 || first == std::string::npos) {
    return;
  }

  if (reply.body[first] == '{' || reply.body[first] == '[') {
    write_stdout_line(reply.body);
    return;
  }

  if (id_json.has_value()) {
    write_stdout_line(error_line(
      *id_json,
      ERR_UNREACHABLE,
      "the editor answered HTTP " + std::to_string(reply.status) + " at " + endpoint.url
    ));
  }
}

static auto handle_line(const std::string& line, Endpoint& endpoint, const Options& options) -> void {
  simdjson::dom::parser parser;
  simdjson::dom::element root;
  if (parser.parse(line.data(), line.size()).get(root)) {
    write_stdout_line(error_line("null", ERR_PARSE, "parse error"));
    return;
  }

  const auto id_json = read_request_id(root);
  const auto reply = post_with_retry(endpoint, options, line);
  forward_reply(reply, endpoint, id_json);
}

static auto serve(Endpoint& endpoint, const Options& options) -> i32 {
  std::string line;
  while (std::getline(std::cin, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }

    if (line.find_first_not_of(" \t") == std::string::npos) {
      continue;
    }

    handle_line(line, endpoint, options);
  }

  return 0;
}

static auto run(i32 argc, c8** argv) -> i32 {
  Options options;
  if (!parse_options(argc, argv, options)) {
    return 2;
  }

  if (options.is_help) {
    std::cout << HELP_TEXT;

    return 0;
  }

  if (options.is_version) {
    std::cout << "oxmcp " << BRIDGE_VERSION << std::endl;

    return 0;
  }

  auto endpoint = resolve_endpoint(options);
  if (!endpoint.has_value()) {
    log_line("the endpoint is not a valid http://host:port/path url");

    return 2;
  }

  if (options.is_selftest) {
    return run_selftest(*endpoint, options);
  }

#ifdef OX_PLATFORM_WINDOWS
  _setmode(_fileno(stdin), _O_BINARY);
  _setmode(_fileno(stdout), _O_BINARY);
#endif

  if (options.is_launch && !is_reachable(*endpoint, options)) {
    if (!launch_editor(options, argv[0], *endpoint)) {
      log_line("continuing without the editor, requests will answer with an error");
    }
  }

  return serve(*endpoint, options);
}
} // namespace ox

auto main(int argc, char** argv) -> int { return ox::run(argc, argv); }
