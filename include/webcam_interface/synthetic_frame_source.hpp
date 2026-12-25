#pragma once

#include "webcam_interface/frame.hpp"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace webcam_interface {

enum class RowOrientation {
    top_down,
    bottom_up
};

struct SyntheticFrame {
    std::vector<std::byte> storage;
    std::int32_t width{};
    std::int32_t height{};
    std::int64_t top_row_offset{};
    std::int64_t signed_stride{};

    [[nodiscard]] FrameLayout layout() const noexcept {
        return FrameLayout{
            storage.data(),
            storage.size(),
            top_row_offset,
            signed_stride,
            width,
            height
        };
    }
};

class SyntheticFrameSource {
public:
    explicit SyntheticFrameSource(std::uint64_t initial_frame_index = 0) noexcept
        : next_frame_index_(initial_frame_index) {}

    [[nodiscard]] Result<SyntheticFrame> next(
        std::int32_t width,
        std::int32_t height,
        std::size_t row_padding,
        RowOrientation orientation);

private:
    std::uint64_t next_frame_index_;
};

} // namespace webcam_interface
