#pragma once

#include "transport/file_descriptor.hpp"

#include <termios.h>
#include <sys/ioctl.h>

namespace sshf {

class LocalTerminal {
public:
    LocalTerminal();
    ~LocalTerminal();
    void enter_raw(bool emulated);
    int descriptor() const { return fd_.get(); }
    winsize size() const;
    const termios& cooked() const { return cooked_; }

private:
    FileDescriptor fd_;
    termios cooked_{};
    bool raw_ = false;
    bool emulated_ = false;
};

} // namespace sshf
