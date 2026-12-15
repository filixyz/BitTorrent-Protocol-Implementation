#pragma once

#include <cstdint>

namespace utils {

inline constexpr std::uint64_t ceil_div(std::uint64_t a, std::uint64_t b) noexcept {
  return a / b + ( a % b != 0);
}

inline constexpr auto saturating_sub = [](std::size_t a, std::size_t b) { return a >= b ? a - b : 0; };

};
