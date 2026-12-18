#pragma once

#include "Core/Types.hpp"
#include "Endpoint.hpp"

namespace ox {
// starts OxylusEditor next to this executable and waits until it answers, updates the endpoint when it does
auto launch_editor(const Options& options, const c8* argv0, Endpoint& endpoint) -> bool;
} // namespace ox
