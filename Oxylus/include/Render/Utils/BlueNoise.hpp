#pragma once

#include <span>

#include "Core/Types.hpp"

namespace ox {
constexpr static auto BLUE_NOISE_SIZE = 128_u32;

// two random bytes for every pixel of a square that tiles, unlike the ones around it. What is noisy because of them
// is easier to blur away than with any other noise
auto blue_noise() -> std::span<const u8>;
} // namespace ox
