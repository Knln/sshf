#pragma once

#include <algorithm>
#include <array>
#include <bitset>
#include <cstddef>

namespace sshf {

inline constexpr std::array mirrored_modes{1, 9, 1000, 1002, 1003, 1004, 1005, 1006, 1015, 1016, 2004};
using Modes = std::bitset<mirrored_modes.size()>;

constexpr std::size_t mirrored_mode_index(long mode) {
    const auto match = std::find(mirrored_modes.begin(), mirrored_modes.end(), mode);
    return static_cast<std::size_t>(match - mirrored_modes.begin());
}

constexpr auto bracketed_paste_index = mirrored_mode_index(2004);
static_assert(bracketed_paste_index < mirrored_modes.size());

} // namespace sshf
