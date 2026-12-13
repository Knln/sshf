#include "transport/file_descriptor.hpp"
#include "transport/system_error.hpp"

#include <fcntl.h>
#include <unistd.h>

namespace sshf {

void configure_fd(int fd) {
    const int flags = fcntl(fd, F_GETFL);
    if (flags == -1 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) == -1 ||
        fcntl(fd, F_SETFD, FD_CLOEXEC) == -1) {
        system_failure("configure file descriptor");
    }
}

void notify_fd(int fd) noexcept {
    const int saved_errno = errno;
    const char byte = 0;
    while (write(fd, &byte, 1) == -1 && errno == EINTR) {}
    errno = saved_errno;
}

FileDescriptor::~FileDescriptor() {
    if (fd_ >= 0) {
        close(fd_);
    }
}

FileDescriptor& FileDescriptor::operator=(FileDescriptor&& other) noexcept {
    if (this != &other) {
        if (fd_ >= 0) {
            close(fd_);
        }
        fd_ = std::exchange(other.fd_, -1);
    }
    return *this;
}

} // namespace sshf
