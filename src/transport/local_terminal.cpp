#include "transport/local_terminal.hpp"
#include "transport/system_error.hpp"

#include <chrono>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <poll.h>
#include <unistd.h>

namespace sshf {

namespace {

constexpr auto reset_timeout = std::chrono::milliseconds(150);
constexpr int reset_poll_timeout_ms = 10;

FileDescriptor open_local_terminal() {
#if !defined(__APPLE__)
    FileDescriptor controlling_terminal{open("/dev/tty", O_RDWR | O_NONBLOCK | O_CLOEXEC)};
    if (controlling_terminal.get() >= 0) {
        return controlling_terminal;
    }
#endif
    // Darwin poll() cannot watch the /dev/tty alias. Open the actual terminal
    // device so the session can poll it without changing stdin's file flags.
    char terminal_path[PATH_MAX];
    const int name_error = ttyname_r(STDIN_FILENO, terminal_path, sizeof(terminal_path));
    if (name_error != 0) {
        system_failure("identify input terminal", name_error);
    }

    struct stat input{}, reopened{};
    if (fstat(STDIN_FILENO, &input) == -1) {
        system_failure("stat input terminal");
    }
    FileDescriptor terminal{open(terminal_path, O_RDWR | O_NONBLOCK | O_NOCTTY | O_CLOEXEC)};
    if (terminal.get() < 0 || fstat(terminal.get(), &reopened) == -1) {
        system_failure("open input terminal");
    }
    if (input.st_rdev != reopened.st_rdev || !isatty(terminal.get())) {
        system_failure("input terminal changed", ENOTTY);
    }
    return terminal;
}

} // namespace

LocalTerminal::LocalTerminal()
    : fd_(open_local_terminal()) {
    if (tcgetattr(fd_.get(), &cooked_) == -1) {
        system_failure("read terminal settings");
    }
}

LocalTerminal::~LocalTerminal() {
    if (!raw_) {
        return;
    }
    int result;
    do {
        result = tcsetattr(fd_.get(), TCSANOW, &cooked_);
    } while (result == -1 && errno == EINTR);
    if (emulated_) {
        constexpr char reset[] =
            "\x18\x1b[0m\x1b[?1000l\x1b[?1002l\x1b[?1003l\x1b[?1004l"
            "\x1b[?1005l\x1b[?1006l\x1b[?1015l\x1b[?1016l\x1b[?2004l"
            "\x1b[?1l\x1b>\x1b[0 q\x1b[?7h\x1b[?25h\x1b[?1049l\x1b[23;0t";
        std::size_t offset = 0;
        const auto deadline = std::chrono::steady_clock::now() + reset_timeout;
        while (offset < sizeof(reset) - 1 && std::chrono::steady_clock::now() < deadline) {
            const ssize_t count = write(fd_.get(), reset + offset, sizeof(reset) - 1 - offset);
            if (count > 0) {
                offset += static_cast<std::size_t>(count);
            } else if (count == -1 && errno == EINTR) {
                continue;
            } else if (count == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                pollfd ready{fd_.get(), POLLOUT, 0};
                (void)poll(&ready, 1, reset_poll_timeout_ms);
            } else {
                break;
            }
        }
    }
}

void LocalTerminal::enter_raw(bool emulated) {
    termios settings = cooked_;
    cfmakeraw(&settings);
    settings.c_cc[VMIN] = 1;
    settings.c_cc[VTIME] = 0;
    int result;
    do {
        result = tcsetattr(fd_.get(), TCSANOW, &settings);
    } while (result == -1 && errno == EINTR);
    if (result == -1) {
        system_failure("enter raw terminal mode");
    }
    raw_ = true;
    emulated_ = emulated;
}

winsize LocalTerminal::size() const {
    winsize result{};
    int status;
    do {
        status = ioctl(fd_.get(), TIOCGWINSZ, &result);
    } while (status == -1 && errno == EINTR);
    if (status == -1) {
        system_failure("read terminal size");
    }
    if (result.ws_row == 0) {
        result.ws_row = 24;
    }
    if (result.ws_col == 0) {
        result.ws_col = 80;
    }
    return result;
}

} // namespace sshf
