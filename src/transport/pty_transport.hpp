#pragma once

#include "transport/byte_chunk.hpp"
#include "transport/chunk_queue.hpp"
#include "transport/wakeup_pipe.hpp"

#include <atomic>
#include <thread>
#include <sys/ioctl.h>

namespace sshf {

class PtyTransport {
public:
    PtyTransport(int pty_master, const WakeupPipe& session_wakeup);
    ~PtyTransport();

    bool submit(const ByteChunk& chunk);
    bool receive(ByteChunk& chunk) { return incoming_.try_pop(chunk); }
    std::size_t incoming_chunks() { return incoming_.size(); }
    bool has_input() { return !incoming_.empty(); }
    void resize(winsize size);
    void stop() noexcept;
    void join();

    bool reader_finished() const { return reader_finished_.load(std::memory_order_acquire); }
    int read_error() const { return read_error_.load(std::memory_order_relaxed); }
    int write_error() const { return write_error_.load(std::memory_order_acquire); }
    int take_resize_error() { return resize_error_.exchange(0); }
    std::size_t written() const { return written_.load(std::memory_order_acquire); }

private:
    void read_loop();
    void write_loop();

    int pty_master_;
    const WakeupPipe& session_wakeup_;
    WakeupPipe writer_wakeup_;
    WakeupPipe stop_wakeup_;
    ChunkQueue outgoing_;
    ChunkQueue incoming_;
    std::mutex resize_mutex_;
    winsize requested_size_{};
    bool resize_pending_ = false;
    std::atomic<bool> reader_finished_{false};
    std::atomic<int> read_error_{0};
    std::atomic<int> write_error_{0};
    std::atomic<int> resize_error_{0};
    std::atomic<std::size_t> written_{0};
    std::atomic<bool> stopping_{false};
    std::thread reader_;
    std::thread writer_;
};

} // namespace sshf
