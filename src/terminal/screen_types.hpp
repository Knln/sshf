#pragma once

#include <algorithm>
#include <array>
#include <bitset>
#include <cstdint>
#include <cstddef>
#include <vterm.h>

namespace sshf {

struct Colour {
    enum class Kind : std::uint8_t { terminal_default, indexed, rgb };
    Kind kind{};
    std::uint8_t red_or_palette_index{}, green{}, blue{};
    bool operator==(const Colour&) const = default;
};

struct Cell {
    std::array<std::uint32_t, VTERM_MAX_CHARS_PER_CELL> characters{};
    Colour foreground, background;
    std::uint16_t attributes = 0;
    // Width zero marks the trailing cell of a wide glyph.
    std::uint8_t width = 1;

    bool operator==(const Cell&) const = default;
    static Cell ascii(char character);
};

struct Position {
    int row = 0;
    int col = 0;
    bool operator==(const Position&) const = default;
};

struct Cursor {
    Position position;
    bool visible = true;
    bool blink = false;
    int shape = VTERM_PROP_CURSORSHAPE_BLOCK;
    bool operator==(const Cursor&) const = default;
};

struct DirtyRange {
    int first = 0;
    int end = 0;

    void include(int start, int finish);
    bool empty() const { return first >= end; }
};

inline constexpr std::array mirrored_modes{1, 9, 1000, 1002, 1003, 1004, 1005, 1006, 1015, 1016, 2004};
using Modes = std::bitset<mirrored_modes.size()>;

constexpr std::size_t mirrored_mode_index(long mode) {
    const auto match = std::find(mirrored_modes.begin(), mirrored_modes.end(), mode);
    return static_cast<std::size_t>(match - mirrored_modes.begin());
}

constexpr auto bracketed_paste_index = mirrored_mode_index(2004);
static_assert(bracketed_paste_index < mirrored_modes.size());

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

std::size_t screen_area(int rows, int cols);

} // namespace sshf
