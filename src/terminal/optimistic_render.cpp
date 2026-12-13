#include "terminal/shell_optimistic_render.hpp"

#include "terminal/screen_damage.hpp"
#include "terminal/terminal_model.hpp"

#include <algorithm>
#include <initializer_list>
#include <utility>

namespace sshf {

namespace {

using namespace std::chrono_literals;
constexpr int confirmation_timeout_multiplier = 2;
constexpr auto confirmation_timeout_margin = 500ms;
constexpr auto minimum_confirmation_timeout = 3000ms;
constexpr auto maximum_confirmation_timeout = 8000ms;
constexpr auto latency_refresh_interval = 1s;

enum class EchoMatch { none, partial, full };

EchoMatch match_echo(std::string_view observed, std::initializer_list<std::string_view> candidates) {
    auto match = EchoMatch::none;
    for (const auto candidate : candidates) {
        if (candidate == observed) {
            return EchoMatch::full;
        }
        if (candidate.starts_with(observed)) {
            match = EchoMatch::partial;
        }
    }
    return match;
}

} // namespace

ShellOptimisticRender::ShellOptimisticRender(bool enabled, ScreenDamage& damage)
    : enabled_(enabled), damage_(damage) {
    pending_edits_.reserve(pending_edit_limit);
}

void ShellOptimisticRender::consume_prompt_marker(const TerminalModel& screen, VTermStringFragment fragment) {
    if (fragment.initial) {
        prompt_marker_length_ = 0;
    }
    if (prompt_marker_length_ <= prompt_marker_buffer_.size()) {
        if (fragment.len > prompt_marker_buffer_.size() - prompt_marker_length_) {
            prompt_marker_length_ = prompt_marker_buffer_.size() + 1;
        } else if (fragment.len != 0) {
            std::copy_n(fragment.str, fragment.len, prompt_marker_buffer_.data() + prompt_marker_length_);
            prompt_marker_length_ += fragment.len;
        }
    }
    if (fragment.final && prompt_marker_length_ <= prompt_marker_buffer_.size()) {
        const std::string_view marker(prompt_marker_buffer_.data(), prompt_marker_length_);
        if (marker == "B" || marker == "B;sshf=1") {
            // The emulation parser calls this after processing text before the marker.
            if (enabled_) {
                begin_prompt(screen, marker == "B;sshf=1");
            } else {
                leave_prompt();
            }
        } else if (marker == "A" || marker == "C" || marker == "D" || marker.starts_with("D;")) {
            leave_prompt();
        }
    }
}

void ShellOptimisticRender::observe_batch(std::string_view bytes) {
    if (awaiting_new_line_ && bytes.find_first_of("\r\n") != std::string_view::npos) {
        awaiting_new_line_ = false;
    }
}

void ShellOptimisticRender::observe(const TerminalModel& screen, char byte) {
    if (consume_prompt_erase_byte(byte)) {
        return;
    }
    if (has_pending_edits()) {
        reconcile(screen, byte);
    } else {
        // Unsolicited output can change the meaning of this input line.
        suspend();
    }
}

void ShellOptimisticRender::begin_prompt(const TerminalModel& screen, bool require_confirmed_enter) {
    leave_prompt();
    if (begin_command_line(screen)) {
        require_confirmed_enter_ = require_confirmed_enter;
        shell_context_ = ShellContext::editing;
        prompt_erase_prefix_length_ = 0;
    }
}

bool ShellOptimisticRender::begin_command_line(const TerminalModel& screen) {
    const auto start = screen.confirmed_cursor();
    if (!screen.can_predict_at(start)) {
        return false;
    }
    command_start_ = start;
    command_length_ = command_cursor_offset_ = 0;
    return true;
}

bool ShellOptimisticRender::consume_prompt_erase_byte(char byte) {
    // Readline can clear the remaining line after printing the prompt marker.
    constexpr std::string_view erase_to_end_of_line = "\x1b[K";
    if (!prompt_erase_prefix_length_) {
        return false;
    }

    const auto prefix_length = *prompt_erase_prefix_length_;
    if (byte == erase_to_end_of_line[prefix_length]) {
        if (++*prompt_erase_prefix_length_ == erase_to_end_of_line.size()) {
            prompt_erase_prefix_length_.reset();
        }
        return true;
    }

    prompt_erase_prefix_length_.reset();
    if (prefix_length == 0) {
        return false;
    }

    // An escape prefix was already consumed. This byte cannot be plain echo.
    suspend();
    return true;
}

bool ShellOptimisticRender::apply(const TerminalModel& screen, Edit edit, char character, Clock::time_point now) {
    if (shell_context_ == ShellContext::unrecognised && enabled_ && !awaiting_new_line_ &&
        edit == Edit::insert && screen.cursor_properties_.visible &&
        screen.confirmed_cursor().col > 0 && begin_command_line(screen)) {
        // An unmarked line must echo a real edit before we render edits optimistically.
        shell_context_ = ShellContext::probing;
    }
    if (shell_context_ != ShellContext::editing && shell_context_ != ShellContext::probing) {
        return false;
    }
    if (pending_edits_.size() == pending_edit_limit && first_pending_edit_ != 0) {
        const auto first_pending = pending_edits_.begin() + static_cast<std::ptrdiff_t>(first_pending_edit_);
        pending_edits_.erase(pending_edits_.begin(), first_pending);
        first_pending_edit_ = 0;
    }
    if (pending_edits_.size() == pending_edit_limit) {
        return false;
    }

    int first_offset = command_cursor_offset_;
    int end_offset = command_cursor_offset_;
    switch (edit) {
    case Edit::insert:
        if (command_cursor_offset_ != command_length_ || command_length_ == command_limit ||
            command_start_.col + command_length_ + 1 >= screen.cols() ||
            screen.display_cell(command_start_.row, command_start_.col + command_length_) != Cell{}) return false;
        command_line_[command_length_++] = character;
        ++command_cursor_offset_;
        end_offset = command_length_;
        break;
    case Edit::backspace:
        if (command_cursor_offset_ == 0 || command_cursor_offset_ != command_length_) {
            return false;
        }
        --command_cursor_offset_;
        --command_length_;
        first_offset = command_cursor_offset_;
        break;
    case Edit::erase: {
        const int trailing_column = command_start_.col + std::max(command_length_, optimistic_cells_.end);
        if (command_cursor_offset_ >= command_length_ ||
            !screen.confirmed_eol({command_start_.row, trailing_column})) {
            return false;
        }
        end_offset = command_length_;
        const auto cursor_position = command_line_.begin() + command_cursor_offset_;
        std::move(cursor_position + 1, command_line_.begin() + command_length_, cursor_position);
        --command_length_;
        break;
    }
    case Edit::left:
        if (command_cursor_offset_ == 0) {
            return false;
        }
        --command_cursor_offset_;
        break;
    case Edit::right:
        if (command_cursor_offset_ == command_length_) {
            return false;
        }
        ++command_cursor_offset_;
        break;
    }
    std::string expected_cells;
    for (int column = first_offset; column < end_offset; ++column) {
        expected_cells.push_back(column < command_length_ ? command_line_[column] : ' ');
        ++pending_cell_edits_[column];
    }
    pending_edits_.push_back(PendingEdit{
        std::move(expected_cells), {command_start_.row, command_start_.col + command_cursor_offset_}, first_offset,
        edit, character, now, now + confirmation_timeout()
    });
    if (has_visible_pending_edits()) {
        paint_row_ = command_start_.row;
    }
    if (first_offset < end_offset) {
        optimistic_cells_.include(first_offset, end_offset);
        if (shell_context_ == ShellContext::editing) {
            mark_command_damage(first_offset, end_offset);
        }
    }
    return true;
}

void ShellOptimisticRender::reconcile(const TerminalModel& screen, char byte) {
    if (echo_length_ == echo_buffer_.size()) {
        suspend();
        return;
    }
    echo_buffer_[echo_length_++] = byte;
    const auto& edit_record = pending_edits_[first_pending_edit_];
    const std::string_view observed(echo_buffer_.data(), echo_length_);
    auto match = EchoMatch::none;
    switch (edit_record.edit) {
    case Edit::insert:
        match = match_echo(observed, {std::string_view(&edit_record.character, 1)});
        break;
    case Edit::backspace:
        match = match_echo(observed, {"\b \b", "\b\x1b[K"});
        break;
    case Edit::erase:
        match = match_echo(observed, {"\x1b[P", "\x1b[1P"});
        break;
    case Edit::left:
        match = match_echo(observed, {"\b", "\x1b[D", "\x1b[1D"});
        break;
    case Edit::right:
        match = match_echo(observed, {"\x1b[C", "\x1b[1C"});
        break;
    }
    if (match == EchoMatch::partial) {
        return;
    }
    if (match == EchoMatch::none || !matches_confirmed_screen(screen, edit_record)) {
        suspend();
    } else {
        const bool first_confirmed_edit = shell_context_ == ShellContext::probing;
        shell_context_ = ShellContext::editing;
        paint_row_ = command_start_.row;
        record_confirmation(edit_record.started_at, Clock::now());
        const int first = edit_record.first_cell_offset;
        const int end = first + static_cast<int>(edit_record.expected_cells.size());
        for (int offset = first; offset < end; ++offset) {
            if (--pending_cell_edits_[offset] == 0) {
                const int col = command_start_.col + offset;
                damage_.mark_paint(command_start_.row, col, col + 1);
            }
        }
        echo_length_ = 0;
        ++first_pending_edit_;
        if (!has_pending_edits()) {
            clear_overlay();
        }
        else if (first_confirmed_edit) {
            mark_command_damage(optimistic_cells_.first, optimistic_cells_.end);
        }
    }
}

bool ShellOptimisticRender::matches_confirmed_screen(const TerminalModel& screen, const PendingEdit& edit_record) const {
    if (screen.confirmed_cursor() != edit_record.expected_cursor) {
        return false;
    }
    int column = command_start_.col + edit_record.first_cell_offset;
    for (char character : edit_record.expected_cells) {
        if (screen.read_confirmed_cell(command_start_.row, column) != Cell::ascii(character)) {
            return false;
        }
        ++column;
    }
    return true;
}

void ShellOptimisticRender::clear_overlay() {
    if (has_visible_pending_edits()) {
        paint_row_ = command_start_.row;
    }
    if (!optimistic_cells_.empty()) {
        std::fill(pending_cell_edits_.begin() + optimistic_cells_.first,
                  pending_cell_edits_.begin() + optimistic_cells_.end, 0);
        mark_command_damage(optimistic_cells_.first, optimistic_cells_.end);
    }
    pending_edits_.clear();
    first_pending_edit_ = 0;
    echo_length_ = 0;
    optimistic_cells_ = {};
}

void ShellOptimisticRender::suspend() {
    if (tracking_line()) {
        clear_overlay();
        shell_context_ = ShellContext::uncertain;
    }
}

void ShellOptimisticRender::leave_prompt() {
    clear_overlay();
    shell_context_ = ShellContext::unrecognised;
    require_confirmed_enter_ = false;
    awaiting_new_line_ = false;
    prompt_erase_prefix_length_.reset();
    ++prompt_generation_;
}

void ShellOptimisticRender::finish_input_line() {
    leave_prompt();
    // Delayed echo from the line just submitted cannot verify the next line.
    awaiting_new_line_ = true;
}

bool ShellOptimisticRender::expire(Clock::time_point now) {
    if (has_pending_edits() && now >= edit_deadline()) {
        const bool visible = has_visible_pending_edits();
        suspend();
        return visible;
    }
    return false;
}

Clock::time_point ShellOptimisticRender::edit_deadline() const {
    return has_pending_edits() ? pending_edits_[first_pending_edit_].confirmation_deadline : Clock::time_point::max();
}

std::chrono::milliseconds ShellOptimisticRender::confirmation_timeout() const {
    // Keep room for a delayed echo without letting an unreliable link extend the
    // wait indefinitely. Only confirmed edits contribute to this history.
    const auto slowest = *std::max_element(recent_confirmation_times_.begin(), recent_confirmation_times_.end());
    const auto timeout = confirmation_timeout_multiplier * slowest + confirmation_timeout_margin;
    return std::clamp(timeout, minimum_confirmation_timeout, maximum_confirmation_timeout);
}

void ShellOptimisticRender::record_confirmation(Clock::time_point started_at, Clock::time_point confirmed_at) {
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(confirmed_at - started_at);
    const auto bounded = std::clamp(elapsed, 0ms, maximum_confirmation_timeout);
    recent_confirmation_times_[next_confirmation_index_] = bounded;
    next_confirmation_index_ = (next_confirmation_index_ + 1) % recent_confirmation_times_.size();
    latest_confirmation_latency_ms_ = static_cast<int>(bounded.count());
}

Clock::time_point ShellOptimisticRender::latency_refresh_deadline() const {
    return latest_confirmation_latency_ms_ == edit_confirmation_latency_ms_
        ? Clock::time_point::max() : next_latency_refresh_;
}

void ShellOptimisticRender::refresh_latency(Clock::time_point now) {
    if (now < latency_refresh_deadline()) {
        return;
    }
    edit_confirmation_latency_ms_ = latest_confirmation_latency_ms_;
    next_latency_refresh_ = now + latency_refresh_interval;
}

bool ShellOptimisticRender::covers(int row, int offset) const {
    return has_visible_pending_edits() && row == command_start_.row &&
           offset >= optimistic_cells_.first && offset < optimistic_cells_.end;
}

bool ShellOptimisticRender::cell_awaits_confirmation(int row, int col) const {
    const int offset = col - command_start_.col;
    return covers(row, offset) && pending_cell_edits_[offset] != 0;
}

std::optional<Cell> ShellOptimisticRender::overlay_cell(int row, int col) const {
    const int offset = col - command_start_.col;
    if (!covers(row, offset)) {
        return std::nullopt;
    }
    return offset < command_length_ ? Cell::ascii(command_line_[offset]) : Cell{};
}

Position ShellOptimisticRender::cursor_or(Position confirmed) const {
    return has_visible_pending_edits()
        ? Position{command_start_.row, command_start_.col + command_cursor_offset_}
        : confirmed;
}

void ShellOptimisticRender::mark_command_damage(int first_offset, int end_offset) {
    damage_.mark_paint(command_start_.row, command_start_.col + first_offset, command_start_.col + end_offset);
}

} // namespace sshf
