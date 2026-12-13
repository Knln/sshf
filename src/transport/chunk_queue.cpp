#include "transport/chunk_queue.hpp"

#include <algorithm>
#include <stdexcept>

namespace sshf {

namespace {

void copy_chunk(const ByteChunk& source, ByteChunk& destination) {
    std::copy_n(source.data.data(), source.size, destination.data.data());
    destination.size = source.size;
}

} // namespace

void ChunkQueue::push_locked(const ByteChunk& chunk) {
    if (chunk.size > chunk.data.size()) {
        throw std::length_error("invalid transport chunk length");
    }
    const auto tail_index = (head_index_ + queued_chunks_) % slots_.size();
    copy_chunk(chunk, slots_[tail_index]);
    ++queued_chunks_;
}

void ChunkQueue::close() {
    {
        std::lock_guard lock(mutex_);
        closed_ = true;
    }
    space_available_.notify_all();
}

bool ChunkQueue::try_push(const ByteChunk& chunk) {
    std::lock_guard lock(mutex_);
    if (closed_ || queued_chunks_ == slots_.size()) {
        return false;
    }
    push_locked(chunk);
    return true;
}

bool ChunkQueue::wait_push(const ByteChunk& chunk) {
    std::unique_lock lock(mutex_);
    space_available_.wait(lock, [this] { return closed_ || queued_chunks_ < slots_.size(); });
    if (closed_) {
        return false;
    }
    push_locked(chunk);
    return true;
}

bool ChunkQueue::try_pop(ByteChunk& chunk) {
    {
        std::lock_guard lock(mutex_);
        if (queued_chunks_ == 0) {
            return false;
        }
        copy_chunk(slots_[head_index_], chunk);
        head_index_ = (head_index_ + 1) % slots_.size();
        --queued_chunks_;
    }
    space_available_.notify_one();
    return true;
}

std::size_t ChunkQueue::size() {
    std::lock_guard lock(mutex_);
    return queued_chunks_;
}

bool ChunkQueue::empty() {
    std::lock_guard lock(mutex_);
    return queued_chunks_ == 0;
}

} // namespace sshf
