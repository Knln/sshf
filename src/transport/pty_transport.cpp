#include "transport/pty_transport.hpp"

#include <cerrno>
#include <new>
#include <poll.h>
#include <unistd.h>
#include <utility>

namespace sshf {

namespace {

constexpr std::size_t outgoing_queue_capacity = 32;
constexpr std::size_t incoming_queue_capacity = 64;

int wait_for_io(std::span<pollfd> descriptors) {
    int result;
    do {
        result = poll(descriptors.data(), descriptors.size(), -1);
    } while (result < 0 && errno == EINTR);
    return result;
}

int set_pty_window_size(int fd, winsize& size) {
    int result;
    do {
        result = ioctl(fd, TIOCSWINSZ, &size);
    } while (result == -1 && errno == EINTR);
    return result;
}

} // namespace

PtyTransport::PtyTransport(int pty_master, const WakeupPipe& session_wakeup)
    : pty_master_(pty_master), session_wakeup_(session_wakeup),
      outgoing_(outgoing_queue_capacity), incoming_(incoming_queue_capacity) {
    try {
        reader_ = std::thread([this]() { read_loop(); });
        writer_ = std::thread([this]() {
            try {
                write_loop();
            } catch (...) {
                write_error_.store(EIO, std::memory_order_release);
                session_wakeup_.notify();
            }
        });
    } catch (...) {
        stop();
        join();
        throw;
    }
}

PtyTransport::~PtyTransport() {
    stop();
    join();
}

bool PtyTransport::submit(const ByteChunk& chunk) {
    if (!outgoing_.try_push(chunk)) {
        return false;
    }
    writer_wakeup_.notify();
    return true;
}

void PtyTransport::resize(winsize size) {
    {
        std::lock_guard lock(resize_mutex_);
        requested_size_ = size;
        resize_pending_ = true;
    }
    writer_wakeup_.notify();
}

// use cooperative cancellation and unblock workers waiting on kernel io or queue capacity
void PtyTransport::stop() noexcept {
    stopping_.store(true);
    incoming_.close();
    outgoing_.close();
    stop_wakeup_.notify();
}

void PtyTransport::join() {
    if (reader_.joinable()) {
        reader_.join();
    }
    if (writer_.joinable()) {
        writer_.join();
    }
}

void PtyTransport::read_loop() {
    try {
        ByteChunk chunk;
        while (!stopping_.load()) {
            std::array descriptors{pollfd{pty_master_, POLLIN, 0},
                                         pollfd{stop_wakeup_.descriptor(), POLLIN, 0}};
            if (wait_for_io(descriptors) < 0) {
                read_error_.store(errno, std::memory_order_relaxed);
                break;
            }
            if (stopping_.load()) {
                break;
            }
            const ssize_t count = read(pty_master_, chunk.data.data(), chunk.data.size());
            if (count > 0) {
                chunk.size = static_cast<std::size_t>(count);
                if (!incoming_.wait_push(chunk)) {
                    break;
                }
                session_wakeup_.notify();
            } else if (count == 0 || errno == EIO) {
                // Linux reports a closed PTY slave as EIO. macOS can report EOF.
                break;
            } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                read_error_.store(errno, std::memory_order_relaxed);
                break;
            }
        }
    } catch (const std::bad_alloc&) {
        read_error_.store(ENOMEM, std::memory_order_relaxed);
    } catch (...) {
        read_error_.store(EIO, std::memory_order_relaxed);
    }
    reader_finished_.store(true, std::memory_order_release);
    session_wakeup_.notify();
}

void PtyTransport::write_loop() {
    ByteChunk chunk;
    std::size_t chunk_write_offset = 0;
    while (!stopping_.load()) {
        winsize size{};
        bool resize;
        {
            std::lock_guard lock(resize_mutex_);
            resize = std::exchange(resize_pending_, false);
            size = requested_size_;
        }
        if (resize && set_pty_window_size(pty_master_, size) == -1) {
            resize_error_.store(errno);
            session_wakeup_.notify();
        }

        bool has_unwritten_chunk_bytes = chunk_write_offset < chunk.size;
        if (!has_unwritten_chunk_bytes && outgoing_.try_pop(chunk)) {
            has_unwritten_chunk_bytes = true;
            chunk_write_offset = 0;
            session_wakeup_.notify();
        }

        if (has_unwritten_chunk_bytes) {
            const auto remaining = chunk.bytes().subspan(chunk_write_offset);
            const ssize_t count = write(pty_master_, remaining.data(), remaining.size());
            if (count > 0) {
                chunk_write_offset += static_cast<std::size_t>(count);
                written_.fetch_add(static_cast<std::size_t>(count), std::memory_order_release);
                if (chunk_write_offset == chunk.size) {
                    session_wakeup_.notify();
                }
                continue;
            }
            if (count == -1 && errno == EINTR) {
                continue;
            }
            if (count == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) {
                write_error_.store(count == 0 ? EIO : errno, std::memory_order_release);
                break;
            }
        }

        std::array descriptors{pollfd{writer_wakeup_.descriptor(), POLLIN, 0},
                               pollfd{stop_wakeup_.descriptor(), POLLIN, 0},
                               pollfd{has_unwritten_chunk_bytes ? pty_master_ : -1, POLLOUT, 0}};
        if (wait_for_io(descriptors) < 0) {
            write_error_.store(errno, std::memory_order_release);
            break;
        }
        if (descriptors[0].revents & POLLIN) {
            writer_wakeup_.drain();
        }
        if (has_unwritten_chunk_bytes && (descriptors[2].revents & (POLLHUP | POLLERR | POLLNVAL))) {
            write_error_.store(EIO, std::memory_order_release);
            break;
        }
    }
    session_wakeup_.notify();
}

} // namespace sshf
