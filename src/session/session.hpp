#pragma once

#include "clock.hpp"
#include "session/options.hpp"
#include "session/remote_paint_schedule.hpp"
#include "session/pending_input.hpp"
#include "session/bracketed_paste.hpp"
#include "session/paste_protocol.hpp"
#include "transport/byte_chunk.hpp"
#include "terminal/terminal_model.hpp"
#include "terminal/screen_painter.hpp"

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <sys/ioctl.h>

namespace sshf {

class LocalTerminal;
class PtyTransport;
class SshProcess;
class WakeupPipe;

struct HeldEnter {
    char byte;
    std::size_t prompt_generation;
    std::size_t preceding_input_end;
    std::optional<std::size_t> required_output_chunks;
};

struct SessionResult {
    int code = 1;
    std::string failure;
    int read_error = 0;
    int write_error = 0;
    int resize_error = 0;
    bool session_drain_expired = false;
    bool unwritten = false;
    bool interrupted_paste = false;
    bool submission_uncertain = false;
    bool enter_cancelled = false;
};

class Session {
public:
    Session(const SessionOptions& options, LocalTerminal& local, SshProcess& ssh_process,
            PtyTransport& transport, const WakeupPipe& wakeup, winsize size)
        : local_terminal_(local), ssh_process_(ssh_process), transport_(transport), event_wakeup_(wakeup) {
        if (!options.native) {
            terminal_.emplace(size.ws_row, size.ws_col, true);
            painter_.emplace(size.ws_row, size.ws_col);
        }
    }

    SessionResult run();

private:
    void event_loop(SessionResult& result);
    void read_local_input();
    void decode_input_byte(char byte, Clock::time_point now);
    void decode_escape_byte(char byte, Clock::time_point now);
    void expire_input_prefix(Clock::time_point now);
    void accept_input(std::string_view bytes, Clock::time_point now, std::optional<Edit> edit = {});
    void finish_paste();
    void try_release_enter();
    void release_enter(char byte);
    void receive_remote_output();
    void update_paste_progress(Clock::time_point now);
    void flush_local_output(bool draining = false);
    bool has_pending_display_output() const;
    void set_notice(std::string_view message, bool use_spare_cells = false);
    void clear_notice();
    std::string_view status();
    bool status_uses_spare_cells() const;

    LocalTerminal& local_terminal_;
    SshProcess& ssh_process_;
    PtyTransport& transport_;
    const WakeupPipe& event_wakeup_;
    std::optional<TerminalModel> terminal_;
    std::optional<ScreenPainter> painter_;
    RemotePaintSchedule remote_paint_;
    std::string painted_status_;
    ScreenPainter::StatusPlacement painted_status_placement_ = ScreenPainter::StatusPlacement::bottom_row;
    int painted_latency_ms_ = -1;
    PendingInput pending_input_;
    BracketedPaste paste_;
    Clock::time_point last_paste_input_ = Clock::time_point::min();
    std::size_t paste_start_generation_ = 0;
    std::size_t processed_output_chunks_ = 0;
    ByteChunk native_output_;
    std::size_t native_output_offset_ = 0;
    std::optional<HeldEnter> held_enter_;
    std::optional<std::size_t> submitted_prompt_generation_;
    std::string notice_;
    bool notice_uses_spare_cells_ = false;
    Clock::time_point notice_until_ = Clock::time_point::max();
    struct PasteProgress {
        std::size_t start;
        std::size_t end;
        Clock::time_point display_until = Clock::time_point::max();
        bool remote_screen_changed = false;
    };
    std::optional<PasteProgress> paste_progress_;
    std::string paste_status_buffer_;
    Clock::time_point input_deadline_ = Clock::time_point::max();
    std::array<char, paste_begin.size()> escape_sequence_{};
    std::size_t escape_sequence_length_ = 0;
};

} // namespace sshf
