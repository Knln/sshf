#include "terminal/terminal_model.hpp"
#include "terminal/cell_attributes.hpp"

#include <algorithm>
#include <limits>
#include <utility>

namespace sshf {

namespace {

VTerm* make_vterm(int rows, int cols) {
    (void)screen_area(rows, cols);
    VTerm* term = vterm_new(rows, cols);
    if (term == nullptr) {
        throw std::bad_alloc();
    }
    vterm_set_utf8(term, 1);
    return term;
}

Colour colour(VTermColor value) {
    if (value.type & VTERM_COLOR_DEFAULT_MASK) {
        return {};
    }
    if (VTERM_COLOR_IS_INDEXED(&value)) {
        return {Colour::Kind::indexed, value.indexed.idx};
    }
    return {Colour::Kind::rgb, value.rgb.red, value.rgb.green, value.rgb.blue};
}

} // namespace

TerminalModel::TerminalModel(int rows, int cols, bool optimistic_render)
    : rows_(rows), cols_(cols),
      remote_terminal_(make_vterm(rows, cols), vterm_free),
      mode_parser_(make_vterm(1, 1), vterm_free),
      confirmed_screen_(vterm_obtain_screen(remote_terminal_.get())),
      confirmed_state_(vterm_obtain_state(remote_terminal_.get())),
      confirmed_cells_(screen_area(rows, cols)),
      damage_(rows, cols), optimistic_render_(optimistic_render, damage_) {
    replies_.reserve(reply_limit);
    title_.reserve(title_limit);
    static constexpr VTermScreenCallbacks screen_callbacks{
        .damage = damage_callback, .settermprop = property_callback, .bell = bell_callback
    };
    static constexpr VTermStateFallbacks fallbacks{.osc = marker_callback};
    static constexpr VTermParserCallbacks parser_callbacks{
        .escape = escape_callback, .csi = mode_callback
    };
    vterm_screen_set_callbacks(confirmed_screen_, &screen_callbacks, this);
    vterm_screen_set_unrecognised_fallbacks(confirmed_screen_, &fallbacks, this);
    vterm_screen_set_damage_merge(confirmed_screen_, VTERM_DAMAGE_CELL);
    vterm_screen_enable_altscreen(confirmed_screen_, true);
    vterm_screen_enable_reflow(confirmed_screen_, true);
    vterm_output_set_callback(remote_terminal_.get(), reply_callback, this);
    vterm_parser_set_callbacks(mode_parser_.get(), &parser_callbacks, this);
    vterm_screen_reset(confirmed_screen_, true);
    sync_remote_damage();
}

void TerminalModel::resize(int rows, int cols) {
    if (rows == rows_ && cols == cols_) {
        return;
    }
    const auto count = screen_area(rows, cols);
    suspend_optimistic_render();
    optimistic_render_.clear_paint_row();
    rows_ = rows;
    cols_ = cols;
    confirmed_cells_.assign(count, {});
    damage_.reset(rows, cols);
    vterm_set_size(remote_terminal_.get(), rows, cols);
    sync_remote_damage();
}
void TerminalModel::feed_libvterm(std::string_view bytes) {
    vterm_input_write(mode_parser_.get(), bytes.data(), bytes.size());
    vterm_input_write(remote_terminal_.get(), bytes.data(), bytes.size());
}

void TerminalModel::feed(std::span<const char> bytes) {
    feed_remote_chunk(bytes);
    commit_remote_damage();
}

void TerminalModel::feed_remote_chunk(std::span<const char> bytes) {
    std::string_view remaining(bytes.data(), bytes.size());
    optimistic_render_.observe_batch(remaining);
    while (!remaining.empty()) {
        if (optimistic_render_.tracking_line()) {
            const auto context = optimistic_render_.context();
            const char byte = remaining.front();
            const auto generation = optimistic_render_.prompt_generation();
            feed_libvterm(remaining.substr(0, 1));
            remaining.remove_prefix(1);
            if (optimistic_render_.context() == context && generation == optimistic_render_.prompt_generation()) {
                optimistic_render_.observe(*this, byte);
                if (optimistic_render_.context() == ShellContext::uncertain) {
                    sync_remote_damage();
                }
            }
            continue;
        }

        // A prompt marker can end at BEL or ST. Batch everything up to that
        // boundary so bytes after a new prompt are observed in editing order.
        const auto boundary = optimistic_render_.enabled() ? remaining.find_first_of("\a\\") : std::string_view::npos;
        const auto length = boundary == std::string_view::npos ? remaining.size() : boundary + 1;
        feed_libvterm(remaining.substr(0, length));
        remaining.remove_prefix(length);
    }
    vterm_screen_flush_damage(confirmed_screen_);
}

Position TerminalModel::confirmed_cursor() const {
    VTermPos position{};
    vterm_state_get_cursorpos(confirmed_state_, &position);
    return {position.row, position.col};
}

Cursor TerminalModel::cursor() const {
    Cursor result = cursor_properties_;
    result.position = optimistic_render_.cursor_or(confirmed_cursor());
    return result;
}

Cell TerminalModel::read_confirmed_cell(int row, int col) const {
    VTermScreenCell source{};
    if (!vterm_screen_get_cell(confirmed_screen_, {row, col}, &source)) {
        return {};
    }
    Cell cell;
    if (source.chars[0] == std::numeric_limits<std::uint32_t>::max()) {
        cell.width = 0;
        return cell;
    }
    cell.width = static_cast<std::uint8_t>(std::max(1, static_cast<int>(source.width)));
    std::copy_n(source.chars, cell.characters.size(), cell.characters.begin());
    if (cell.characters[0] == ' ' && cell.characters[1] == 0) {
        cell.characters[0] = 0;
    }
    cell.foreground = colour(source.fg);
    cell.background = colour(source.bg);
    cell.attributes = (source.attrs.bold ? bold : 0) |
                      (source.attrs.italic ? italic : 0) |
                      (source.attrs.blink ? blink : 0) |
                      (source.attrs.reverse ? reverse : 0) |
                      (source.attrs.conceal ? conceal : 0) |
                      (source.attrs.strike ? strike : 0) |
                      (source.attrs.underline << underline_shift) |
                      (source.attrs.font << font_shift) |
                      (source.attrs.small << small_shift) |
                      (source.attrs.baseline << baseline_shift);
    return cell;
}

void TerminalModel::sync_remote_damage() {
    vterm_screen_flush_damage(confirmed_screen_);
    commit_remote_damage();
}

void TerminalModel::commit_remote_damage() {
    for (int row = 0; row < rows_; ++row) {
        const DirtyRange dirty = damage_.take_remote(row);
        for (int col = dirty.first; col < dirty.end; ++col) {
            confirmed_cells_[index(row, col)] = read_confirmed_cell(row, col);
        }
        damage_.mark_paint(row, dirty.first, dirty.end);
    }
}

Cell TerminalModel::display_cell(int row, int col) const {
    if (const auto overlay = optimistic_render_.overlay_cell(row, col)) {
        return *overlay;
    }
    return confirmed_cells_[index(row, col)];
}

bool TerminalModel::can_predict_at(Position position) const {
    return !alternate_screen_ && position.col < cols_ - 1 && confirmed_eol(position) &&
           !vterm_state_get_lineinfo(confirmed_state_, position.row)->doublewidth;
}

bool TerminalModel::confirmed_eol(Position position) const {
    return vterm_screen_is_eol(confirmed_screen_, {position.row, position.col});
}

bool TerminalModel::apply_optimistic_edit(Edit edit, char character, Clock::time_point now) {
    return optimistic_render_.apply(*this, edit, character, now);
}

void TerminalModel::suspend_optimistic_render() {
    if (!optimistic_render_.tracking_line()) {
        return;
    }
    optimistic_render_.suspend();
    sync_remote_damage();
}

void TerminalModel::finish_input_line() {
    optimistic_render_.finish_input_line();
}

bool TerminalModel::expire_edits(Clock::time_point now) {
    const auto context = optimistic_render_.context();
    const bool visible = optimistic_render_.expire(now);
    if (optimistic_render_.context() != context) {
        sync_remote_damage();
    }
    return visible;
}

Clock::time_point TerminalModel::edit_deadline() const {
    return optimistic_render_.edit_deadline();
}

bool TerminalModel::cell_awaits_confirmation(int row, int col) const {
    return optimistic_render_.cell_awaits_confirmation(row, col);
}

std::size_t TerminalModel::index(int row, int col) const {
    return static_cast<std::size_t>(row * cols_ + col);
}

bool TerminalModel::take_bell() {
    return std::exchange(bell_, false);
}

} // namespace sshf
