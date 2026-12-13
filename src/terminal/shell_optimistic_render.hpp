#pragma once

#include "terminal/screen_types.hpp"

#include <array>
#include <chrono>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace sshf {

using Clock = std::chrono::steady_clock;

enum class ShellContext { unrecognised, probing, editing, uncertain };
enum class Edit { insert, backspace, erase, left, right };

class ScreenDamage;
class TerminalModel;

class ShellOptimisticRender {
public:
    ShellOptimisticRender(bool enabled, ScreenDamage& damage);

    bool apply(const TerminalModel& screen, Edit edit, char character, Clock::time_point now);
    void observe(const TerminalModel& screen, char byte);
    void observe_batch(std::string_view bytes);
    void consume_prompt_marker(const TerminalModel& screen, VTermStringFragment fragment);
    void suspend();
    void leave_prompt();
    void finish_input_line();
    bool expire(Clock::time_point now);

    bool enabled() const { return enabled_; }
    bool tracking_line() const {
        return shell_context_ == ShellContext::editing || shell_context_ == ShellContext::probing;
    }
    ShellContext context() const { return shell_context_; }
    std::size_t prompt_generation() const { return prompt_generation_; }
    bool has_pending_edits() const { return first_pending_edit_ < pending_edits_.size(); }
    bool has_visible_pending_edits() const { return shell_context_ == ShellContext::editing && has_pending_edits(); }
    bool should_hold_enter() const { return require_confirmed_enter_ || has_visible_pending_edits(); }
    Clock::time_point edit_deadline() const;
    int edit_confirmation_latency_ms() const { return edit_confirmation_latency_ms_; }
    Clock::time_point latency_refresh_deadline() const;
    void refresh_latency(Clock::time_point now);
    std::optional<int> paint_row() const { return paint_row_; }
    void clear_paint_row() { paint_row_.reset(); }
    bool cell_awaits_confirmation(int row, int col) const;
    std::optional<Cell> overlay_cell(int row, int col) const;
    Position cursor_or(Position confirmed) const;

private:
    void begin_prompt(const TerminalModel& screen, bool require_confirmed_enter);
    bool begin_command_line(const TerminalModel& screen);
    bool consume_prompt_erase_byte(char byte);
    void reconcile(const TerminalModel& screen, char byte);
    void record_confirmation(Clock::time_point started_at, Clock::time_point confirmed_at);
    std::chrono::milliseconds confirmation_timeout() const;
    void clear_overlay();
    void mark_command_damage(int first_offset, int end_offset);
    bool covers(int row, int offset) const;

    static constexpr int command_limit = 256;
    static constexpr std::size_t pending_edit_limit = 128;
    struct PendingEdit {
        std::string expected_cells;
        Position expected_cursor;
        int first_cell_offset = 0;
        Edit edit{};
        char character = 0;
        Clock::time_point started_at;
        Clock::time_point confirmation_deadline;
    };

    bool matches_confirmed_screen(const TerminalModel& screen, const PendingEdit& edit_record) const;

    bool enabled_;
    ScreenDamage& damage_;
    std::optional<int> paint_row_;
    Clock::time_point next_latency_refresh_ = Clock::time_point::min();
    int latest_confirmation_latency_ms_ = -1;
    int edit_confirmation_latency_ms_ = -1;
    std::array<std::chrono::milliseconds, 8> recent_confirmation_times_{};
    std::size_t next_confirmation_index_ = 0;
    ShellContext shell_context_ = ShellContext::unrecognised;
    bool require_confirmed_enter_ = false;
    bool awaiting_new_line_ = false;
    std::size_t prompt_generation_ = 0;
    Position command_start_;
    std::array<char, command_limit> command_line_{};
    int command_length_ = 0;
    int command_cursor_offset_ = 0;
    // Cells changed by the outstanding edits, relative to command_start_.
    DirtyRange optimistic_cells_;
    // More than one queued edit can affect the same cell.
    std::array<unsigned int, command_limit> pending_cell_edits_{};
    std::vector<PendingEdit> pending_edits_;
    std::size_t first_pending_edit_ = 0;
    std::array<char, 8> echo_buffer_{};
    std::size_t echo_length_ = 0;
    std::array<char, 16> prompt_marker_buffer_{};
    std::size_t prompt_marker_length_ = 0;
    std::optional<std::size_t> prompt_erase_prefix_length_;
};

} // namespace sshf
