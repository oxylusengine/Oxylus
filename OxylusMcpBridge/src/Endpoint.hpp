#pragma once

#include <span>
#include <string>
#include <string_view>

#include "Core/Option.hpp"
#include "Core/Types.hpp"

namespace ox {
constexpr static std::string_view BRIDGE_VERSION = "0.1.0";
constexpr static std::string_view DEFAULT_URL = "http://127.0.0.1:7780/mcp";
constexpr static std::string_view TOKEN_ENV = "OXYLUS_MCP_TOKEN";

struct Options {
  std::string url = {};
  u16 port = 0;
  std::string project = {};
  std::string token = {};
  bool is_launch = false;
  bool is_selftest = false;
  bool is_help = false;
  bool is_version = false;
};

struct Endpoint {
  std::string host = {};
  u16 port = 0;
  std::string path = {};
  std::string url = {};
};

struct Header {
  std::string name = {};
  std::string value = {};
};

struct Reply {
  // an HTTP answer came back
  bool is_connected = false;
  // the connection was never made, so the request cannot have reached the editor
  bool is_unsent = false;
  i32 status = 0;
  std::string body = {};
  std::string error = {};
};

auto log_line(std::string_view text) -> void;

auto json_quote(std::string_view text) -> std::string;

auto parse_int(std::string_view text) -> option<u32>;

auto parse_url(std::string_view url) -> option<Endpoint>;

// the url from <project dir>/.oxeditor/mcp.json
auto read_discovery_url(std::string_view project) -> option<std::string>;

auto resolve_endpoint(const Options& options) -> option<Endpoint>;

auto post(
  const Endpoint& endpoint, const Options& options, std::string_view body, std::span<const Header> extra_headers = {}
) -> Reply;

// retries once, after re-reading the discovery file, and only when the connection was never made
auto post_with_retry(Endpoint& endpoint, const Options& options, std::string_view body) -> Reply;

auto is_reachable(const Endpoint& endpoint, const Options& options) -> bool;
} // namespace ox
