#pragma once

#include "clock.hpp"

#include <chrono>

namespace sshf {

class RemotePaintSchedule {
    static constexpr auto remote_paint_interval = std::chrono::microseconds(16667);

public:
    using TimePoint = Clock::time_point;

    void received_output() { pending_ = true; }

    bool ready(TimePoint now, bool immediate) const {
        return immediate || !pending_ || now >= next_remote_paint_;
    }

    TimePoint deadline() const { return pending_ ? next_remote_paint_ : TimePoint::max(); }

    // coalesces remote screen updates to ~60 paints per second
    void prepared(TimePoint now, bool emitted_output) {
        if (pending_ && emitted_output) {
            next_remote_paint_ = now + remote_paint_interval;
        }
        pending_ = false;
    }

private:
    TimePoint next_remote_paint_ = TimePoint::min();
    bool pending_ = false;
};

} // namespace sshf
