#pragma once

#include <cerrno>
#include <system_error>

namespace sshf {

[[noreturn]] inline void system_failure(const char* operation, int error = errno) {
    throw std::system_error(error, std::generic_category(), operation);
}

} // namespace sshf
