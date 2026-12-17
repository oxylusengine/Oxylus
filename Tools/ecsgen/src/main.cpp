#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <print>
#include <string>
#include <string_view>

#include "Core/Option.hpp"
#include "Generator.hpp"
#include "Parser.hpp"

namespace ox::ecsgen {
static auto read_file(const std::filesystem::path& path) -> option<std::string> {
  auto file = std::ifstream(path, std::ios::binary);
  if (!file)
    return nullopt;

  return std::string(std::istreambuf_iterator<c8>(file), std::istreambuf_iterator<c8>());
}

static auto write_file(const std::filesystem::path& path, const std::string_view text) -> bool {
  // left untouched when nothing changed, so nothing that includes it recompiles
  if (read_file(path) == text)
    return true;

  auto error = std::error_code{};
  std::filesystem::create_directories(path.parent_path(), error);
  auto file = std::ofstream(path, std::ios::binary);
  file << text;
  file.close();

  return !file.fail();
}

static auto run(const std::string_view header, const std::string_view function, const std::string_view output) -> bool {
  const auto header_path = std::filesystem::path(header);
  const auto source = read_file(header_path);
  if (!source) {
    std::println(stderr, "ecsgen: can't read '{}'", header);

    return false;
  }

  auto [components, diagnostics] = parse(*source);
  if (components.empty() && diagnostics.empty())
    diagnostics.push_back({.line = 1, .message = "no OX_COMPONENT structs found"});

  for (const auto& diagnostic : diagnostics)
    std::println(stderr, "{}:{}: error: {}", header, diagnostic.line, diagnostic.message);
  if (!diagnostics.empty())
    return false;

  if (!write_file(output, generate(header_path.filename().string(), function, components))) {
    std::println(stderr, "ecsgen: can't write '{}'", output);

    return false;
  }

  return true;
}
} // namespace ox::ecsgen

auto main(int argc, char** argv) -> int {
  if (argc != 4) {
    std::println(stderr, "usage: ecsgen <header> <function name> <output.inl>");

    return 1;
  }

  return ox::ecsgen::run(argv[1], argv[2], argv[3]) ? 0 : 1;
}
