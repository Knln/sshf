#include "transport/session_signals.hpp"
#include "transport/system_error.hpp"

#include <pthread.h>

namespace sshf {

namespace {

volatile sig_atomic_t signal_fd = -1;
volatile sig_atomic_t resize_signal = 0;
volatile sig_atomic_t termination_signal = 0;

void handle_signal(int number) {
    if (number == SIGWINCH) {
        resize_signal = 1;
    } else if (number != SIGCHLD) {
        termination_signal = number;
    }
    const int fd = signal_fd;
    if (fd >= 0) {
        notify_fd(fd);
    }
}

} // namespace

SessionSignals::SessionSignals(const WakeupPipe& wakeup) {
    sigemptyset(&watched_mask_);
    for (int number : watched) {
        sigaddset(&watched_mask_, number);
    }
    const int error = pthread_sigmask(SIG_BLOCK, &watched_mask_, &previous_mask_);
    if (error != 0) {
        system_failure("block signals", error);
    }

    signal_fd = wakeup.write_descriptor();
    resize_signal = 0;
    termination_signal = 0;
    struct sigaction action{};
    action.sa_handler = handle_signal;
    action.sa_mask = watched_mask_;
    for (std::size_t index = 0; index < watched.size(); ++index) {
        if (sigaction(watched[index], &action, &previous_actions_[index]) == -1) {
            const int install_error = errno;
            restore_signals(index);
            system_failure("install signal handler", install_error);
        }
    }
}

SessionSignals::~SessionSignals() {
    pthread_sigmask(SIG_BLOCK, &watched_mask_, nullptr);
    restore_signals(watched.size());
}

void SessionSignals::restore_signals(std::size_t handler_count) noexcept {
    signal_fd = -1;
    for (std::size_t index = 0; index < handler_count; ++index) {
        sigaction(watched[index], &previous_actions_[index], nullptr);
    }
    pthread_sigmask(SIG_SETMASK, &previous_mask_, nullptr);
}

void SessionSignals::enable_on_main() {
    const int error = pthread_sigmask(SIG_UNBLOCK, &watched_mask_, nullptr); // unblock all signals
    if (error != 0) {
        system_failure("enable signals", error);
    }
}

bool SessionSignals::take_resize() noexcept {
    if (resize_signal == 0) {
        return false;
    }
    resize_signal = 0;
    return true;
}

int SessionSignals::termination() noexcept {
    return termination_signal;
}

} // namespace sshf
