#pragma once

#include "transport/wakeup_pipe.hpp"

#include <array>
#include <cstddef>
#include <signal.h>

namespace sshf {

class SessionSignals {
public:
    explicit SessionSignals(const WakeupPipe& wakeup);
    ~SessionSignals();
    SessionSignals(const SessionSignals&) = delete;
    SessionSignals& operator=(const SessionSignals&) = delete;
    void enable_on_main();
    static bool take_resize() noexcept;
    static int termination() noexcept;

private:
    void restore_signals(std::size_t handler_count) noexcept;

    static constexpr std::array watched{SIGWINCH, SIGCHLD, SIGTERM, SIGHUP, SIGINT, SIGQUIT, SIGTSTP};
    sigset_t watched_mask_{};
    sigset_t previous_mask_{};
    std::array<struct sigaction, watched.size()> previous_actions_{};
};

} // namespace sshf
