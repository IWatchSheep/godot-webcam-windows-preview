#include "webcam_interface/synthetic_frame_source.hpp"

#include <limits>
#include <new>
#include <utility>

namespace webcam_interface {
namespace {

[[nodiscard]] bool checked_multiply(
    std::size_t left,
    std::size_t right,
    std::size_t& result) noexcept {
    if (left != 0 && right > std::numeric_limits<std::size_t>::max() / left) {
        return false;
    }
    result = left * right;
    return true;
}

} // namespace

Result<SyntheticFrame> SyntheticFrameSource::next(
    std::int32_t width,
    std::int32_t height,
    std::size_t row_padding,
    RowOrientation orientation) {
    if (next_frame_index_ == std::numeric_limits<std::uint64_t>::max()) {
        return Result<SyntheticFrame>::failure(CoreError::synthetic_source_exhausted);
    }
    if (width <= 0 || height <= 0) {
        return Result<SyntheticFrame>::failure(CoreError::invalid_dimensions);
    }
    if (width > kMaxDimension || height > kMaxDimension) {
        return Result<SyntheticFrame>::failure(CoreError::dimension_limit_exceeded);
    }
    if (orientation != RowOrientation::top_down && orientation != RowOrientation::bottom_up) {
        return Result<SyntheticFrame>::failure(CoreError::invalid_synthetic_layout);
    }

    std::size_t row_bytes{};
    if (!checked_multiply(static_cast<std::size_t>(width), kBytesPerPixel, row_bytes) ||
        row_padding > std::numeric_limits<std::size_t>::max() - row_bytes) {
        return Result<SyntheticFrame>::failure(CoreError::arithmetic_overflow);
    }
    const auto stride = row_bytes + row_padding;
    std::size_t storage_bytes{};
    if (!checked_multiply(stride, static_cast<std::size_t>(height), storage_bytes)) {
        return Result<SyntheticFrame>::failure(CoreError::arithmetic_overflow);
    }
    std::size_t output_bytes{};
    if (!checked_multiply(row_bytes, static_cast<std::size_t>(height), output_bytes)) {
        return Result<SyntheticFrame>::failure(CoreError::arithmetic_overflow);
    }
    if (storage_bytes > kMaxAccessibleInputBytes) {
        return Result<SyntheticFrame>::failure(CoreError::input_buffer_too_large);
    }
    if (output_bytes > kMaxRgbaFrameBytes) {
        return Result<SyntheticFrame>::failure(CoreError::output_frame_too_large);
    }
    if (stride > static_cast<std::size_t>(std::numeric_limits<std::int64_t>::max())) {
        return Result<SyntheticFrame>::failure(CoreError::invalid_synthetic_layout);
    }

    SyntheticFrame frame;
    frame.width = width;
    frame.height = height;
    const auto stride_i64 = static_cast<std::int64_t>(stride);
    frame.signed_stride = orientation == RowOrientation::top_down ? stride_i64 : -stride_i64;
    if (orientation == RowOrientation::bottom_up) {
        frame.top_row_offset =
            static_cast<std::int64_t>(height - 1) * stride_i64;
    }

    if (storage_bytes > frame.storage.max_size()) {
        return Result<SyntheticFrame>::failure(CoreError::input_buffer_too_large);
    }
    try {
        frame.storage.resize(storage_bytes, std::byte{0xEE});
    } catch (const std::bad_alloc&) {
        return Result<SyntheticFrame>::failure(CoreError::allocation_failed);
    }

    const auto frame_index = next_frame_index_;
    for (std::int32_t y = 0; y < height; ++y) {
        const auto physical_y =
            orientation == RowOrientation::top_down ? y : height - 1 - y;
        const auto row_start =
            static_cast<std::size_t>(physical_y) * stride;
        for (std::int32_t x = 0; x < width; ++x) {
            const auto pixel_offset =
                row_start + static_cast<std::size_t>(x) * kBytesPerPixel;
            const auto x_value = static_cast<std::uint64_t>(x);
            const auto y_value = static_cast<std::uint64_t>(y);
            frame.storage[pixel_offset] =
                static_cast<std::byte>((x_value + frame_index) & 0xFFU);
            frame.storage[pixel_offset + 1U] =
                static_cast<std::byte>((y_value + 2U * frame_index) & 0xFFU);
            frame.storage[pixel_offset + 2U] =
                static_cast<std::byte>((x_value + y_value + 3U * frame_index) & 0xFFU);
            frame.storage[pixel_offset + 3U] = std::byte{0xA5};
        }
    }

    ++next_frame_index_;
    return Result<SyntheticFrame>::success(std::move(frame));
}

} // namespace webcam_interface
