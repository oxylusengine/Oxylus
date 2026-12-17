#include "Endpoint.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <httplib.h>
#include <iostream>
#include <simdjson.h>
#include <sstream>

#include "Utils/StringUtils.hpp"

namespace ox {
constexpr static i32 CONNECT_TIMEOUT_SECONDS = 5;
constexpr static i32 READ_TIMEOUT_SECONDS = 15 * 60;
constexpr static i32 WRITE_TIMEOUT_SECONDS = 60;

static auto project_directory(std::string_view project) -> std::filesystem::path {
  std::error_code error;
  const auto path = std::filesystem::path(project);
  if (std::filesystem::is_directory(path, error)) {
    return path;
  }

  return path.parent_path().empty() ? std::filesystem::path(".") : path.parent_path();
}

static auto is_never_connected(httplib::Error error) -> bool {
  return error == httplib::Error::Connection || error == httplib::Error::ConnectionTimeout;
}

auto log_line(std::string_view text) -> void { std::cerr << "oxmcp: " << text << std::endl; }

auto json_quote(std::string_view text) -> std::string { return "\"" + StringUtils::escape_str(text) + "\""; }

auto parse_int(std::string_view text) -> option<u32> {
  const auto is_digit = [](c8 c) -> bool {
    return c >= '0' && c <= '9';
  };
  if (text.empty() || text.size() > 9 || !std::ranges::all_of(text, is_digit)) {
    return nullopt;
  }

  return static_cast<u32>(std::atoi(std::string(text).c_str()));
}

auto parse_url(std::string_view url) -> option<Endpoint> {
  constexpr std::string_view scheme = "http://";
  if (!url.starts_with(scheme)) {
    return nullopt;
  }

  const auto rest = url.substr(scheme.size());
  const auto slash = rest.find('/');
  const auto authority = rest.substr(0, slash);
  const std::string path = slash == std::string_view::npos ? "/" : std::string(rest.substr(slash));

  Endpoint endpoint = {.host = std::string(authority), .port = 80, .path = path, .url = std::string(url)};
  const auto colon = authority.rfind(':');
  if (colon != std::string_view::npos && authority.find(']') == std::string_view::npos) {
    const auto port = parse_int(authority.substr(colon + 1));
    if (!port.has_value() || *port == 0 || *port > 65535) {
      return nullopt;
    }

    endpoint.host = std::string(authority.substr(0, colon));
    endpoint.port = static_cast<u16>(*port);
  }

  if (endpoint.host.empty()) {
    return nullopt;
  }

  return endpoint;
}

auto read_discovery_url(std::string_view project) -> option<std::string> {
  const auto file_path = project_directory(project) / ".oxeditor" / "mcp.json";
  std::ifstream file(file_path, std::ios::binary);
  if (!file) {
    return nullopt;
  }

  std::stringstream buffer;
  buffer << file.rdbuf();
  const auto text = buffer.str();

  simdjson::dom::parser parser;
  simdjson::dom::element root;
  std::string_view url;
  if (parser.parse(text.data(), text.size()).get(root) || root["url"].get(url)) {
    return nullopt;
  }

  return std::string(url);
}

auto resolve_endpoint(const Options& options) -> option<Endpoint> {
  if (!options.url.empty()) {
    return parse_url(options.url);
  }

  if (options.port != 0) {
    return parse_url("http://127.0.0.1:" + std::to_string(options.port) + "/mcp");
  }

  if (!options.project.empty()) {
    if (const auto discovered = read_discovery_url(options.project); discovered.has_value()) {
      if (const auto endpoint = parse_url(*discovered); endpoint.has_value()) {
        return endpoint;
      }
    }
  }

  return parse_url(DEFAULT_URL);
}

auto post(
  const Endpoint& endpoint, const Options& options, std::string_view body, std::span<const Header> extra_headers
) -> Reply {
  httplib::Client client(endpoint.host, endpoint.port);
  client.set_connection_timeout(CONNECT_TIMEOUT_SECONDS, 0);
  client.set_read_timeout(READ_TIMEOUT_SECONDS, 0);
  client.set_write_timeout(WRITE_TIMEOUT_SECONDS, 0);

  httplib::Headers headers = {{"Accept", "application/json, text/event-stream"}};
  for (const auto& header : extra_headers) {
    headers.emplace(header.name, header.value);
  }

  if (!options.token.empty()) {
    headers.emplace("Authorization", "Bearer " + options.token);
  }

  const auto result = client.Post(endpoint.path, headers, std::string(body), "application/json");
  if (!result) {
    return Reply{.is_unsent = is_never_connected(result.error()), .error = httplib::to_string(result.error())};
  }

  return Reply{.is_connected = true, .status = result->status, .body = result->body};
}

auto post_with_retry(Endpoint& endpoint, const Options& options, std::string_view body) -> Reply {
  auto reply = post(endpoint, options, body);
  if (!reply.is_unsent) {
    return reply;
  }

  // the editor may have restarted on another port
  const auto resolved = resolve_endpoint(options);
  if (resolved.has_value()) {
    endpoint = *resolved;
  }

  return post(endpoint, options, body);
}

auto is_reachable(const Endpoint& endpoint, const Options& options) -> bool {
  const auto reply = post(endpoint, options, R"({"jsonrpc":"2.0","id":0,"method":"ping"})");

  return reply.is_connected && reply.status == 200;
}
} // namespace ox
