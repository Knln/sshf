#pragma once

#include <array>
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

std::size_t screen_area(int rows, int cols);

} // namespace sshf
