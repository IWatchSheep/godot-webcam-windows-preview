#include "webcam_interface/latest_frame_mailbox.hpp"

#include <limits>
#include <utility>

namespace webcam_interface {

CoreError LatestFrameMailbox::begin_session(std::int64_t session_id) {
    if (session_id <= 0) {
        return CoreError::invalid_identity;
    }
    if (session_id == std::numeric_limits<std::int64_t>::max()) {
        return CoreError::session_id_exhausted;
    }

    std::lock_guard lock(mutex_);
    if (active_session_.has_value()) {
        return CoreError::session_active;
    }
    if (session_id <= highest_session_id_) {
        return CoreError::stale_session;
    }
    active_session_ = session_id;
    highest_session_id_ = session_id;
    last_sequence_ = 0;
    pending_.reset();
    return CoreError::none;
}

CoreError LatestFrameMailbox::publish(FramePacket&& packet) {
    const auto frame_error = validate_rgba_frame(packet.frame);
    if (frame_error != CoreError::none) {
        return frame_error;
    }
    if (packet.identity.session_id <= 0 ||
        packet.identity.session_id >= std::numeric_limits<std::int64_t>::max() ||
        packet.identity.sequence <= 0 ||
        packet.identity.sequence >= std::numeric_limits<std::int64_t>::max()) {
        return CoreError::invalid_identity;
    }

    std::lock_guard lock(mutex_);
    if (!active_session_.has_value() || packet.identity.session_id != *active_session_) {
        return CoreError::stale_session;
    }
    if (packet.identity.sequence <= last_sequence_) {
        return CoreError::out_of_order_sequence;
    }

    last_sequence_ = packet.identity.sequence;
    pending_ = std::move(packet);
    return CoreError::none;
}

std::optional<FramePacket> LatestFrameMailbox::take_latest() {
    std::lock_guard lock(mutex_);
    auto result = std::move(pending_);
    pending_.reset();
    return result;
}

CoreError LatestFrameMailbox::stop(std::int64_t session_id) {
    std::lock_guard lock(mutex_);
    if (!active_session_.has_value()) {
        return CoreError::stale_session;
    }
    if (*active_session_ != session_id) {
        return CoreError::stale_session;
    }
    active_session_.reset();
    last_sequence_ = 0;
    pending_.reset();
    return CoreError::none;
}

} // namespace webcam_interface
