#pragma once

#include "transport/byte_chunk.hpp"

#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <vector>

namespace sshf {

// One producer and one consumer. The locks cover only queue bookkeeping and
// one fixed-size copy. Only the reader uses the capacity wait.
class ChunkQueue {
public:
    explicit ChunkQueue(std::size_t capacity) : slots_(capacity) {}
    bool try_push(const ByteChunk& chunk);
    bool wait_push(const ByteChunk& chunk);
    bool try_pop(ByteChunk& chunk);
    bool empty();
    std::size_t size();
    void close();

private:
    void push_locked(const ByteChunk& chunk);
    std::vector<ByteChunk> slots_;
    std::size_t head_index_ = 0;
    std::size_t queued_chunks_ = 0;
    bool closed_ = false;
    std::mutex mutex_;
    std::condition_variable space_available_;
};

} // namespace sshf
