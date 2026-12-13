#include "transport/ssh_process.hpp"
#include "transport/system_error.hpp"

#include <chrono>
#include <thread>
#include <stdexcept>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <util.h>
#else
#include <pty.h>
#endif

namespace sshf {

namespace {

constexpr int shutdown_attempts = 20;
constexpr auto shutdown_retry_interval = std::chrono::milliseconds(10);

} // namespace

// init an ssh subprocess with raii ownership
SshProcess::SshProcess(char* const argv[], const termios& cooked, winsize size) {
    int pty_master = -1;
    termios pty_settings = cooked;
    pid_ = forkpty(&pty_master, nullptr, &pty_settings, &size); // forks ssh subprocess with its own session and terminaal
    if (pid_ == -1) {
        system_failure("forkpty");
    }
    if (pid_ == 0) {
        sigset_t unblocked;
        sigemptyset(&unblocked);
        struct sigaction defaults{};
        defaults.sa_handler = SIG_DFL;
        defaults.sa_mask = unblocked;
        for (int number : {SIGWINCH, SIGCHLD, SIGTERM, SIGHUP, SIGINT, SIGQUIT, SIGTSTP}) {
            sigaction(number, &defaults, nullptr);
        }
        sigprocmask(SIG_SETMASK, &unblocked, nullptr); // reset signal mask before the exec replacement
        execvp(argv[0], argv);
        // exec failed and terminate immediately without running the child's userspace cleanup
        constexpr char error[] = "sshf: could not execute ssh\n";
        (void)write(STDERR_FILENO, error, sizeof(error) - 1);
        _exit(127);
    }

    pty_master_ = FileDescriptor(pty_master);
    try {
        configure_fd(pty_master_.get());
    } catch (...) {
        // if pty configuring fails reap the child
        kill(pid_, SIGKILL);
        while (waitpid(pid_, nullptr, 0) == -1 && errno == EINTR) {}
        throw;
    }
}

SshProcess::~SshProcess() {
    if (exited_) {
        return;
    }
    pty_master_ = FileDescriptor();
    kill(pid_, SIGHUP);
    kill(pid_, SIGCONT);
    // give ssh a grace period to terminate voluntarily
    for (int attempt = 0; attempt < shutdown_attempts; ++attempt) {
        const pid_t result = waitpid(pid_, nullptr, WNOHANG);
        if (result == pid_ || (result == -1 && errno == ECHILD)) {
            return;
        }
        std::this_thread::sleep_for(shutdown_retry_interval);
    }
    kill(pid_, SIGKILL);
    while (waitpid(pid_, nullptr, 0) == -1 && errno == EINTR) {}
}

void SshProcess::poll_exit() {
    if (exited_) {
        return;
    }
    pid_t result;
    do {
        result = waitpid(pid_, &status_, WNOHANG | WUNTRACED);
    } while (result == -1 && errno == EINTR);
    if (result == -1) {
        system_failure("waitpid");
    }
    if (result == pid_) {
        if (WIFSTOPPED(status_)) {
            throw std::runtime_error("SSH subprocess suspended");
        }
        exited_ = true;
    }
}

int SshProcess::exit_code() const {
    if (!exited_) {
        return 1;
    }
    return WIFEXITED(status_) ? WEXITSTATUS(status_) : 128 + WTERMSIG(status_);
}

} // namespace sshf
