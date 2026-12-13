#pragma once

#include <cstdint>

namespace sshf {

constexpr std::uint16_t bold = 1;
constexpr std::uint16_t italic = 1 << 1;
constexpr std::uint16_t blink = 1 << 2;
constexpr std::uint16_t reverse = 1 << 3;
constexpr std::uint16_t conceal = 1 << 4;
constexpr std::uint16_t strike = 1 << 5;
constexpr int underline_shift = 6;
constexpr int font_shift = 8;
constexpr int small_shift = 12;
constexpr int baseline_shift = 13;

} // namespace sshf
