#pragma once

#include "terminal/modes.hpp"
#include "terminal/screen_types.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace sshf {

class TerminalModel;

class ScreenPainter {
public:
    ScreenPainter(int rows, int cols);
    void resize(int rows, int cols);
    enum class StatusPlacement { bottom_row, spare_cells };
    void prepare(TerminalModel& terminal, std::string_view status,
                 StatusPlacement placement = StatusPlacement::bottom_row);
    bool has_pending_output() const { return frame_write_offset_ < frame_bytes_.size(); }
    bool has_unpainted_damage() const { return unpainted_damage_remains_; }
    bool needs_screen_reset() const { return needs_screen_reset_; }
    // A bounded, nonblocking write. Commit only after the whole frame is sent.
    void flush(int fd);

private:
    struct CellUpdate {
        std::size_t index;
        Cell cell;
    };
    struct TerminalPresentation {
        Cursor cursor;
        Modes modes;
        bool keypad = false;
        std::string title;
    };

    void append_terminal_state(TerminalModel& terminal);
    void update_overlay_damage(TerminalModel& terminal, std::string_view status, StatusPlacement placement);
    void append_cursor_state(bool wrote_cells);

    void position(int row, int col);
    void mode(int mode_number, bool enabled);
    void draw(const Cell& cell);

    int rows_;
    int cols_;
    bool needs_terminal_setup_ = true;
    bool needs_screen_reset_ = true;
    bool frame_geometry_matches_ = true;
    std::vector<Cell> presented_cells_;
    std::vector<CellUpdate> frame_updates_;
    TerminalPresentation presented_state_;
    TerminalPresentation frame_state_;
    std::string frame_bytes_;
    std::string status_label_;
    int status_label_row_ = -1;
    int status_label_column_ = 0;
    std::string latency_label_;
    int latency_label_row_ = -1;
    int next_row_to_scan_ = 0;
    std::vector<bool> needs_row_repaint_;
    bool unpainted_damage_remains_ = false;
    std::size_t frame_write_offset_ = 0;
};

} // namespace sshf
