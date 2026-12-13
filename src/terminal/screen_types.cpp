#include "terminal/screen_types.hpp"

#include <algorithm>
#include <stdexcept>

namespace sshf {

namespace {

constexpr int max_screen_dimension = 1000;
constexpr int max_screen_cells = 250'000;

} // namespace

std::size_t screen_area(int rows, int cols) {
    if (rows < 1 || cols < 1 || rows > max_screen_dimension || cols > max_screen_dimension ||
        rows * cols > max_screen_cells) {
        throw std::runtime_error("unsupported terminal dimensions");
    }
    return static_cast<std::size_t>(rows * cols);
}

Cell Cell::ascii(char character) {
    Cell cell;
    if (character != ' ') {
        cell.characters[0] = static_cast<unsigned char>(character);
    }
    return cell;
}

void DirtyRange::include(int start, int finish) {
    if (start >= finish) {
        return;
    }
    if (empty()) {
        first = start;
        end = finish;
    } else {
        first = std::min(first, start);
        end = std::max(end, finish);
    }
}

} // namespace sshf
