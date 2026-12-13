#include "terminal/screen_painter.hpp"
#include "terminal/cell_attributes.hpp"
#include "terminal/terminal_model.hpp"

#include <charconv>
#include <cerrno>
#include <system_error>
#include <utility>
#include <unistd.h>

namespace sshf {

namespace {

constexpr int cell_scan_budget = 4096;
constexpr std::size_t write_budget = 16 * 1024;

std::string format_latency_label(int latency_ms) {
    if (latency_ms < 0) {
        return "Keystroke RTT -- ms";
    }
    if (latency_ms > 999) {
        return "Keystroke RTT >999 ms";
    }
    return "Keystroke RTT " + std::to_string(latency_ms) + " ms";
}

void append_decimal(std::string& output, int value) {
    char buffer[16];
    const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
    output.append(buffer, result.ptr);
}

void append_utf8(std::string& output, std::uint32_t codepoint) {
    if (codepoint < 0x20 || (codepoint >= 0x7f && codepoint <= 0x9f) ||
        (codepoint >= 0xd800 && codepoint <= 0xdfff) || codepoint > 0x10ffff) {
        codepoint = 0xfffd;
    }
    if (codepoint <= 0x7f) {
        output.push_back(static_cast<char>(codepoint));
        return;
    }

    const int tails = codepoint <= 0x7ff ? 1 : codepoint <= 0xffff ? 2 : 3;
    constexpr std::array lead{0, 0xc0, 0xe0, 0xf0};
    output.push_back(static_cast<char>(lead[tails] | (codepoint >> (6 * tails))));
    for (int index = tails - 1; index >= 0; --index) {
        output.push_back(static_cast<char>(0x80 | ((codepoint >> (6 * index)) & 0x3f)));
    }
}

void append_sgr_colour(std::string& output, Colour value, bool foreground) {
    if (value.kind == Colour::Kind::terminal_default) {
        return;
    }
    if (value.kind == Colour::Kind::indexed && value.red_or_palette_index < 16) {
        output.push_back(';');
        const int base = foreground ? 30 : 40;
        const auto palette_index = value.red_or_palette_index;
        append_decimal(output, palette_index < 8 ? base + palette_index : base + 60 + palette_index - 8);
        return;
    }
    output += foreground ? ";38" : ";48";
    output += value.kind == Colour::Kind::indexed ? ";5;" : ";2;";
    append_decimal(output, value.red_or_palette_index);
    if (value.kind == Colour::Kind::rgb) {
        output.push_back(';');
        append_decimal(output, value.green);
        output.push_back(';');
        append_decimal(output, value.blue);
    }
}

void append_sgr(std::string& output, const Cell& cell) {
    output += "\x1b[0";
    if (cell.attributes & bold) {
        output += ";1";
    }
    if (cell.attributes & italic) {
        output += ";3";
    }
    if (cell.attributes & blink) {
        output += ";5";
    }
    if (cell.attributes & reverse) {
        output += ";7";
    }
    if (cell.attributes & conceal) {
        output += ";8";
    }
    if (cell.attributes & strike) {
        output += ";9";
    }

    switch ((cell.attributes >> underline_shift) & 3) {
    case VTERM_UNDERLINE_SINGLE:
        output += ";4";
        break;
    case VTERM_UNDERLINE_DOUBLE:
        output += ";4:2";
        break;
    case VTERM_UNDERLINE_CURLY:
        output += ";4:3";
        break;
    default:
        break;
    }

    const int font = (cell.attributes >> font_shift) & 15;
    if (font != 0) {
        output.push_back(';');
        append_decimal(output, 10 + font);
    }
    const int baseline = (cell.attributes >> baseline_shift) & 3;
    if (baseline == VTERM_BASELINE_RAISE) {
        output += ";73";
    }
    if (baseline == VTERM_BASELINE_LOWER) {
        output += ";74";
    }
    if (baseline == VTERM_BASELINE_NORMAL && (cell.attributes & (1 << small_shift))) {
        output += ";75";
    }
    append_sgr_colour(output, cell.foreground, true);
    append_sgr_colour(output, cell.background, false);
    output.push_back('m');
}

} // namespace

ScreenPainter::ScreenPainter(int rows, int cols)
    : rows_(rows), cols_(cols), presented_cells_(screen_area(rows, cols)), needs_row_repaint_(rows, true) {
    frame_updates_.reserve(presented_cells_.size());
    frame_bytes_.reserve(16 * 1024);
    status_label_.reserve(256);
}

void ScreenPainter::resize(int rows, int cols) {
    if (rows == rows_ && cols == cols_) {
        return;
    }
    status_label_.clear();
    status_label_row_ = -1;
    latency_label_.clear();
    latency_label_row_ = -1;
    presented_cells_.assign(screen_area(rows, cols), {});
    frame_updates_.reserve(presented_cells_.size());
    needs_row_repaint_.assign(rows, true);
    next_row_to_scan_ = 0;
    rows_ = rows;
    cols_ = cols;
    needs_screen_reset_ = true;
    // Finish any partially written escapes without applying old cell indices.
    frame_geometry_matches_ = false;
}

void ScreenPainter::position(int row, int col) {
    frame_bytes_ += "\x1b[";
    append_decimal(frame_bytes_, row + 1);
    frame_bytes_.push_back(';');
    append_decimal(frame_bytes_, col + 1);
    frame_bytes_.push_back('H');
}

void ScreenPainter::mode(int mode_number, bool enabled) {
    frame_bytes_ += "\x1b[?";
    append_decimal(frame_bytes_, mode_number);
    frame_bytes_.push_back(enabled ? 'h' : 'l');
}

void ScreenPainter::draw(const Cell& cell) {
    if (cell.characters[0] == 0) {
        frame_bytes_.push_back(' ');
    } else {
        for (auto character : cell.characters) {
            if (character == 0) {
                break;
            }
            append_utf8(frame_bytes_, character);
        }
    }
}

void ScreenPainter::append_terminal_state(TerminalModel& terminal) {
    frame_state_.cursor = terminal.cursor();
    frame_state_.modes = terminal.modes();
    frame_state_.modes.set(bracketed_paste_index); // Stage paste locally in every emulated context.
    frame_state_.keypad = terminal.application_keypad();
    frame_state_.title = terminal.title();
    if (needs_terminal_setup_) {
        frame_bytes_ += "\x1b[22;0t\x1b[?1049h\x1b[?6l\x1b[r\x1b[?7l\x1b[4l\x1b[0m";
        needs_terminal_setup_ = false;
    }
    // Clear old selectors before enabling replacements such as mouse tracking.
    for (bool enable : {false, true}) {
        for (std::size_t index = 0; index < mirrored_modes.size(); ++index) {
            if (frame_state_.modes[index] == enable &&
                (needs_screen_reset_ || frame_state_.modes[index] != presented_state_.modes[index])) {
                mode(mirrored_modes[index], enable);
            }
        }
    }
    if (needs_screen_reset_ || frame_state_.keypad != presented_state_.keypad) {
        frame_bytes_ += frame_state_.keypad ? "\x1b=" : "\x1b>";
    }
    if (frame_state_.title != presented_state_.title) {
        frame_bytes_ += "\x1b]2;";
        frame_bytes_ += frame_state_.title;
        frame_bytes_.push_back('\a');
    }
    if (terminal.take_bell()) {
        frame_bytes_.push_back('\a');
    }
}

void ScreenPainter::update_overlay_damage(TerminalModel& terminal, std::string_view status,
                                          StatusPlacement placement) {
    auto dirty_rows = terminal.dirty_paint_rows();
    const auto cursor = terminal.cursor().position;
    const auto has_blank_suffix = [&](int row, int first_column) {
        for (int col = first_column; col < cols_; ++col) {
            if (terminal.display_cell(row, col) != Cell{} || terminal.cell_awaits_confirmation(row, col)) {
                return false;
            }
        }
        return true;
    };

    int status_row = -1;
    int status_column = 0;
    if (!status.empty()) {
        if (placement == StatusPlacement::bottom_row) {
            status_row = rows_ - 1;
            if (status_row == cursor.row && status_row > 0) {
                --status_row;
            }
            status = status.substr(0, cols_);
        } else if (status.size() <= static_cast<std::size_t>(cols_) && !terminal.alternate_screen()) {
            status_column = cols_ - static_cast<int>(status.size());
            for (int row = rows_ - 1; row >= 0; --row) {
                // A paste notice should leave the entire command line visible.
                if (row != cursor.row && has_blank_suffix(row, status_column)) {
                    status_row = row;
                    break;
                }
            }
        }
    }
    if (status_row < 0) {
        status = {};
    }
    if (status != status_label_ || status_row != status_label_row_ ||
        (status_row >= 0 && status_column != status_label_column_)) {
        if (status_label_row_ >= 0) {
            dirty_rows[status_label_row_].include(status_label_column_, cols_);
        }
        if (status_row >= 0) {
            dirty_rows[status_row].include(status_column, cols_);
        }
        status_label_ = status;
        status_label_row_ = status_row;
        status_label_column_ = status_column;
    }

    // The edit confirmation indicator also yields to the remote screen and cursor.
    std::string next_latency_label;
    int next_latency_row = -1;
    if (terminal.optimistic_render_enabled() && !terminal.alternate_screen()) {
        next_latency_label = format_latency_label(terminal.edit_confirmation_latency_ms());

        const int start_column = cols_ - static_cast<int>(next_latency_label.size());
        if (start_column >= 0) {
            for (int row = 0; row < rows_; ++row) {
                if ((row == cursor.row && cursor.col >= start_column) ||
                    row == status_row) continue;
                if (has_blank_suffix(row, start_column)) {
                    next_latency_row = row;
                    break;
                }
            }
        }
        if (next_latency_row == -1) {
            next_latency_label.clear();
        }
    }
    if (next_latency_label != latency_label_ || next_latency_row != latency_label_row_) {
        if (latency_label_row_ >= 0) {
            dirty_rows[latency_label_row_].include(cols_ - static_cast<int>(latency_label_.size()), cols_);
        }
        if (next_latency_row >= 0) {
            dirty_rows[next_latency_row].include(cols_ - static_cast<int>(next_latency_label.size()), cols_);
        }
        latency_label_ = std::move(next_latency_label);
        latency_label_row_ = next_latency_row;
    }
}

void ScreenPainter::append_cursor_state(bool wrote_cells) {
    const auto& target_cursor = frame_state_.cursor;
    const auto& presented_cursor = presented_state_.cursor;
    if (wrote_cells) {
        frame_bytes_ += "\x1b[0m";
    }
    if (needs_screen_reset_ || wrote_cells || target_cursor.position != presented_cursor.position) {
        position(target_cursor.position.row, target_cursor.position.col);
    }
    if (needs_screen_reset_ || target_cursor.shape != presented_cursor.shape ||
        target_cursor.blink != presented_cursor.blink) {
        const int shape = target_cursor.shape == VTERM_PROP_CURSORSHAPE_UNDERLINE ? 3 :
                          target_cursor.shape == VTERM_PROP_CURSORSHAPE_BAR_LEFT ? 5 : 1;
        frame_bytes_ += "\x1b[";
        append_decimal(frame_bytes_, shape + (target_cursor.blink ? 0 : 1));
        frame_bytes_ += " q";
    }
    if (needs_screen_reset_ || wrote_cells || target_cursor.visible != presented_cursor.visible) {
        mode(25, target_cursor.visible);
    }
}

void ScreenPainter::prepare(TerminalModel& terminal, std::string_view status, StatusPlacement placement) {
    if (has_pending_output()) {
        return;
    }
    frame_bytes_.clear();
    frame_write_offset_ = 0;
    frame_updates_.clear();
    frame_geometry_matches_ = true;
    append_terminal_state(terminal);
    update_overlay_damage(terminal, status, placement);

    auto dirty_rows = terminal.dirty_paint_rows();
    if (needs_screen_reset_) {
        frame_bytes_ += "\x1b[0m\x1b[2J";
    }
    const int latency_column = cols_ - static_cast<int>(latency_label_.size());
    Cell style;
    bool wrote_cells = false;
    int cells_examined = 0;
    unpainted_damage_remains_ = false;
    const auto priority_row = terminal.optimistic_paint_row();
    terminal.clear_optimistic_paint_row();
    // The extra pass leaves the rotating scan position available for remote damage.
    for (int visited = priority_row ? -1 : 0; visited < rows_; ++visited) {
        const int row = visited == -1 ? *priority_row : next_row_to_scan_;
        if (visited >= 0) {
            next_row_to_scan_ = (next_row_to_scan_ + 1) % rows_;
            if (priority_row == row) {
                continue;
            }
        }
        const bool repaint = needs_row_repaint_[row];
        const auto dirty = repaint ? DirtyRange{0, cols_} : dirty_rows[row];
        if (cells_examined >= cell_scan_budget && !dirty.empty()) {
            next_row_to_scan_ = row;
            unpainted_damage_remains_ = true;
            break;
        }
        cells_examined += dirty.end - dirty.first;
        needs_row_repaint_[row] = false;
        dirty_rows[row] = {};
        int next_column = -1;
        for (int col = dirty.first; col < dirty.end; ++col) {
            const auto index = static_cast<std::size_t>(row * cols_ + col);
            Cell cell = terminal.display_cell(row, col);
            if (terminal.cell_awaits_confirmation(row, col) && ((cell.attributes >> underline_shift) & 3) == 0) {
                cell.attributes |= VTERM_UNDERLINE_SINGLE << underline_shift;
            }
            if (row == latency_label_row_ && col >= latency_column) {
                cell = Cell::ascii(latency_label_[col - latency_column]);
            }
            if (row == status_label_row_ && col >= status_label_column_) {
                const auto offset = static_cast<std::size_t>(col - status_label_column_);
                cell = Cell::ascii(offset < status_label_.size() ? status_label_[offset] : ' ');
                cell.attributes = reverse;
            }
            const Cell baseline = repaint ? Cell{} : presented_cells_[index];
            bool changed = cell != baseline;
            if (!changed && cell.width == 2 && col + 1 < cols_ && !repaint) {
                changed = presented_cells_[index + 1].width != 0;
            }
            if (!changed && !repaint) {
                continue;
            }
            frame_updates_.push_back({index, cell});
            if (!changed || cell.width == 0) {
                continue;
            }
            if (!wrote_cells) {
                mode(25, false);
                wrote_cells = true;
            }
            if (next_column != col) {
                position(row, col);
            }
            if (cell.attributes != style.attributes || cell.foreground != style.foreground ||
                cell.background != style.background) {
                append_sgr(frame_bytes_, cell);
                style = cell;
            }
            draw(cell);
            next_column = col + cell.width;
        }
    }
    append_cursor_state(wrote_cells);
    needs_screen_reset_ = false;
}

void ScreenPainter::flush(int fd) {
    if (!has_pending_output()) {
        return;
    }
    const auto chunk = std::string_view(frame_bytes_).substr(frame_write_offset_, write_budget);
    const auto bytes_written = write(fd, chunk.data(), chunk.size());
    if (bytes_written <= 0) {
        if (bytes_written < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            return;
        }
        throw std::system_error(bytes_written < 0 ? errno : EIO, std::generic_category(), "paint terminal");
    }
    frame_write_offset_ += static_cast<std::size_t>(bytes_written);
    if (has_pending_output()) {
        return;
    }
    if (frame_geometry_matches_) {
        for (const auto& update : frame_updates_) {
            presented_cells_[update.index] = update.cell;
        }
    }
    std::swap(presented_state_, frame_state_);
}

} // namespace sshf
