#include "session/session.hpp"
#include "transport/local_terminal.hpp"
#include "transport/pty_transport.hpp"

#include <cerrno>
#include <system_error>
#include <unistd.h>

namespace sshf {

namespace {

constexpr auto escape_delay = std::chrono::milliseconds(20);
constexpr auto paste_cancel_delay = std::chrono::milliseconds(250);
constexpr auto notice_duration = std::chrono::seconds(2);
constexpr std::string_view interrupt_key = "\x03";
struct Key {
    std::string_view bytes;
    Edit edit;
};
constexpr std::array edit_sequences{
    Key{"\x1b[D", Edit::left}, Key{"\x1bOD", Edit::left},
    Key{"\x1b[C", Edit::right}, Key{"\x1bOC", Edit::right},
    Key{"\x1b[3~", Edit::erase}
};

} // namespace

void Session::set_notice(std::string_view message, bool use_spare_cells) {
    notice_uses_spare_cells_ = use_spare_cells;
    notice_ = message;
    notice_until_ = Clock::now() + notice_duration;
}

void Session::clear_notice() {
    notice_.clear();
    notice_until_ = Clock::time_point::max();
    notice_uses_spare_cells_ = false;
}

void Session::update_paste_progress(Clock::time_point now) {
    if (!paste_progress_) {
        return;
    }
    if (now >= paste_progress_->display_until) {
        paste_progress_.reset();
    } else if (paste_progress_->display_until == Clock::time_point::max() &&
               transport_.written() >= paste_progress_->end) {
        paste_progress_->display_until = now + notice_duration;
    }
}

bool Session::status_uses_spare_cells() const {
    if (held_enter_) {
        return false;
    }
    if (paste_.active()) {
        return true;
    }
    if (!notice_.empty()) {
        return notice_uses_spare_cells_;
    }
    return paste_progress_.has_value();
}

std::string_view Session::status() {
    if (held_enter_) {
        return "[Enter held. Press Ctrl+C to cancel.]";
    }
    if (paste_.active()) {
        switch (paste_.rejection()) {
        case PasteRejection::too_large:
            return "[Paste exceeds 4 MiB. Discarding...]";
        case PasteRejection::control_character:
            return "[Invalid paste. Discarding...]";
        case PasteRejection::none:
            return "[Capturing paste...]";
        }
    }
    if (!notice_.empty()) {
        return notice_;
    }
    if (paste_progress_) {
        const auto& progress = *paste_progress_;
        const auto written = transport_.written();
        if (written >= progress.end) {
            return progress.remote_screen_changed ? "Written to Terminal"
                                                  : "Written to Terminal | Waiting for remote";
        }
        if (pending_input_.queued_byte_offset() <= progress.start) {
            return "[Paste queued]";
        }
        const auto paste_bytes_written = written > progress.start ? written - progress.start : 0;
        const auto percent_written = 100 * paste_bytes_written / (progress.end - progress.start);
        paste_status_buffer_ = "[Writing paste ";
        paste_status_buffer_ += std::to_string(percent_written);
        paste_status_buffer_ += "% | Later keys wait]";
        return paste_status_buffer_;
    }
    if (!pending_input_.can_accept_keyboard_read()) {
        return "[Input paused for transport capacity]";
    }
    return {};
}

void Session::read_local_input() {
    ByteChunk input;
    const ssize_t count = read(local_terminal_.descriptor(), input.data.data(), input.data.size());
    if (count == -1 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
        return;
    }
    if (count <= 0) {
        throw std::system_error(count == -1 ? errno : EIO, std::generic_category(), "read local terminal");
    }
    const std::string_view bytes(input.data.data(), static_cast<std::size_t>(count));
    if (!terminal_) {
        pending_input_.append(bytes);
        return;
    }
    const auto now = Clock::now();
    // The terminal sends paste and keyboard bytes on the same stream.
    // Require a quiet gap and a standalone Ctrl+C before leaving capture.
    if (paste_.active() && bytes == interrupt_key && now >= last_paste_input_ + paste_cancel_delay) {
        while (tcflush(local_terminal_.descriptor(), TCIFLUSH) == -1 && errno == EINTR) {}
        paste_.cancel();
        accept_input(bytes, now);
        return;
    }
    for (char byte : bytes) {
        decode_input_byte(byte, now);
    }
    if (paste_.active()) {
        last_paste_input_ = Clock::now();
    }
}

void Session::decode_input_byte(char byte, Clock::time_point now) {
    if (paste_.active()) {
        if (paste_.read(byte)) {
            finish_paste();
        }
    } else if (byte == interrupt_key.front()) {
        escape_sequence_length_ = 0;
        input_deadline_ = Clock::time_point::max();
        accept_input(interrupt_key, now);
    } else if (escape_sequence_length_ != 0 || byte == '\x1b') {
        decode_escape_byte(byte, now);
    } else {
        const auto value = static_cast<unsigned char>(byte);
        std::optional<Edit> edit;
        if (value >= 0x20 && value <= 0x7e) {
            edit = Edit::insert;
        }
        if (byte == '\b' || value == 0x7f) {
            edit = Edit::backspace;
        }
        accept_input(std::string_view(&byte, 1), now, edit);
    }
}

void Session::decode_escape_byte(char byte, Clock::time_point now) {
    escape_sequence_[escape_sequence_length_++] = byte;
    const std::string_view observed(escape_sequence_.data(), escape_sequence_length_);
    if (observed == paste_begin) {
        escape_sequence_length_ = 0;
        input_deadline_ = Clock::time_point::max();
        paste_.start(terminal_->bracketed_paste());
        return;
    }
    if (observed.size() == 1) {
        paste_start_generation_ = terminal_->paste_context_generation();
    }
    const bool paste_prefix = paste_begin.starts_with(observed);
    bool edit_prefix = false;
    for (const Key& key : edit_sequences) {
        if (observed == key.bytes) {
            escape_sequence_length_ = 0;
            input_deadline_ = Clock::time_point::max();
            accept_input(observed, now, key.edit);
            return;
        }
        edit_prefix |= key.bytes.starts_with(observed);
    }
    if (paste_prefix || edit_prefix) {
        // After ESC [, wait for the paste opener to complete or diverge.
        const bool split_opener = paste_prefix && observed.size() > 1;
        input_deadline_ = split_opener ? Clock::time_point::max() : now + escape_delay;
        return;
    }
    // A nonmatching byte may be a new key (including Enter or another ESC).
    escape_sequence_length_ = 0;
    input_deadline_ = Clock::time_point::max();
    accept_input(observed.substr(0, observed.size() - 1), now);
    decode_input_byte(byte, now);
}

void Session::expire_input_prefix(Clock::time_point now) {
    if (now < input_deadline_) {
        return;
    }
    if (escape_sequence_length_ != 0) {
        accept_input(std::string_view(escape_sequence_.data(), escape_sequence_length_), now);
    }
    escape_sequence_length_ = 0;
    input_deadline_ = Clock::time_point::max();
}

void Session::accept_input(std::string_view bytes, Clock::time_point now, std::optional<Edit> edit) {
    if (bytes.empty()) {
        return;
    }
    if (bytes == interrupt_key) {
        held_enter_.reset();
        terminal_->finish_input_line();
        pending_input_.append(bytes);
        return;
    }
    if (held_enter_) {
        set_notice("[Input rejected while Enter was held]");
        return;
    }

    if (bytes == "\r" || bytes == "\n") {
        if (terminal_->should_hold_enter() && terminal_->shell_context() != ShellContext::uncertain) {
            held_enter_ = HeldEnter{bytes.front(), terminal_->prompt_generation(), pending_input_.end_byte_offset(), {}};
        } else {
            terminal_->finish_input_line();
            pending_input_.append(bytes);
        }
        return;
    }
    pending_input_.append(bytes);
    if (!edit || !terminal_->apply_optimistic_edit(*edit, bytes.front(), now)) {
        terminal_->suspend_optimistic_render();
    }
}

void Session::finish_paste() {
    if (paste_.rejection() == PasteRejection::too_large) {
        set_notice("[Paste rejected. Limit is 4 MiB of text]", true);
        return;
    }
    if (paste_.rejection() == PasteRejection::control_character) {
        set_notice("[Paste rejected. Unsupported control character]", true);
        return;
    }
    if (held_enter_) {
        set_notice("[Paste rejected while Enter is held]");
        return;
    }
    if (paste_start_generation_ != terminal_->paste_context_generation()) {
        set_notice("[Paste rejected. Remote editing context changed]", true);
        return;
    }
    if (paste_.multiline() && !paste_.bracketed()) {
        set_notice("[Multiline paste rejected. Remote bracketed paste is off]", true);
        return;
    }
    if (paste_.empty()) {
        return;
    }

    if (paste_.bracketed()) {

        paste_.payload().append(paste_end);

    }
    const auto paste_start = pending_input_.end_byte_offset();
    if (!pending_input_.append_paste(paste_.payload())) {
        set_notice("[Paste rejected. Pending input is full]", true);
        return;
    }
    clear_notice();
    terminal_->suspend_optimistic_render();
    paste_progress_ = PasteProgress{paste_start, pending_input_.end_byte_offset()};
}

void Session::try_release_enter() {
    if (submitted_prompt_generation_ && terminal_->prompt_generation() != *submitted_prompt_generation_) {
        submitted_prompt_generation_.reset();
    }
    if (!held_enter_) {
        return;
    }
    if (terminal_->prompt_generation() != held_enter_->prompt_generation) {
        held_enter_.reset();
        set_notice("[Held Enter cancelled. Shell context changed]");
    } else if (terminal_->shell_context() != ShellContext::uncertain && !terminal_->has_pending_edits() &&
               transport_.written() >= held_enter_->preceding_input_end) {
        // Drain observations already admitted at the release decision. A fixed
        // watermark allows later traffic to arrive without starving this gate.
        if (!held_enter_->required_output_chunks) {
            held_enter_->required_output_chunks = processed_output_chunks_ + transport_.incoming_chunks();
        }
        if (processed_output_chunks_ >= *held_enter_->required_output_chunks) {
            release_enter(held_enter_->byte);
        }
    }
}

void Session::release_enter(char byte) {
    pending_input_.append(std::string_view(&byte, 1));
    terminal_->finish_input_line();
    held_enter_.reset();
    submitted_prompt_generation_ = terminal_->prompt_generation();
}

} // namespace sshf
