#include "session/remote_paint_schedule.hpp"
#include "terminal/cell_attributes.hpp"
#include "terminal/modes.hpp"
#include "terminal/terminal_model.hpp"
#include "terminal/screen_painter.hpp"
#include "transport/file_descriptor.hpp"

#include <cerrno>
#include <cstdio>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

#include <fcntl.h>
#include <unistd.h>

namespace {

using namespace sshf;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void feed(TerminalModel& terminal, std::string_view bytes) {
    terminal.feed({bytes.data(), bytes.size()});
}

void fragmented_output_matches_contiguous_output() {
    TerminalModel whole(4, 16, false);
    TerminalModel split(4, 16, false);
    constexpr std::string_view sequence =
        "\x1b[1;34mA\xcc\x81\xe7\x95\x8c\x1b[0m"
        "\x1b[?1049hALT\x1b[?1049l\x1b[3;2H#\x1b[?2004h";
    feed(whole, sequence);
    for (const char byte : sequence) feed(split, std::string_view(&byte, 1));
    require(split.cursor() == whole.cursor(), "fragmented cursor differs");
    for (int row = 0; row < whole.rows(); ++row) {
        for (int col = 0; col < whole.cols(); ++col) {
            require(split.display_cell(row, col) == whole.display_cell(row, col), "fragmented screen differs");
        }
    }
    require(whole.display_cell(0, 0).characters[1] == 0x301, "combining mark missing");
    require(whole.display_cell(0, 1).width == 2 && whole.display_cell(0, 2).width == 0, "wide glyph not represented");
    require(!whole.alternate_screen() && whole.bracketed_paste(), "terminal mode mismatch");

    whole.resize(5, 20);
    require(whole.rows() == 5 && whole.cols() == 20, "resize did not apply");
}

void batched_remote_damage_matches_synchronous_feed() {
    TerminalModel synchronous(6, 48, true);
    TerminalModel batched(6, 48, true);
    const auto compare_batch = [&](std::initializer_list<std::string_view> chunks) {
        for (auto* model : {&synchronous, &batched}) {
            for (auto& row : model->dirty_paint_rows()) row = {};
        }
        for (const auto chunk : chunks) {
            feed(synchronous, chunk);
            batched.feed_remote_chunk({chunk.data(), chunk.size()});
            require(synchronous.remote_screen_revision() == batched.remote_screen_revision(),
                    "batch hid remote damage from the session");
        }
        batched.commit_remote_damage();
        for (int row = 0; row < synchronous.rows(); ++row) {
            const auto expected = synchronous.dirty_paint_rows()[row];
            const auto actual = batched.dirty_paint_rows()[row];
            require(expected.first == actual.first && expected.end == actual.end, "batch paint damage differs");
            for (int col = 0; col < synchronous.cols(); ++col) {
                require(synchronous.display_cell(row, col) == batched.display_cell(row, col),
                        "batch cell differs");
            }
        }
        require(synchronous.cursor() == batched.cursor() && synchronous.modes() == batched.modes() &&
                synchronous.replies() == batched.replies() &&
                synchronous.prompt_generation() == batched.prompt_generation() &&
                synchronous.shell_context() == batched.shell_context() &&
                synchronous.has_pending_edits() == batched.has_pending_edits(),
                "batch changed terminal or shell state");
    };

    compare_batch({"\x1b[1;1Hold", "\x1b[1;1Hnew\x1b[?2004h\x1b[6n",
                   "\x1b[2;1H$ \x1b]133;B;", "sshf=1\a"});
    for (auto* model : {&synchronous, &batched}) {
        const auto revision = model->remote_screen_revision();
        require(model->apply_optimistic_edit(Edit::insert, 'a', Clock::now()) &&
                model->apply_optimistic_edit(Edit::insert, 'b', Clock::now()), "missing optimistic edits");
        require(revision == model->remote_screen_revision(), "local edit changed remote revision");
    }
    compare_batch({"a", "x"});
}

void readline_prompt_erase_keeps_optimistic_edits_enabled() {
    TerminalModel terminal(4, 24, true);
    feed(terminal, "$ \x1b]133;B;sshf=1\a\x1b");
    feed(terminal, "[");
    feed(terminal, "K");
    require(terminal.apply_optimistic_edit(Edit::insert, 'p', Clock::now()),
            "Readline prompt erase disabled optimistic rendering");
    require(terminal.display_cell(0, 2) == Cell::ascii('p'), "edit was not shown before echo");
    feed(terminal, "p");
    require(!terminal.has_pending_edits(), "echo did not reconcile after prompt erase");

    feed(terminal, "\r\n$ \x1b]133;B;sshf=1\a\x1b[2J");
    require(terminal.shell_context() == ShellContext::uncertain, "other prompt escapes must suspend edits");
}

void unmarked_line_waits_for_verified_echo() {
    TerminalModel terminal(4, 24, true);
    const auto now = Clock::now();
    feed(terminal, "$ ");
    require(terminal.apply_optimistic_edit(Edit::insert, 'a', now) &&
            terminal.apply_optimistic_edit(Edit::insert, 'b', now), "could not track first unmarked edits");
    require(!terminal.should_hold_enter() && terminal.cursor().position == Position{0, 2} &&
            terminal.display_cell(0, 2) == Cell{} && !terminal.cell_awaits_confirmation(0, 2),
            "unverified edits changed the display or held Enter");
    feed(terminal, "a");
    require(terminal.display_cell(0, 2) == Cell::ascii('a') &&
            terminal.display_cell(0, 3) == Cell::ascii('b') && terminal.cell_awaits_confirmation(0, 3),
            "confirmed echo did not enable optimistic render for the remaining edits");
    feed(terminal, "x");
    require(!terminal.should_hold_enter() && terminal.display_cell(0, 3) == Cell::ascii('x') &&
            !terminal.has_pending_edits(), "unmarked echo mismatch did not fall back to the remote screen");

    terminal.finish_input_line();
    feed(terminal, "b");
    require(!terminal.apply_optimistic_edit(Edit::insert, 'b', now),
            "a late echo from the submitted line could verify the next line");

    feed(terminal, "\r\n$ ");
    require(terminal.apply_optimistic_edit(Edit::insert, 'b', now) && !terminal.cell_awaits_confirmation(1, 2),
            "new unmarked line did not start a fresh echo check");

    feed(terminal, "\r\n$ \x1b]133;B\x1b\\");
    require(terminal.apply_optimistic_edit(Edit::insert, 'c', now) && terminal.cell_awaits_confirmation(2, 2),
            "standard prompt marker did not enable first-key prediction");
}

void optimistic_edits_confirm_or_fall_back() {
    TerminalModel terminal(4, 24, true);
    const auto now = Clock::now();
    feed(terminal, "$ \x1b]133;B;sshf=");
    feed(terminal, "1\a");
    require(terminal.shell_context() == ShellContext::editing, "explicit prompt was not recognised");
    require(terminal.apply_optimistic_edit(Edit::insert, 'a', now) && terminal.apply_optimistic_edit(Edit::insert, 'b', now),
            "append pending edit failed");
    require(terminal.display_cell(0, 3) == Cell::ascii('b'), "optimistic input missing");

    feed(terminal, "a");
    require(terminal.has_pending_edits(), "second pending edit retired early");
    feed(terminal, "b");
    require(!terminal.has_pending_edits() && terminal.shell_context() == ShellContext::editing,
            "matching input did not reconcile");

    require(terminal.apply_optimistic_edit(Edit::backspace, '\x7f', now), "backspace pending edit failed");
    feed(terminal, "\b ");
    require(terminal.has_pending_edits(), "partial backspace confirmation retired early");
    feed(terminal, "\b");
    require(!terminal.has_pending_edits() && terminal.display_cell(0, 3) == Cell{}, "backspace failed to reconcile");

    require(terminal.apply_optimistic_edit(Edit::insert, 'z', now), "third append pending edit failed");
    feed(terminal, "x");
    require(terminal.shell_context() == ShellContext::uncertain && !terminal.has_pending_edits() &&
            terminal.display_cell(0, 3) == Cell::ascii('x'), "mismatch did not restore confirmed state");
    feed(terminal, "\r\n$ \x1b]133;B;sshf=1\a");
    require(terminal.apply_optimistic_edit(Edit::insert, 't', now), "fresh prompt did not restore pending edit");
    require(terminal.expire_edits(terminal.edit_deadline()), "pending edit did not expire");
    require(terminal.display_cell(1, 2) == Cell{}, "expired pending edit remained visible");
}

void cursor_edits_confirm() {
    TerminalModel terminal(4, 24, true);
    const auto now = Clock::now();
    feed(terminal, "$ \x1b]133;B;sshf=1\a");
    for (char character : std::string_view("abc")) {
        require(terminal.apply_optimistic_edit(Edit::insert, character, now), "append was rejected");
    }
    feed(terminal, "abc");
    require(terminal.apply_optimistic_edit(Edit::left, 0, now), "left movement was rejected");
    feed(terminal, "\b");
    require(terminal.apply_optimistic_edit(Edit::left, 0, now), "second left movement was rejected");
    feed(terminal, "\x1b[D");
    require(terminal.apply_optimistic_edit(Edit::erase, 0, now), "forward deletion was rejected");
    feed(terminal, "\x1b[P");
    require(terminal.display_cell(0, 2) == Cell::ascii('a') && terminal.display_cell(0, 3) == Cell::ascii('c'),
            "deletion did not shift the suffix");
    require(terminal.apply_optimistic_edit(Edit::right, 0, now), "right movement was rejected");
    feed(terminal, "\x1b[C");
    require(!terminal.has_pending_edits() && terminal.cursor().position == Position{0, 4},
            "cursor movement did not reconcile");
}

void painter_underlines_only_unconfirmed_cells() {
    TerminalModel terminal(4, 12, true);
    TerminalModel display(4, 12, false);
    ScreenPainter painter(4, 12);
    std::unique_ptr<FILE, decltype(&std::fclose)> sink(std::tmpfile(), std::fclose);
    require(sink != nullptr, "could not capture terminal paint");
    const int fd = fileno(sink.get());
    off_t consumed = 0;
    auto paint = [&] {
        painter.prepare(terminal, {});
        require(painter.has_pending_output(), "expected a paint frame");
        while (painter.has_pending_output()) painter.flush(fd);
        char bytes[128];
        ssize_t count;
        while ((count = pread(fd, bytes, sizeof(bytes), consumed)) > 0) {
            display.feed({bytes, static_cast<std::size_t>(count)});
            consumed += count;
        }
        require(count == 0, "could not read captured paint");
    };

    feed(terminal, "$ \x1b]133;B;sshf=1\a");
    paint();
    const auto now = Clock::now();
    require(terminal.apply_optimistic_edit(Edit::insert, 'x', now), "first edit was rejected");
    require(terminal.apply_optimistic_edit(Edit::insert, 'y', now), "second edit was rejected");
    paint();
    Cell pending_x = Cell::ascii('x');
    pending_x.attributes = VTERM_UNDERLINE_SINGLE << underline_shift;
    Cell pending_y = Cell::ascii('y');
    pending_y.attributes = pending_x.attributes;
    require(display.display_cell(0, 2) == pending_x && display.display_cell(0, 3) == pending_y,
            "local edits were not underlined before echo");

    feed(terminal, "x");
    paint();
    require(display.display_cell(0, 2) == Cell::ascii('x') && display.display_cell(0, 3) == pending_y,
            "partial confirmation did not clear only the confirmed underline");
    require(display.cursor() == terminal.cursor(), "partial confirmation moved the displayed cursor");

    feed(terminal, "y");
    paint();
    require(display.display_cell(0, 3) == Cell::ascii('y'), "final confirmation left its underline");
    painter.prepare(terminal, {});
    require(!painter.has_pending_output(), "settled prompt triggered a repaint");

    require(terminal.apply_optimistic_edit(Edit::insert, 'a', now), "overlapping insert was rejected");
    require(terminal.apply_optimistic_edit(Edit::backspace, 0, now), "overlapping backspace was rejected");
    feed(terminal, "a");
    require(terminal.cell_awaits_confirmation(0, 4), "confirmation cleared a newer edit at the same cell");
    feed(terminal, "!");
    require(!terminal.cell_awaits_confirmation(0, 4), "mismatch left speculative styling in place");
}

void reconciliation_only_dirties_the_edited_suffix() {
    TerminalModel terminal(4, 300, true);
    const auto now = Clock::now();
    feed(terminal, "$ \x1b]133;B;sshf=1\a");
    std::string command(225, 'a');
    for (char byte : command) {
        require(terminal.apply_optimistic_edit(Edit::insert, byte, now), "prefix edit was rejected");
        feed(terminal, std::string_view(&byte, 1));
    }
    auto damage = terminal.dirty_paint_rows();
    damage[0] = {};
    const int suffix_column = terminal.cursor().position.col;
    require(terminal.apply_optimistic_edit(Edit::insert, 'x', now), "suffix edit was rejected");
    feed(terminal, "x");
    require(!terminal.has_pending_edits() && terminal.display_cell(0, suffix_column) == Cell::ascii('x'),
            "suffix echo did not reconcile");
    require(damage[0].first == suffix_column - 1 && damage[0].end <= suffix_column + 2,
            "matching suffix echo dirtied the settled prefix");
}

void pending_edits_survive_compaction_and_reject_a_mismatch() {
    TerminalModel terminal(4, 300, true);
    const auto now = Clock::now();
    feed(terminal, "$ \x1b]133;B;sshf=1\x1b");
    feed(terminal, "\\");
    std::string first_batch(128, 'a');
    for (char byte : first_batch) {
        require(terminal.apply_optimistic_edit(Edit::insert, byte, now), "pending edit rejected below capacity");
    }
    require(!terminal.apply_optimistic_edit(Edit::insert, 'x', now), "pending capacity was exceeded");
    feed(terminal, std::string_view(first_batch).substr(0, 64));
    for (int i = 0; i < 64; ++i) {
        require(terminal.apply_optimistic_edit(Edit::insert, 'b', now), "confirmed prefix did not free capacity");
    }
    feed(terminal, std::string_view(first_batch).substr(64));
    feed(terminal, "bz");
    require(!terminal.has_pending_edits() && terminal.shell_context() == ShellContext::uncertain,
            "unexpected echo did not discard the outstanding suffix");
    require(terminal.cursor().position == Position{0, 132}, "rollback did not restore the confirmed cursor");
    require(terminal.display_cell(0, 130) == Cell::ascii('b') &&
            terminal.display_cell(0, 131) == Cell::ascii('z') && terminal.display_cell(0, 132) == Cell{},
            "rollback did not preserve only the confirmed cells");
}

void alternate_screen_invalidates_pending_edits() {
    TerminalModel terminal(4, 24, true);
    const auto now = Clock::now();
    feed(terminal, "$ \x1b]133;B;sshf=1\a");
    require(terminal.apply_optimistic_edit(Edit::insert, 'a', now), "first edit was rejected");
    feed(terminal, "a");
    require(terminal.apply_optimistic_edit(Edit::insert, 'b', now), "second edit was rejected");
    feed(terminal, "\x1b[?104");
    feed(terminal, "9h\x1b[Halt\x1b]133;B;sshf=1\a");
    require(terminal.alternate_screen() && !terminal.has_pending_edits(), "alternate screen retained pending edits");
    require(!terminal.apply_optimistic_edit(Edit::insert, 'x', now), "alternate screen accepted a local edit");
    feed(terminal, "\x1b[?1049l");
    require(!terminal.alternate_screen() && terminal.cursor().position == Position{0, 3},
            "return from alternate screen did not restore the primary cursor");
    require(terminal.display_cell(0, 2) == Cell::ascii('a') && terminal.display_cell(0, 3) == Cell{},
            "return from alternate screen restored an unconfirmed edit");
}

void cancelling_before_echo_restores_screen() {
    TerminalModel terminal(4, 24, true);
    feed(terminal, "$ \x1b]133;B;sshf=1\a");
    const auto now = Clock::now();
    require(terminal.apply_optimistic_edit(Edit::insert, 'a', now), "first edit was rejected");
    require(terminal.apply_optimistic_edit(Edit::insert, 'b', now), "second edit was rejected");
    feed(terminal, "a");
    auto dirty_rows = terminal.dirty_paint_rows();
    dirty_rows[0] = {};
    const auto remote_revision = terminal.remote_screen_revision();
    terminal.finish_input_line();
    require(dirty_rows[0].first <= 3 && dirty_rows[0].end > 3,
            "removing the overlay did not schedule a repaint");
    require(terminal.remote_screen_revision() == remote_revision,
            "removing the overlay was counted as remote damage");
    require(!terminal.has_pending_edits() && terminal.cursor().position == Position{0, 3},
            "prompt cancellation left an optimistic cursor");
    require(terminal.display_cell(0, 2) == Cell::ascii('a') && terminal.display_cell(0, 3) == Cell{},
            "prompt cancellation left an unconfirmed glyph on screen");
}

void confirmed_command_survives_submission() {
    TerminalModel terminal(5, 24, true);
    feed(terminal, "$ \x1b]133;B;sshf=1\a");
    for (char byte : std::string_view("pwd")) {
        require(terminal.apply_optimistic_edit(Edit::insert, byte, Clock::now()), "command edit rejected");
    }
    feed(terminal, "pwd");
    require(!terminal.has_pending_edits(), "command did not confirm");
    terminal.finish_input_line(); // Session releases the held Enter.
    feed(terminal, "\r\n/home/test\r\n$ \x1b]133;B;sshf=1\a");
    const std::string_view command = "$ pwd";
    for (std::size_t col = 0; col < command.size(); ++col) {
        require(terminal.display_cell(0, static_cast<int>(col)) == Cell::ascii(command[col]),
                "submitted command disappeared from terminal history");
    }
    feed(terminal, "\x1b[2J\x1b[H");
    for (int row = 0; row < terminal.rows(); ++row) {
        for (int col = 0; col < terminal.cols(); ++col) {
            require(terminal.display_cell(row, col) == Cell{}, "remote clear retained command text");
        }
    }
}

void painter_round_trip() {
    TerminalModel remote(40, 160, false);
    TerminalModel display(40, 160, false);
    ScreenPainter painter(40, 160);
    std::unique_ptr<FILE, decltype(&std::fclose)> sink(std::tmpfile(), std::fclose);
    require(sink != nullptr, "could not capture terminal paint");
    const int fd = fileno(sink.get());
    off_t consumed = 0;
    auto paint_and_compare = [&] {
        do {
            painter.prepare(remote, {});
            while (painter.has_pending_output()) painter.flush(fd);
            char bytes[257];
            ssize_t count;
            while ((count = pread(fd, bytes, sizeof(bytes), consumed)) > 0) {
                display.feed({bytes, static_cast<std::size_t>(count)});
                consumed += count;
            }
            require(count == 0, "could not read captured paint");
        } while (painter.has_unpainted_damage());
        require(display.cursor() == remote.cursor(), "painted cursor differs");
        for (int row = 0; row < remote.rows(); ++row) {
            for (int col = 0; col < remote.cols(); ++col) {
                require(display.display_cell(row, col) == remote.display_cell(row, col), "painted cell differs");
            }
        }
        painter.prepare(remote, {});
        require(!painter.has_pending_output(), "stable screen produced another frame");
    };
    feed(remote, std::string(7200, 'A'));
    feed(remote, "\x1b[H\x1b[1;3;4;38;2;45;60;75mW\xcc\x81\xe7\x95\x8c\x1b[0m");
    paint_and_compare();
    feed(remote, "\x1b[?1049h\x1b[2J\x1b[1;159H\xe7\x95\x8c!\x1b[?25l");
    paint_and_compare();
    feed(remote, "\x1b[?1049l\x1b[?25h\x1b[3;20r\x1b[20H\n\n\x1b[r");
    // Force a frame larger than one flush, then resize before its updates commit.
    std::string styled;
    for (int i = 0; i < 3000; ++i) styled += "\x1b[31mR\x1b[32mG";
    feed(remote, styled);
    painter.prepare(remote, {});
    painter.flush(fd);
    require(painter.has_pending_output(), "test frame did not span writes");
    remote.resize(16, 72);
    display.resize(16, 72);
    painter.resize(16, 72);
    paint_and_compare();
}

void painter_prioritises_edits_over_remote_damage() {
    constexpr int rows = 40;
    constexpr int cols = 160;
    TerminalModel remote(rows, cols, true);
    TerminalModel display(rows, cols, false);
    ScreenPainter painter(rows, cols);
    std::unique_ptr<FILE, decltype(&std::fclose)> sink(std::tmpfile(), std::fclose);
    require(sink != nullptr, "could not capture terminal paint");
    const int fd = fileno(sink.get());
    off_t consumed = 0;
    const auto paint = [&] {
        painter.prepare(remote, {});
        while (painter.has_pending_output()) painter.flush(fd);
        char bytes[4096];
        ssize_t count;
        while ((count = pread(fd, bytes, sizeof(bytes), consumed)) > 0) {
            display.feed({bytes, static_cast<std::size_t>(count)});
            consumed += count;
        }
        require(count == 0, "could not read captured paint");
    };
    do { paint(); } while (painter.has_unpainted_damage());

    for (int row = 1; row <= 30; ++row) {
        feed(remote, "\x1b[" + std::to_string(row) + ";1H" + std::string(cols - 1, 'A'));
    }
    feed(remote, "\x1b[40;1H$ \x1b]133;B;sshf=1\a");
    require(remote.apply_optimistic_edit(Edit::insert, 'x', Clock::now()), "optimistic insert rejected");
    paint();
    require(display.display_cell(rows - 1, 2).characters[0] == 'x' &&
            display.cursor().position == Position{rows - 1, 3}, "first frame omitted the edited row or cursor");
    require(painter.has_unpainted_damage(), "fixture did not exhaust the dirty cell scan budget");

    require(remote.apply_optimistic_edit(Edit::left, 0, Clock::now()), "optimistic cursor move rejected");
    paint();
    require(display.cursor().position == Position{rows - 1, 2}, "cursor-only edit was delayed");
    while (painter.has_unpainted_damage()) paint();
    for (int row = 0; row < 30; ++row) {
        require(display.display_cell(row, cols - 2) == remote.display_cell(row, cols - 2),
                "remote repaint did not converge after priority paint");
    }
}

void repeated_remote_paints_coalesce() {
    using namespace std::chrono_literals;
    RemotePaintSchedule schedule;
    const auto now = Clock::time_point{} + 1s;
    require(schedule.deadline() == Clock::time_point::max(), "idle scheduler has a timer");
    schedule.received_output();
    require(schedule.ready(now, false), "first remote response was delayed");
    schedule.prepared(now, true);
    schedule.received_output();
    require(!schedule.ready(now + 1ms, false), "repeated remote update was not deferred");
    require(schedule.ready(now + 1ms, true), "local update was deferred");
    schedule.prepared(now + 1ms, true);
    schedule.received_output();
    const auto due = schedule.deadline();
    schedule.received_output();
    require(schedule.deadline() == due && !schedule.ready(due - 1us, false) &&
            schedule.ready(due, false), "final remote update has no fixed paint deadline");
    schedule.prepared(due, true);
    require(schedule.deadline() == Clock::time_point::max(), "drained scheduler has a timer");
    schedule.received_output();
    require(schedule.ready(due + 1s, false), "remote response after idle was delayed");
}

void painter_recovers_when_output_would_block() {
    TerminalModel remote(4, 24, false);
    TerminalModel display(4, 24, false);
    ScreenPainter painter(4, 24);
    int pipe_fds[2];
    require(pipe(pipe_fds) == 0, "could not create paint pipe");
    FileDescriptor reader(pipe_fds[0]);
    FileDescriptor writer(pipe_fds[1]);
    for (const int fd : pipe_fds) {
        require(fcntl(fd, F_SETFL, O_NONBLOCK) == 0, "could not make paint pipe nonblocking");
    }
    char bytes[4096]{};
    while (write(writer.get(), bytes, sizeof(bytes)) > 0) {}
    while (write(writer.get(), bytes, 1) > 0) {}
    require(errno == EAGAIN || errno == EWOULDBLOCK, "could not fill paint pipe");

    feed(remote, "stale text\x1b[?25l");
    painter.prepare(remote, {});
    painter.flush(writer.get());
    require(painter.has_pending_output(), "blocked write committed an unpainted frame");
    feed(remote, "\r\x1b[2Kupdated\x1b[?25h");
    painter.prepare(remote, {});
    while (read(reader.get(), bytes, sizeof(bytes)) > 0) {}

    for (int iteration = 0; iteration < 8; ++iteration) {
        painter.prepare(remote, {});
        painter.flush(writer.get());
        ssize_t count;
        while ((count = read(reader.get(), bytes, sizeof(bytes))) > 0) {
            display.feed({bytes, static_cast<std::size_t>(count)});
        }
        require(count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK), "paint pipe read failed");
    }
    require(!painter.has_pending_output() && display.cursor() == remote.cursor(),
            "painter did not catch up after a blocked write");
    for (int col = 0; col < remote.cols(); ++col) {
        require(display.display_cell(0, col) == remote.display_cell(0, col),
                "blocked frame left stale cells visible");
    }
}

void latency_sample_uses_confirmed_edits() {
    using namespace std::chrono_literals;
    TerminalModel terminal(4, 40, true);
    feed(terminal, "$ \x1b]133;B;sshf=1\a");
    const auto started = Clock::now() - 120ms;
    require(terminal.apply_optimistic_edit(Edit::insert, 'x', started), "edit was refused");
    require(terminal.edit_confirmation_latency_ms() < 0, "sample exists before echo");
    feed(terminal, "x");
    const auto first_refresh = Clock::now();
    terminal.refresh_latency(first_refresh);
    const int first_sample = terminal.edit_confirmation_latency_ms();
    require(first_sample >= 120, "missing confirmed echo sample");
    require(terminal.apply_optimistic_edit(Edit::insert, 'y', Clock::now() - 500ms), "second edit was refused");
    feed(terminal, "y");
    terminal.refresh_latency(first_refresh + 999ms);
    require(terminal.edit_confirmation_latency_ms() == first_sample &&
            terminal.latency_refresh_deadline() == first_refresh + 1s, "echo update was not rate limited");
    terminal.refresh_latency(first_refresh + 1s);
    const int second_sample = terminal.edit_confirmation_latency_ms();
    require(second_sample >= 500, "scheduled refresh lost the latest sample");
    require(terminal.apply_optimistic_edit(Edit::insert, 'z', Clock::now()), "third edit was refused");
    feed(terminal, "other");
    terminal.refresh_latency(first_refresh + 10s);
    require(terminal.edit_confirmation_latency_ms() == second_sample &&
            terminal.latency_refresh_deadline() == Clock::time_point::max(),
            "idle time or unrelated output replaced the last sample");
}

void confirmation_wait_adapts_to_slow_echoes() {
    using namespace std::chrono_literals;
    TerminalModel terminal(4, 40, true);
    feed(terminal, "$ \x1b]133;B;sshf=1\a");
    const auto slow_edit_started = Clock::now() - 2500ms;
    require(terminal.apply_optimistic_edit(Edit::insert, 'x', slow_edit_started), "first edit was refused");
    require(terminal.edit_deadline() == slow_edit_started + 3s, "unexpected initial confirmation window");
    feed(terminal, "x");

    const auto next_edit_started = Clock::now() - 4500ms;
    require(terminal.apply_optimistic_edit(Edit::insert, 'y', next_edit_started), "second edit was refused");
    const auto extended_deadline = terminal.edit_deadline();
    require(extended_deadline >= next_edit_started + 5500ms && extended_deadline <= next_edit_started + 8s,
            "recent slow echo did not extend the confirmation window within its bounds");
    require(!terminal.expire_edits(next_edit_started + 3s) && terminal.has_pending_edits(),
            "edit expired at the original deadline");
    feed(terminal, "y");

    const auto capped_edit_started = Clock::now();
    require(terminal.apply_optimistic_edit(Edit::insert, 'z', capped_edit_started), "third edit was refused");
    require(terminal.edit_deadline() == capped_edit_started + 8s, "confirmation window exceeded its cap");
    feed(terminal, "z");

    for (int index = 0; index < 8; ++index) {
        require(terminal.apply_optimistic_edit(Edit::insert, 'z', Clock::now()), "fast edit was refused");
        feed(terminal, "z");
    }
    const auto final_edit_started = Clock::now();
    require(terminal.apply_optimistic_edit(Edit::insert, '!', final_edit_started), "final edit was refused");
    require(terminal.edit_deadline() == final_edit_started + 3s, "old slow samples did not roll out");
    require(terminal.expire_edits(final_edit_started + 3s) && terminal.shell_context() == ShellContext::uncertain,
            "unconfirmed edit did not fall back at the deadline");
}

void mouse_tracking_selectors_are_mutually_exclusive() {
    TerminalModel terminal(4, 24, false);
    feed(terminal, "\x1b[?1006h");
    const auto& modes = terminal.modes();
    for (int selector : {9, 1000, 1002, 1003}) {
        feed(terminal, "\x1b[?" + std::to_string(selector) + "h");
        require(modes.test(mirrored_mode_index(selector)) && modes.test(mirrored_mode_index(1006)) &&
                modes.count() == 2, "switching mouse tracking changed the encoding or kept an old selector");
    }
    feed(terminal, "\x1b[?1003l");
    require(modes.test(mirrored_mode_index(1006)) && modes.count() == 1,
            "disabling mouse tracking changed the encoding");
}

void paste_context_tracks_transitions() {
    for (bool optimistic : {false, true}) {
        TerminalModel terminal(4, 24, optimistic);
        feed(terminal, "\x1b[?2004h");
        auto before = terminal.paste_context_generation();
        feed(terminal, "\x1b[?2004h");
        require(before == terminal.paste_context_generation(), "redundant paste mode invalidated a paste");
        feed(terminal, "\x1b[?2004l\x1b[?2004h");
        require(before != terminal.paste_context_generation(), "temporary paste mode change was missed");
        before = terminal.paste_context_generation();
        feed(terminal, "\x1b[?1049h\x1b[?1049l");
        require(before != terminal.paste_context_generation(), "alternate screen transition was missed");
        before = terminal.paste_context_generation();
        feed(terminal, "\x1b]133;B;sshf=1\a");
        require(before != terminal.paste_context_generation(), "fresh prompt was missed");
        before = terminal.paste_context_generation();
        feed(terminal, "\x1b[!p");
        require(!terminal.bracketed_paste() && before != terminal.paste_context_generation(),
                "terminal soft reset retained paste mode");
    }
}

} // namespace

int main() {
    try {
        fragmented_output_matches_contiguous_output();
        batched_remote_damage_matches_synchronous_feed();
        readline_prompt_erase_keeps_optimistic_edits_enabled();
        unmarked_line_waits_for_verified_echo();
        optimistic_edits_confirm_or_fall_back();
        cursor_edits_confirm();
        painter_underlines_only_unconfirmed_cells();
        reconciliation_only_dirties_the_edited_suffix();
        pending_edits_survive_compaction_and_reject_a_mismatch();
        alternate_screen_invalidates_pending_edits();
        painter_round_trip();
        painter_prioritises_edits_over_remote_damage();
        repeated_remote_paints_coalesce();
        painter_recovers_when_output_would_block();
        latency_sample_uses_confirmed_edits();
        confirmation_wait_adapts_to_slow_echoes();
        mouse_tracking_selectors_are_mutually_exclusive();
        paste_context_tracks_transitions();
        cancelling_before_echo_restores_screen();
        confirmed_command_survives_submission();
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
