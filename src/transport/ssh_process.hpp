#pragma once

#include "transport/file_descriptor.hpp"

#include <sys/ioctl.h>
#include <sys/types.h>
#include <termios.h>

namespace sshf {

class SshProcess {
public:
    SshProcess(char* const argv[], const termios& cooked, winsize size);
    ~SshProcess();
    int pty_descriptor() const { return pty_master_.get(); }
    void poll_exit();
    bool exited() const { return exited_; }
    int exit_code() const;

private:
    FileDescriptor pty_master_;
    pid_t pid_ = -1;
    bool exited_ = false;
    int status_ = 0;
};

} // namespace sshf
