#pragma once

#include "webcam_interface/frame.hpp"

#include <cstdint>
#include <limits>

namespace webcam_interface {

struct FrameIdentity {
    std::int64_t session_id{};
    std::int64_t sequence{};

    [[nodiscard]] bool operator==(const FrameIdentity&) const noexcept = default;
};

class SessionIdGenerator {
public:
    explicit SessionIdGenerator(std::int64_t next_candidate = 1) noexcept
        : next_candidate_(next_candidate) {}

    SessionIdGenerator(const SessionIdGenerator&) = delete;
    SessionIdGenerator& operator=(const SessionIdGenerator&) = delete;
    SessionIdGenerator(SessionIdGenerator&&) = delete;
    SessionIdGenerator& operator=(SessionIdGenerator&&) = delete;

    [[nodiscard]] Result<std::int64_t> next() noexcept {
        if (next_candidate_ <= 0 || next_candidate_ >= std::numeric_limits<std::int64_t>::max()) {
            return Result<std::int64_t>::failure(CoreError::session_id_exhausted);
        }

        const auto issued = next_candidate_;
        ++next_candidate_;
        return Result<std::int64_t>::success(issued);
    }

private:
    std::int64_t next_candidate_;
};

class FrameSequence {
public:
    explicit FrameSequence(std::int64_t session_id, std::int64_t next_candidate = 1) noexcept
        : session_id_(session_id), next_candidate_(next_candidate) {}

    FrameSequence(const FrameSequence&) = delete;
    FrameSequence& operator=(const FrameSequence&) = delete;
    FrameSequence(FrameSequence&&) = delete;
    FrameSequence& operator=(FrameSequence&&) = delete;

    [[nodiscard]] Result<FrameIdentity> next() noexcept {
        if (session_id_ <= 0 || session_id_ >= std::numeric_limits<std::int64_t>::max()) {
            return Result<FrameIdentity>::failure(CoreError::invalid_identity);
        }
        if (next_candidate_ <= 0 || next_candidate_ >= std::numeric_limits<std::int64_t>::max()) {
            return Result<FrameIdentity>::failure(CoreError::sequence_exhausted);
        }

        const FrameIdentity issued{session_id_, next_candidate_};
        ++next_candidate_;
        return Result<FrameIdentity>::success(issued);
    }

private:
    std::int64_t session_id_;
    std::int64_t next_candidate_;
};

} // namespace webcam_interface
