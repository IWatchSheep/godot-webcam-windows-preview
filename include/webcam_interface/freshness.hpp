#pragma once

#include "webcam_interface/latest_frame_mailbox.hpp"

#include <chrono>
#include <optional>

namespace webcam_interface {

enum class FreshnessState {
    waiting,
    no_frame_received,
    fresh,
    stale,
    invalid_time
};

struct FreshnessSnapshot {
    FreshnessState state{FreshnessState::waiting};
    std::chrono::milliseconds age{};
};

class FreshnessTracker {
public:
    FreshnessTracker(
        MonotonicClock::time_point session_started,
        std::optional<MonotonicClock::duration> nominal_frame_period) noexcept;

    [[nodiscard]] bool observe_frame(MonotonicClock::time_point received_at) noexcept;
    [[nodiscard]] FreshnessSnapshot evaluate(MonotonicClock::time_point now) const noexcept;
    [[nodiscard]] MonotonicClock::duration stale_threshold() const noexcept;

private:
    MonotonicClock::time_point session_started_;
    std::optional<MonotonicClock::time_point> last_frame_received_;
    MonotonicClock::duration stale_threshold_;
};

} // namespace webcam_interface
