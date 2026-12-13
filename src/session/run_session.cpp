#include "session/session.hpp"
#include "transport/local_terminal.hpp"
#include "transport/pty_transport.hpp"
#include "transport/session_signals.hpp"
#include "transport/ssh_process.hpp"
#include "transport/wakeup_pipe.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <system_error>

namespace sshf {

int run_session(const SessionOptions& options, char* const argv[]) {
    SessionResult result; // Used for diagnostics after the fact (sshf session exists)
    {
        WakeupPipe wakeup;
        SessionSignals signals{wakeup};
        LocalTerminal local;
        const auto size = local.size();
        if (!options.native && setenv("TERM", "xterm-256color", 1) == -1) {
            throw std::system_error(errno, std::generic_category(), "set SSH terminal type");
        }
        SshProcess ssh_process{argv, local.cooked(), size};
        PtyTransport transport{ssh_process.pty_descriptor(), wakeup};
        Session session{options, local, ssh_process, transport, wakeup, size};
        local.enter_raw(!options.native);
        signals.enable_on_main(); // Prepare signal handling before running the event loop.
        result = session.run();
    }
    if (!result.failure.empty()) {
        std::fprintf(stderr, "sshf: %s\n", result.failure.c_str());
    }
    if (result.read_error) {
        std::fprintf(stderr, "sshf: PTY read: %s\n", std::generic_category().message(result.read_error).c_str());
    }
    if (result.write_error) {
        std::fprintf(stderr, "sshf: PTY write: %s\n", std::generic_category().message(result.write_error).c_str());
    }
    if (result.resize_error) {
        std::fprintf(stderr, "sshf: PTY resize: %s\n", std::generic_category().message(result.resize_error).c_str());
    }
    if (result.session_drain_expired) {
        std::fprintf(stderr, "sshf: session drain timed out\n");
    }
    if (result.unwritten) {
        std::fprintf(stderr, "sshf: session ended with input still outstanding locally\n");
    }
    if (result.interrupted_paste) {
        std::fprintf(stderr, "sshf: a paste may have been interrupted mid-frame\n");
    }
    if (result.enter_cancelled) {
        std::fprintf(stderr, "sshf: held Enter was cancelled at session exit\n");
    }
    if (result.submission_uncertain) {
        std::fprintf(stderr, "sshf: Enter was released before disconnect. Remote execution is unknown\n");
    }
    return result.code;
}

} // namespace sshf
