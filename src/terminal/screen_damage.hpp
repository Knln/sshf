#pragma once

#include "terminal/screen_types.hpp"

#include <algorithm>
#include <span>
#include <utility>
#include <vector>

namespace sshf {

class ScreenDamage {
public:
    ScreenDamage(int rows, int cols)
        : cols_(cols), remote_rows_(rows), paint_rows_(rows) {}

    void reset(int rows, int cols) {
        cols_ = cols;
        remote_rows_.assign(rows, DirtyRange{0, cols});
        paint_rows_.assign(rows, {});
    }

    void mark_remote(VTermRect rect) {
        ++remote_revision_;
        // A wide glyph can span the edge of libvterm's damage rectangle.
        const int first = std::max(0, rect.start_col - 1);
        const int end = std::min(cols_, rect.end_col + 1);
        const int last_row = std::min(static_cast<int>(remote_rows_.size()), rect.end_row);
        for (int row = std::max(0, rect.start_row); row < last_row; ++row) {
            remote_rows_[row].include(first, end);
        }
    }

    DirtyRange take_remote(int row) { return std::exchange(remote_rows_[row], {}); }
    void mark_paint(int row, int first, int end) { paint_rows_[row].include(first, end); }
    std::span<DirtyRange> paint_rows() { return paint_rows_; }
    std::size_t remote_revision() const { return remote_revision_; }

private:
    int cols_;
    std::vector<DirtyRange> remote_rows_;
    std::vector<DirtyRange> paint_rows_;
    std::size_t remote_revision_ = 0;
};

} // namespace sshf
