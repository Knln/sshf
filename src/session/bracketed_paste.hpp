#pragma once

#include <string_view>
#include <string>
#include <cstddef>

namespace sshf {

constexpr std::string_view paste_begin = "\x1b[200~";
constexpr std::string_view paste_end = "\x1b[201~";
constexpr std::size_t paste_limit = 4 * 1024 * 1024;

enum class PasteRejection { none, too_large, control_character };

class BracketedPaste {
public:
    void start(bool bracketed);
    void cancel() {
        active_ = false;
        bytes_.clear();
    }

    bool active() const { return active_; }
    PasteRejection rejection() const { return rejection_; }
    bool bracketed() const { return include_remote_markers_; }
    bool multiline() const { return multiline_; }
    bool empty() const { return bytes_.size() == (include_remote_markers_ ? paste_begin.size() : 0); }
    std::string& payload() { return bytes_; }

    bool read(char byte);

private:
    void append_payload_byte(char byte);

    std::string bytes_;
    std::size_t matched_prefix_length_ = 0;
    bool multiline_ = false;
    bool active_ = false;
    bool include_remote_markers_ = false;
    PasteRejection rejection_ = PasteRejection::none;
};

} // namespace sshf
