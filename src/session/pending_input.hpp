#pragma once

#include <cstddef>
#include <deque>
#include <string>
#include <string_view>

namespace sshf {

class PtyTransport;

class PendingInput {
public:
    bool can_accept_keyboard_read() const;
    void append(std::string_view bytes);
    bool append_paste(std::string& bytes);
    bool pump(PtyTransport& transport);
    std::size_t queued_byte_offset() const { return queued_bytes_; }
    std::size_t end_byte_offset() const {
        const auto bytes_already_queued = segments_.empty() ? 0 : segments_.front().offset;
        return queued_bytes_ + stored_bytes_ - bytes_already_queued;
    }
    bool incomplete(std::size_t written) const { return !segments_.empty() || queued_bytes_ != written; }
    bool paste_interrupted(std::size_t written) const;

private:
    struct Segment {
        std::string data;
        std::size_t offset = 0;
        bool paste = false;
    };
    std::deque<Segment> segments_;
    std::size_t stored_bytes_ = 0;
    std::size_t queued_bytes_ = 0;
    struct ByteRange {
        std::size_t start;
        std::size_t end;
    };
    std::deque<ByteRange> started_pastes_;
};

} // namespace sshf
