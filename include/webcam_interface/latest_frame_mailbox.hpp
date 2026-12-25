#pragma once

#include "webcam_interface/frame.hpp"
#include "webcam_interface/identity.hpp"

#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>

namespace webcam_interface {

using MonotonicClock = std::chrono::steady_clock;

struct FramePacket {
    FrameIdentity identity;
    RgbaFrame frame;
    MonotonicClock::time_point received_at;
};

class LatestFrameMailbox {
public:
    [[nodiscard]] CoreError begin_session(std::int64_t session_id);
    [[nodiscard]] CoreError publish(FramePacket&& packet);
    [[nodiscard]] std::optional<FramePacket> take_latest();
    [[nodiscard]] CoreError stop(std::int64_t session_id);

private:
    mutable std::mutex mutex_;
    std::optional<std::int64_t> active_session_;
    std::int64_t highest_session_id_{};
    std::int64_t last_sequence_{};
    std::optional<FramePacket> pending_;
};

} // namespace webcam_interface
