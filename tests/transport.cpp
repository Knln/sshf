#include "transport/pty_transport.hpp"

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <thread>
#include <string>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>
#include <stdexcept>

namespace {

using namespace sshf;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void channel_is_bounded_and_ordered() {
    ChunkQueue channel(2);
    ByteChunk first, second, result;
    first.data[0] = 'a';
    first.size = 1;
    second.data[0] = 'b';
    second.data[1] = '\0';
    second.size = 2;
    require(channel.try_push(first), "first chunk should fit");
    require(channel.try_push(second), "second chunk should fit");
    require(!channel.try_push(first), "saturated channel should refuse input");
    require(channel.try_pop(result) && result.size == 1 && result.data[0] == 'a', "wrong first chunk");
    require(channel.try_pop(result) && result.size == 2 && result.data[0] == 'b' &&
            result.data[1] == '\0', "wrong second chunk");
    require(channel.empty(), "channel should be empty");
}

void saturated_writer_leaves_reader_responsive() {
    using namespace std::chrono_literals;
    int sockets[2];
    require(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0, "socketpair failed");
    FileDescriptor master(sockets[0]), peer(sockets[1]);
    configure_fd(master.get());
    const int small_buffer = 1024;
    require(setsockopt(master.get(), SOL_SOCKET, SO_SNDBUF, &small_buffer, sizeof(small_buffer)) == 0,
            "could not constrain writer");
    WakeupPipe events;
    PtyTransport transport(master.get(), events);
    ByteChunk chunk;
    chunk.size = chunk_size;
    std::string expected;
    for (int sequence = 0; sequence < 128; ++sequence) {
        for (std::size_t i = 0; i < chunk.size; ++i) chunk.data[i] = static_cast<char>(sequence + i);
        if (!transport.submit(chunk)) break;
        expected.append(chunk.data.data(), chunk.size);
    }
    require(expected.size() < 128 * chunk_size && expected.size() > transport.written(),
            "stalled peer did not apply backpressure");

    require(write(peer.get(), "alive", 5) == 5, "could not send concurrent output");
    const auto deadline = std::chrono::steady_clock::now() + 4s;
    std::string incoming;
    while (incoming.size() < 5 && std::chrono::steady_clock::now() < deadline) {
        pollfd ready{events.descriptor(), POLLIN, 0};
        poll(&ready, 1, 100);
        events.drain();
        while (transport.receive(chunk)) incoming.append(chunk.data.data(), chunk.size);
    }
    require(incoming == "alive", "writer backpressure blocked remote output");
    std::string received;
    while (received.size() < expected.size()) {
        pollfd ready{peer.get(), POLLIN, 0};
        require(poll(&ready, 1, 4000) == 1, "writer did not resume");
        const ssize_t count = read(peer.get(), chunk.data.data(), 137);
        require(count > 0, "short peer stream");
        received.append(chunk.data.data(), static_cast<std::size_t>(count));
    }
    require(received == expected, "resuming a stalled write changed the byte stream");
}

void shutdown_with_saturated_queues() {
    using namespace std::chrono_literals;
    int sockets[2];
    require(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0, "socketpair failed");
    FileDescriptor master(sockets[0]), peer(sockets[1]);
    configure_fd(master.get());
    configure_fd(peer.get());
    const int small_buffer = 1024;
    require(setsockopt(master.get(), SOL_SOCKET, SO_SNDBUF, &small_buffer, sizeof(small_buffer)) == 0,
            "could not constrain writer");
    WakeupPipe events;
    PtyTransport transport(master.get(), events);
    ByteChunk chunk;
    chunk.size = chunk_size;
    const auto deadline = std::chrono::steady_clock::now() + 4s;
    // Fill the incoming ring, then leave a chunk waiting for a free slot.
    while (transport.incoming_chunks() < 64 && std::chrono::steady_clock::now() < deadline) {
        const auto sent = write(peer.get(), chunk.data.data(), chunk.data.size());
        if (sent < 0) {
            require(errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR, "peer write failed");
            std::this_thread::sleep_for(1ms);
        }
    }
    require(transport.incoming_chunks() == 64, "incoming queue never saturated");
    const auto sent = write(peer.get(), "queued", 6);
    require(sent > 0 || errno == EAGAIN || errno == EWOULDBLOCK, "final peer write failed");

    // The peer never reads output, so the writer must be stoppable under backpressure.
    int submitted = 0;
    while (submitted < 128 && transport.submit(chunk)) ++submitted;
    require(submitted < 128 && transport.written() < submitted * chunk_size,
            "outgoing queue never stalled");
    transport.stop();
    transport.join();
    require(transport.reader_finished() && transport.read_error() == 0, "reader did not stop cleanly");
}

} // namespace

int main() {
    try {
        channel_is_bounded_and_ordered();
        saturated_writer_leaves_reader_responsive();
        shutdown_with_saturated_queues();
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
