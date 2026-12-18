#pragma once

#include "Core/Types.hpp"
#include "Endpoint.hpp"

namespace ox {
// talks to a running editor, prints PASS/FAIL/SKIP per step, returns 0 when nothing failed
auto run_selftest(const Endpoint& endpoint, const Options& options) -> i32;
} // namespace ox
