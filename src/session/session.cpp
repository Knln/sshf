#include "session/session.hpp"
#include "transport/local_terminal.hpp"
#include "transport/pty_transport.hpp"
#include "transport/session_signals.hpp"
#include "transport/ssh_process.hpp"
#include "transport/wakeup_pipe.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <limits>
#include <poll.h>
#include <system_error>
#include <unistd.h>

namespace sshf {

namespace {

constexpr auto drain_timeout = std::chrono::seconds(2);
constexpr auto output_batch_duration = std::chrono::milliseconds(2);
constexpr int output_batch_chunks = 8;

int poll_timeout(Clock::time_point deadline) {
    if (deadline == Clock::time_point::max()) {
        return -1;
    }
    const auto delay = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
    return static_cast<int>(std::clamp<std::int64_t>(delay.count(), 0, std::numeric_limits<int>::max()));
}

} // namespace

bool Session::has_pending_display_output() const {
    return painter_ ? painter_->has_pending_output() : native_output_offset_ < native_output_.size;
}

void Session::receive_remote_output() {
    if (!terminal_) {
        if (!has_pending_display_output() && transport_.receive(native_output_)) {
            native_output_offset_ = 0;
        }
        return;
    }
    ByteChunk chunk;
    // Bound remote work so local input gets another turn.
    const auto output_batch_deadline = Clock::now() + output_batch_duration;
    int count = 0;
    for (; count < output_batch_chunks && Clock::now() < output_batch_deadline && transport_.receive(chunk); ++count) {
        if (terminal_->expire_edits(Clock::now())) {
            set_notice("[Edit confirmation timed out]");
        }
        const auto previous_screen_revision = terminal_->remote_screen_revision();
        terminal_->feed_remote_chunk(chunk.bytes());
        if (paste_progress_ && transport_.written() >= paste_progress_->end &&
            terminal_->remote_screen_revision() != previous_screen_revision) {
            paste_progress_->remote_screen_changed = true;
        }
        ++processed_output_chunks_; // used for enter execution tracking
        if (terminal_->reply_overflow()) {
            throw std::runtime_error("terminal reply capacity exhausted");
        }
        // in band terminal reply back to the spsc input queue
        if (!terminal_->replies().empty()) {
            if (!ssh_process_.exited() && transport_.write_error() == 0 && !transport_.reader_finished()) {
                pending_input_.append(terminal_->replies());
            }
            terminal_->clear_replies();
        }
    }
    if (count != 0) {
        terminal_->commit_remote_damage();
        remote_paint_.received_output();
    }
}

void Session::flush_local_output(bool draining) {
    if (painter_) {
        const auto now = Clock::now();
        update_paste_progress(now);
        terminal_->refresh_latency(now);
        const auto placement = status_uses_spare_cells()
            ? ScreenPainter::StatusPlacement::spare_cells
            : ScreenPainter::StatusPlacement::bottom_row;
        const auto message = status();
        const auto latency_ms = terminal_->edit_confirmation_latency_ms();
        const bool immediate = draining || painter_->needs_screen_reset() || painter_->has_unpainted_damage() ||
                               terminal_->optimistic_paint_row() || message != painted_status_ ||
                               placement != painted_status_placement_ || latency_ms != painted_latency_ms_;
        if (!painter_->has_pending_output() && remote_paint_.ready(now, immediate)) {
            painter_->prepare(*terminal_, message, placement);
            painted_status_ = message;
            painted_status_placement_ = placement;
            painted_latency_ms_ = latency_ms;
            remote_paint_.prepared(now, painter_->has_pending_output());
        }
        painter_->flush(local_terminal_.descriptor());
        return;
    }
    if (!has_pending_display_output()) {
        return;
    }
    const auto remaining = native_output_.bytes().subspan(native_output_offset_);
    const ssize_t count = write(local_terminal_.descriptor(), remaining.data(), remaining.size());
    if (count > 0) {
        native_output_offset_ += static_cast<std::size_t>(count);
    } else if (count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
        throw std::system_error(count < 0 ? errno : EIO, std::generic_category(), "write local terminal");
    }
}

void Session::event_loop(SessionResult& result) {
    auto drain_deadline = Clock::time_point::max();
    if (terminal_) {
        flush_local_output();
    }
    // reactor pattern on a single event loop thread w/ exclusive ownership of the terminal
    for (;;) {
        const auto now = Clock::now();
        if (const int signal = SessionSignals::termination(); signal != 0) {
            result.code = 128 + signal;
            break;
        }
        // non-blocking pipe buffer for main event loop for pending work
        event_wakeup_.drain();
        ssh_process_.poll_exit();
        if (const int error = transport_.take_resize_error(); error != 0) {
            result.resize_error = error;
        }
        if (SessionSignals::take_resize()) {
            const auto size = local_terminal_.size();
            if (terminal_) {
                terminal_->resize(size.ws_row, size.ws_col);
                painter_->resize(size.ws_row, size.ws_col);
            }
            transport_.resize(size); // Propagates resizing to underlying ssh session
        }

        // Bound the graceful shutdown to a set time limit
        const bool closing = ssh_process_.exited() || transport_.reader_finished() ||
                             transport_.write_error() != 0;
        if (closing && drain_deadline == Clock::time_point::max()) {
            drain_deadline = now + drain_timeout;
        }

        if (!closing && pending_input_.can_accept_keyboard_read()) {
            read_local_input();
        }

        if (terminal_) {
            if (!closing) {
                expire_input_prefix(now);
            }
            if (terminal_->expire_edits(now)) {
                set_notice("[Edit confirmation timed out]");
            }
            if (now >= notice_until_) {
                clear_notice();
            }
        }

        // First paint local edits, then consume a bounded remote batch of data. If the
        // outer terminal stalls, a partial frame stays in flight and unread across polls.
        // Allows prioritisation of local edits.
        if (terminal_) {
            flush_local_output(closing);
        }
        receive_remote_output();

        // Deliberately delay the execution of "enter" key as local and remote reconciliation
        if (terminal_ && !closing && transport_.write_error() == 0 &&
            !transport_.reader_finished()) {
            try_release_enter();
        }
        const bool had_pending_display_output = has_pending_display_output();
        flush_local_output(closing);
        const bool painter_ready_for_more_work = painter_ && !has_pending_display_output();
        const bool screen_needs_more_paint =
            painter_ && (had_pending_display_output || painter_->has_unpainted_damage());
        const bool has_more_paint_work = painter_ready_for_more_work && screen_needs_more_paint;
        const bool has_more_input_to_send = !closing && pending_input_.pump(transport_);

        if (closing && transport_.reader_finished() && !transport_.has_input() &&
            !has_pending_display_output() && !has_more_paint_work && ssh_process_.exited()) {
            result.code = ssh_process_.exit_code();
            break;
        }
        // Defence against indefinite shutdowns
        if (now >= drain_deadline) {
            result.session_drain_expired = true;
            break;
        }
        auto deadline = drain_deadline;
        if (terminal_) {
            deadline = std::min({deadline, notice_until_, terminal_->edit_deadline(), terminal_->latency_refresh_deadline()});
            if (paste_progress_) {
                deadline = std::min(deadline, paste_progress_->display_until);
            }
            if (!closing) {
                deadline = std::min(deadline, input_deadline_);
            }
            if (!has_pending_display_output()) {
                deadline = std::min(deadline, remote_paint_.deadline());
            }
        }

        const bool has_more_remote_output = transport_.has_input() && (terminal_ || !has_pending_display_output());
        short events = 0;
        if (!closing && pending_input_.can_accept_keyboard_read()) {
            events |= POLLIN;
        }
        if (has_pending_display_output()) {
            events |= POLLOUT;
        }

        // park the event loop until fds are "ready" or more work is available
        std::array ready{pollfd{events != 0 ? local_terminal_.descriptor() : -1, events, 0},
                         pollfd{event_wakeup_.descriptor(), POLLIN, 0}};
        const int timeout = has_more_input_to_send || has_more_remote_output || has_more_paint_work ? 0 : poll_timeout(deadline);
        if (poll(ready.data(), ready.size(), timeout) == -1 && errno != EINTR) {
            throw std::system_error(errno, std::generic_category(), "poll session");
        }
        if (ready[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            throw std::runtime_error("local terminal disconnected");
        }
    }
}

SessionResult Session::run() {
    SessionResult result;
    try {
        event_loop(result);
    } catch (const std::exception& error) {
        result.failure = error.what();
    }
    transport_.stop();
    transport_.join();
    result.read_error = transport_.read_error();
    result.write_error = transport_.write_error();
    result.unwritten = pending_input_.incomplete(transport_.written()) || escape_sequence_length_ != 0;
    if (paste_.active()) {
        result.unwritten = true;
    }
    result.interrupted_paste = pending_input_.paste_interrupted(transport_.written());
    result.enter_cancelled = held_enter_.has_value();
    if (result.code == 0 && (result.read_error || result.write_error || result.unwritten)) {
        result.code = 1;
    }
    result.submission_uncertain = submitted_prompt_generation_.has_value() && result.code != 0;
    return result;
}

} // namespace sshf
