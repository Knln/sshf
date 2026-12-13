#include "terminal/screen_painter.hpp"
#include "terminal/terminal_model.hpp"
#include "transport/file_descriptor.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <fcntl.h>

namespace {

using namespace sshf;
constexpr int rows = 60;
constexpr int cols = 200;
constexpr int warmups = 30;
constexpr int samples = 500;
constexpr std::size_t receive_chunk_bytes = 4096;

struct Sample {
    double parse_us = 0;
    double prepare_us = 0;
    double max_pass_us = 0;
    double flush_us = 0;
    int passes = 0;
};

double elapsed_us(Clock::time_point start) {
    return std::chrono::duration<double, std::micro>(Clock::now() - start).count();
}

void feed(TerminalModel& terminal, std::string_view bytes) {
    while (!bytes.empty()) {
        const auto chunk = bytes.substr(0, receive_chunk_bytes);
        terminal.feed({chunk.data(), chunk.size()});
        bytes.remove_prefix(chunk.size());
    }
}

Sample paint(ScreenPainter& painter, TerminalModel& terminal, int fd) {
    Sample sample;
    do {
        const auto prepare_start = Clock::now();
        painter.prepare(terminal, {});
        const auto prepare_us = elapsed_us(prepare_start);
        sample.prepare_us += prepare_us;
        sample.max_pass_us = std::max(sample.max_pass_us, prepare_us);
        ++sample.passes;

        const auto flush_start = Clock::now();
        while (painter.has_pending_output()) painter.flush(fd);
        sample.flush_us += elapsed_us(flush_start);
    } while (painter.has_unpainted_damage());
    return sample;
}

void print_metric(std::string_view name, const std::vector<Sample>& measurements,
                  double Sample::*member) {
    std::vector<double> values;
    values.reserve(measurements.size());
    for (const auto& measurement : measurements) values.push_back(measurement.*member);
    std::sort(values.begin(), values.end());
    const auto percentile = [&](double fraction) {
        return values[static_cast<std::size_t>(std::ceil(fraction * values.size())) - 1];
    };
    std::printf("  %-24.*s %9.2f %9.2f %9.2f %9.2f\n", static_cast<int>(name.size()), name.data(),
                percentile(0.50), percentile(0.95), percentile(0.99), values.back());
}

void report(const char* name, const std::vector<Sample>& measurements) {
    int max_passes = 0;
    for (const auto& sample : measurements) max_passes = std::max(max_passes, sample.passes);
    std::printf("\n%s (up to %d paint passes per update)\n", name, max_passes);
    std::printf("  %-24s %9s %9s %9s %9s\n", "microseconds", "p50", "p95", "p99", "max");
    print_metric("remote feed", measurements, &Sample::parse_us);
    print_metric("prepare, all passes", measurements, &Sample::prepare_us);
    print_metric("prepare, slowest pass", measurements, &Sample::max_pass_us);
    print_metric("flush to /dev/null", measurements, &Sample::flush_us);
}

void benchmark_key(int fd) {
    TerminalModel terminal(rows, cols, true);
    ScreenPainter painter(rows, cols);
    feed(terminal, "$ \x1b]133;B;sshf=1\a");
    paint(painter, terminal, fd);
    std::vector<Sample> measurements;
    measurements.reserve(samples);
    for (int index = 0; index < warmups + samples; ++index) {
        if (!terminal.apply_optimistic_edit(Edit::insert, 'x', Clock::now())) {
            throw std::runtime_error("benchmark keystroke was not predicted");
        }
        auto sample = paint(painter, terminal, fd);
        const auto echo_start = Clock::now();
        feed(terminal, "x");
        sample.parse_us = elapsed_us(echo_start);
        feed(terminal, "\x1b[H\x1b[2K$ \x1b]133;B;sshf=1\a");
        paint(painter, terminal, fd);
        if (index >= warmups) measurements.push_back(sample);
    }
    report("Optimistic keystroke (remote feed is the subsequent echo)", measurements);
}

std::array<std::string, 2> scrolling_updates() {
    std::array<std::string, 2> updates;
    for (std::size_t variant = 0; variant < updates.size(); ++variant) {
        for (int line = 0; line < 16; ++line) {
            updates[variant] += std::string(160, static_cast<char>('a' + line + variant)) + "\r\n";
        }
    }
    return updates;
}

std::array<std::string, 2> dashboard_updates(bool dense) {
    std::array<std::string, 2> updates;
    for (std::size_t variant = 0; variant < updates.size(); ++variant) {
        auto& update = updates[variant];
        for (int row = 1; row <= rows; ++row) {
            const auto line_start = "\x1b[" + std::to_string(row);
            update += line_start + ";1H";
            if (dense) {
                for (int col = 0; col < cols; ++col) {
                    update += (col + variant) % 2 == 0 ? "\x1b[31mX" : "\x1b[34mY";
                }
            } else {
                update += variant == 0 ? 'A' : 'B';
                update += line_start + ';' + std::to_string(cols) + 'H';
                update += variant == 0 ? 'X' : 'Y';
            }
        }
        update += "\x1b[0m\x1b[H";
    }
    return updates;
}

void benchmark_remote(const char* name, const std::array<std::string, 2>& updates, int fd) {
    TerminalModel terminal(rows, cols, true);
    ScreenPainter painter(rows, cols);
    paint(painter, terminal, fd);
    std::vector<Sample> measurements;
    measurements.reserve(samples);
    for (int index = 0; index < warmups + samples; ++index) {
        const auto parse_start = Clock::now();
        feed(terminal, updates[index % updates.size()]);
        const auto parse_us = elapsed_us(parse_start);
        auto sample = paint(painter, terminal, fd);
        sample.parse_us = parse_us;
        if (index >= warmups) measurements.push_back(sample);
    }
    report(name, measurements);
}

} // namespace

int main() {
    try {
        FileDescriptor sink(open("/dev/null", O_WRONLY | O_CLOEXEC));
        if (sink.get() < 0) throw std::runtime_error("could not open /dev/null");
        std::printf("%d rows x %d columns, %d warmups, %d measured updates per workload\n",
                    rows, cols, warmups, samples);
        benchmark_key(sink.get());
        benchmark_remote("Scroll burst (16 plain-text lines)", scrolling_updates(), sink.get());
        benchmark_remote("Sparse dashboard (two distant changes per row)", dashboard_updates(false), sink.get());
        benchmark_remote("Dense dashboard (alternating colour on every cell)", dashboard_updates(true), sink.get());
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
