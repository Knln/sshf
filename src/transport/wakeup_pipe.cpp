#include "transport/wakeup_pipe.hpp"
#include "transport/system_error.hpp"

#include <array>
#include <unistd.h>

namespace sshf {

WakeupPipe::WakeupPipe() {
    int pair[2];
    if (pipe(pair) == -1) {
        system_failure("pipe");
    }
    read_ = FileDescriptor(pair[0]);
    write_ = FileDescriptor(pair[1]);
    configure_fd(read_.get());
    configure_fd(write_.get());
}

void WakeupPipe::notify() const noexcept {
    notify_fd(write_.get());
}

void WakeupPipe::drain() const noexcept {
    // A bounded drain leaves the pipe readable if producers keep it busy.
    std::array<char, 4096> bytes;
    ssize_t result;
    do {
        result = read(read_.get(), bytes.data(), bytes.size());
    } while (result == -1 && errno == EINTR);
}

} // namespace sshf
