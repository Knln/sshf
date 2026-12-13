#include "session/pending_input.hpp"
#include "session/paste_protocol.hpp"
#include "transport/byte_chunk.hpp"
#include "transport/pty_transport.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace sshf {

namespace {

// Reserve space outside the paste budget for a keyboard read and parser replies.
constexpr std::size_t pending_byte_limit = paste_limit + 128 * 1024;
constexpr std::size_t pending_segment_limit = 512;
constexpr std::size_t pending_segment_headroom = 2;
constexpr std::size_t reply_reserve = 64 * 1024;
constexpr std::size_t input_byte_limit = pending_byte_limit - chunk_size - reply_reserve;
constexpr std::size_t max_paste_bytes = paste_limit + paste_begin.size() + paste_end.size();
constexpr int max_chunks_per_turn = 4;

} // namespace

bool PendingInput::can_accept_keyboard_read() const {
    return stored_bytes_ <= input_byte_limit && segments_.size() < pending_segment_limit;
}

void PendingInput::append(std::string_view bytes) {
    if (bytes.empty()) {
        return;
    }
    if (bytes.size() > pending_byte_limit - stored_bytes_ ||
        segments_.size() > pending_segment_limit + pending_segment_headroom) {
        throw std::runtime_error("pending input capacity exhausted");
    }
    if (!segments_.empty() && !segments_.back().paste &&
        segments_.back().data.size() + bytes.size() <= chunk_size) {
        segments_.back().data.append(bytes);
    } else {
        segments_.push_back({std::string(bytes)});
    }
    stored_bytes_ += bytes.size();
}

bool PendingInput::append_paste(std::string& bytes) {
    const auto paste_bytes = bytes.size();
    if (paste_bytes > max_paste_bytes ||
        stored_bytes_ > input_byte_limit - paste_bytes ||
        segments_.size() >= pending_segment_limit) {
        return false;
    }
    segments_.push_back({std::move(bytes), 0, true});
    stored_bytes_ += paste_bytes;
    bytes.clear();
    return true;
}

bool PendingInput::pump(PtyTransport& transport) {
    ByteChunk chunk;
    for (int count = 0; count < max_chunks_per_turn && !segments_.empty(); ++count) {
        auto& front_segment = segments_.front();
        chunk.size = front_segment.data.copy(chunk.data.data(), chunk.data.size(), front_segment.offset);
        const bool starts_paste = front_segment.paste && front_segment.offset == 0;
        if (starts_paste) {
            // Keep the positions of all paste payloads that could still
            // be in the channel or the writer's private buffer.
            const auto written = transport.written();
            while (!started_pastes_.empty() && started_pastes_.front().end <= written) {
                started_pastes_.pop_front();
            }
            started_pastes_.push_back({queued_bytes_, queued_bytes_ + front_segment.data.size()});
        }
        if (!transport.submit(chunk)) {
            if (starts_paste) {
                started_pastes_.pop_back();
            }
            return false;
        }
        queued_bytes_ += chunk.size;
        front_segment.offset += chunk.size;
        if (front_segment.offset == front_segment.data.size()) {
            stored_bytes_ -= front_segment.data.size();
            segments_.pop_front();
        }
    }
    return !segments_.empty();
}

bool PendingInput::paste_interrupted(std::size_t written) const {
    return std::any_of(started_pastes_.begin(), started_pastes_.end(), [written](const auto& range) {
        return written > range.start && written < range.end;
    });
}

} // namespace sshf
