#include "session/options.hpp"

#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string_view>
#include <vector>

#include <unistd.h>

namespace {

void usage(FILE* output) {
    std::fputs(
        "Usage: sshf [--native] ssh-arguments...\n"
        "Optimistic rendering / Predictive rendering is on by default.\n"
        "  --native   Pass terminal bytes through directly using the same PTY transport\n"
        "  --help     Help text for sshf.\n",
        output);
}

} // namespace

int main(int argc, char* argv[]) {
    try {
        sshf::SessionOptions options;
        int index = 1;
        for (; index < argc; ++index) {
            const std::string_view argument{argv[index]};
            if (argument == "--help") {
                usage(stdout);
                return 0;
            }
            if (argument == "--native") {
                options.native = true;
            } else {
                break;
            }
        }
        if (index == argc) {
            usage(stderr);
            return 2;
        }
        char ssh[] = "ssh";
        std::vector<char*> arguments;
        arguments.reserve(static_cast<std::size_t>(argc - index) + 2);
        arguments.push_back(ssh);
        arguments.insert(arguments.end(), argv + index, argv + argc);
        arguments.push_back(nullptr);

        if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
            // Keep SSH's original file descriptor semantics for pipelines.
            // exec'd over to ssh if it's not a terminal process.
            execvp(arguments.front(), arguments.data());
            throw std::runtime_error("could not execute ssh");
        }
        return sshf::run_session(options, arguments.data());
    } catch (const std::exception& error) {
        std::fprintf(stderr, "sshf: %s\n", error.what());
        return 1;
    }
}
