#pragma once

#include <chrono>

namespace sshf {

class RemotePaintSchedule {
public:
    using TimePoint = std::chrono::steady_clock::time_point;

    void received_output() { pending_ = true; }

    bool ready(TimePoint now, bool immediate) const {
        return immediate || !pending_ || now >= next_remote_paint_;
    }

    TimePoint deadline() const { return pending_ ? next_remote_paint_ : TimePoint::max(); }

    void prepared(TimePoint now, bool emitted_output) {
        if (pending_ && emitted_output) {
            next_remote_paint_ = now + std::chrono::microseconds(16667);
        }
        pending_ = false;
    }

private:
    TimePoint next_remote_paint_ = TimePoint::min();
    bool pending_ = false;
};

} // namespace sshf
