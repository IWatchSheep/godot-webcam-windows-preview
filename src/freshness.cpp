#include "webcam_interface/freshness.hpp"

#include <algorithm>
#include <limits>
#include <type_traits>

namespace webcam_interface {
namespace {

[[nodiscard]] MonotonicClock::duration threshold_for(
    std::optional<MonotonicClock::duration> nominal_frame_period) noexcept {
    constexpr auto unknown_period_threshold = std::chrono::seconds{2};
    constexpr auto minimum_known_threshold = std::chrono::seconds{1};

    if (!nominal_frame_period.has_value() || nominal_frame_period->count() <= 0) {
        return std::chrono::duration_cast<MonotonicClock::duration>(unknown_period_threshold);
    }

    const auto period = *nominal_frame_period;
    const auto max_count = std::numeric_limits<MonotonicClock::duration::rep>::max();
    const auto triple_period =
        period.count() > max_count / 3
            ? MonotonicClock::duration::max()
            : MonotonicClock::duration{period.count() * 3};
    const auto minimum = std::chrono::duration_cast<MonotonicClock::duration>(
        minimum_known_threshold);
    return std::max(triple_period, minimum);
}

[[nodiscard]] bool checked_elapsed(
    MonotonicClock::time_point from,
    MonotonicClock::time_point to,
    MonotonicClock::duration& elapsed) noexcept {
    using Rep = MonotonicClock::duration::rep;
    static_assert(std::is_integral_v<Rep> && std::is_signed_v<Rep>);

    const auto from_ticks = from.time_since_epoch().count();
    const auto to_ticks = to.time_since_epoch().count();
    if (to_ticks < from_ticks) {
        return false;
    }
    if (from_ticks < 0 &&
        to_ticks > std::numeric_limits<Rep>::max() + from_ticks) {
        return false;
    }
    elapsed = MonotonicClock::duration{to_ticks - from_ticks};
    return true;
}

[[nodiscard]] std::chrono::milliseconds elapsed_milliseconds(
    MonotonicClock::duration elapsed) noexcept {
    using MillisecondsRep = std::chrono::milliseconds::rep;
    const auto count = std::chrono::duration<long double, std::milli>{elapsed}.count();
    if (count >= static_cast<long double>(std::numeric_limits<MillisecondsRep>::max())) {
        return std::chrono::milliseconds::max();
    }
    return std::chrono::milliseconds{static_cast<MillisecondsRep>(count)};
}

} // namespace

FreshnessTracker::FreshnessTracker(
    MonotonicClock::time_point session_started,
    std::optional<MonotonicClock::duration> nominal_frame_period) noexcept
    : session_started_(session_started),
      stale_threshold_(threshold_for(nominal_frame_period)) {}

bool FreshnessTracker::observe_frame(MonotonicClock::time_point received_at) noexcept {
    if (received_at < session_started_ ||
        (last_frame_received_.has_value() && received_at < *last_frame_received_)) {
        return false;
    }
    last_frame_received_ = received_at;
    return true;
}

FreshnessSnapshot FreshnessTracker::evaluate(MonotonicClock::time_point now) const noexcept {
    if (now < session_started_) {
        return FreshnessSnapshot{FreshnessState::invalid_time, std::chrono::milliseconds{0}};
    }

    const auto reference = last_frame_received_.value_or(session_started_);
    MonotonicClock::duration elapsed{};
    if (!checked_elapsed(reference, now, elapsed)) {
        return FreshnessSnapshot{FreshnessState::invalid_time, std::chrono::milliseconds{0}};
    }
    const auto age = elapsed_milliseconds(elapsed);
    if (!last_frame_received_.has_value()) {
        const auto state =
            elapsed >= stale_threshold_
                ? FreshnessState::no_frame_received
                : FreshnessState::waiting;
        return FreshnessSnapshot{state, age};
    }

    const auto state =
        elapsed >= stale_threshold_ ? FreshnessState::stale : FreshnessState::fresh;
    return FreshnessSnapshot{state, age};
}

MonotonicClock::duration FreshnessTracker::stale_threshold() const noexcept {
    return stale_threshold_;
}

} // namespace webcam_interface
