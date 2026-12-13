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

SshProcess::SshProcess(char* const argv[], const termios& cooked, winsize size) {
    int pty_master = -1;
    termios pty_settings = cooked;
    pid_ = forkpty(&pty_master, nullptr, &pty_settings, &size);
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
        sigprocmask(SIG_SETMASK, &unblocked, nullptr);
        execvp(argv[0], argv);
        constexpr char error[] = "sshf: could not execute ssh\n";
        (void)write(STDERR_FILENO, error, sizeof(error) - 1);
        _exit(127);
    }

    pty_master_ = FileDescriptor(pty_master);
    try {
        configure_fd(pty_master_.get());
    } catch (...) {
        kill(pid_, SIGKILL);
        while (waitpid(pid_, nullptr, 0) == -1 && errno == EINTR) {}
        throw;
    }
}

SshProcess::~SshProcess() {
    if (exited_) {
        return;
    }
    // Closing the master signals the foreground group on the child PTY.
    pty_master_ = FileDescriptor();
    kill(pid_, SIGHUP);
    kill(pid_, SIGCONT);
    for (int attempt = 0; attempt < 20; ++attempt) {
        const pid_t result = waitpid(pid_, nullptr, WNOHANG);
        if (result == pid_ || (result == -1 && errno == ECHILD)) {
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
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
