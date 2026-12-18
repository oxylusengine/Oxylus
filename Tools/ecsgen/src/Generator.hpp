#pragma once

#include <span>
#include <string>
#include <string_view>

#include "Parser.hpp"

namespace ox::ecsgen {
// `ox::<function_name>(ComponentRegistry&)`, which binds every component
auto generate(std::string_view header_name, std::string_view function_name, std::span<const Component> components)
  -> std::string;
} // namespace ox::ecsgen
