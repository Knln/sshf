#pragma once

#include "clock.hpp"
#include "terminal/modes.hpp"
#include "terminal/screen_damage.hpp"
#include "terminal/shell_optimistic_render.hpp"

#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace sshf {

class TerminalModel {
public:
    TerminalModel(int rows, int cols, bool optimistic_render);
    // libvterm stores this address as callback userdata.
    TerminalModel(const TerminalModel&) = delete;
    TerminalModel& operator=(const TerminalModel&) = delete;

    void resize(int rows, int cols);
    void feed(std::span<const char> bytes);
    // The session can defer cache copies across a bounded batch. Commit before reading display cells.
    void feed_remote_chunk(std::span<const char> bytes);
    void commit_remote_damage();
    bool apply_optimistic_edit(Edit edit, char character, Clock::time_point now);
    void suspend_optimistic_render();
    void finish_input_line();
    bool expire_edits(Clock::time_point now);
    Clock::time_point edit_deadline() const;

    std::size_t remote_screen_revision() const { return damage_.remote_revision(); }
    int edit_confirmation_latency_ms() const { return optimistic_render_.edit_confirmation_latency_ms(); }
    Clock::time_point latency_refresh_deadline() const { return optimistic_render_.latency_refresh_deadline(); }
    void refresh_latency(Clock::time_point now) { optimistic_render_.refresh_latency(now); }
    bool optimistic_render_enabled() const { return optimistic_render_.enabled(); }
    int rows() const { return rows_; }
    int cols() const { return cols_; }
    Cell display_cell(int row, int col) const;
    std::optional<int> optimistic_paint_row() const { return optimistic_render_.paint_row(); }
    void clear_optimistic_paint_row() { optimistic_render_.clear_paint_row(); }
    bool cell_awaits_confirmation(int row, int col) const;
    Cursor cursor() const;
    const Modes& modes() const { return modes_; }
    bool application_keypad() const { return application_keypad_; }
    bool bracketed_paste() const { return modes_.test(bracketed_paste_index); }
    std::size_t paste_context_generation() const { return paste_mode_generation_ + optimistic_render_.prompt_generation(); }
    bool alternate_screen() const { return alternate_screen_; }
    bool take_bell();
    std::string_view title() const { return title_; }
    std::span<DirtyRange> dirty_paint_rows() { return damage_.paint_rows(); }
    ShellContext shell_context() const { return optimistic_render_.context(); }
    bool should_hold_enter() const {
        return optimistic_render_.should_hold_enter();
    }
    std::size_t prompt_generation() const { return optimistic_render_.prompt_generation(); }
    bool has_pending_edits() const { return optimistic_render_.has_pending_edits(); }
    bool has_visible_pending_edits() const { return optimistic_render_.has_visible_pending_edits(); }
    std::string_view replies() const { return replies_; }
    void clear_replies() { replies_.clear(); }
    bool reply_overflow() const { return reply_overflow_; }

private:
    friend class ShellOptimisticRender;

    static constexpr std::size_t reply_limit = 64 * 1024;
    static constexpr std::size_t title_limit = 256;
    using VTermOwner = std::unique_ptr<VTerm, decltype(&vterm_free)>;

    static int damage_callback(VTermRect rect, void* user);
    static int property_callback(VTermProp property, VTermValue* value, void* user);
    static int bell_callback(void* user);
    static int marker_callback(int command, VTermStringFragment fragment, void* user);
    static int mode_callback(const char* leader, const long* args, int count,
                             const char* intermediate, char command, void* user);
    static int escape_callback(const char* bytes, std::size_t size, void* user);
    static void reply_callback(const char* bytes, std::size_t size, void* user);

    void feed_libvterm(std::string_view bytes);
    void sync_remote_damage();
    bool can_predict_at(Position position) const;
    bool confirmed_eol(Position position) const;
    Position confirmed_cursor() const;
    Cell read_confirmed_cell(int row, int col) const;
    std::size_t index(int row, int col) const;

    int rows_;
    int cols_;
    VTermOwner remote_terminal_;
    VTermOwner mode_parser_;
    // Borrowed from remote_terminal_.
    VTermScreen* confirmed_screen_;
    VTermState* confirmed_state_;
    std::vector<Cell> confirmed_cells_;
    ScreenDamage damage_;
    ShellOptimisticRender optimistic_render_;
    Cursor cursor_properties_;
    Modes modes_;
    bool application_keypad_ = false;
    bool alternate_screen_ = false;
    bool bell_ = false;
    std::string title_;
    std::string replies_;
    bool reply_overflow_ = false;

    std::size_t paste_mode_generation_ = 0;
};

} // namespace sshf
