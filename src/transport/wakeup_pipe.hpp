#pragma once

#include "transport/file_descriptor.hpp"

namespace sshf {

class WakeupPipe {
public:
    WakeupPipe();
    int descriptor() const { return read_.get(); }
    int write_descriptor() const { return write_.get(); }
    void notify() const noexcept;
    void drain() const noexcept;

private:
    FileDescriptor read_;
    FileDescriptor write_;
};

} // namespace sshf
