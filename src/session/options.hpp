#pragma once

namespace sshf {

struct SessionOptions {
    bool native = false;
};

int run_session(const SessionOptions& options, char* const argv[]);

} // namespace sshf
