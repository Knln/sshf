#include "session/bracketed_paste.hpp"

namespace sshf {

void BracketedPaste::start(bool bracketed) {
    active_ = true;
    include_remote_markers_ = bracketed;
    rejection_ = PasteRejection::none;
    bytes_.clear();
    matched_prefix_length_ = 0;
    multiline_ = false;
    // Start with room for the opening marker so a bracketed submission is
    // a single ordered segment with the original payload in the middle.
    if (include_remote_markers_) {
        bytes_ = paste_begin;
    }
}

bool BracketedPaste::read(char byte) {
    if (byte == paste_end[matched_prefix_length_]) {
        ++matched_prefix_length_;
        if (matched_prefix_length_ < paste_end.size()) {
            return false;
        }
        active_ = false;
        return true;
    }

    for (char matched_byte : paste_end.substr(0, matched_prefix_length_)) {
        append_payload_byte(matched_byte);
    }
    if (byte == paste_end.front()) {
        matched_prefix_length_ = 1;
    } else {
        matched_prefix_length_ = 0;
        append_payload_byte(byte);
    }
    return false;
}

void BracketedPaste::append_payload_byte(char byte) {
    if (rejection_ != PasteRejection::none) {
        return;
    }
    const auto byte_value = static_cast<unsigned char>(byte);
    const auto opening_marker_bytes = include_remote_markers_ ? paste_begin.size() : 0;
    if (bytes_.size() - opening_marker_bytes == paste_limit) {
        rejection_ = PasteRejection::too_large;
    } else if ((byte_value < 0x20 && byte != '\t' && byte != '\r' && byte != '\n') || byte_value == 0x7f) {
        rejection_ = PasteRejection::control_character;
    }
    if (rejection_ != PasteRejection::none) {
        bytes_.clear();
        return;
    }
    bytes_.push_back(byte);
    multiline_ |= byte == '\r' || byte == '\n';
}

} // namespace sshf
