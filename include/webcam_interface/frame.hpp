#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace webcam_interface {

inline constexpr std::int32_t kMaxDimension = 16384;
inline constexpr std::size_t kBytesPerPixel = 4;
inline constexpr std::size_t kMaxRgbaFrameBytes = 64U * 1024U * 1024U;
inline constexpr std::size_t kMaxAccessibleInputBytes = 128U * 1024U * 1024U;

enum class CoreError {
    none,
    null_buffer,
    invalid_dimensions,
    dimension_limit_exceeded,
    output_size_overflow,
    output_frame_too_large,
    input_buffer_too_large,
    invalid_top_row_offset,
    extreme_stride,
    stride_too_small,
    arithmetic_overflow,
    row_out_of_bounds,
    address_range_overflow,
    allocation_failed,
    invalid_frame_data,
    invalid_identity,
    session_active,
    stale_session,
    out_of_order_sequence,
    session_id_exhausted,
    sequence_exhausted,
    invalid_time,
    invalid_synthetic_layout,
    synthetic_source_exhausted
};

template <typename T>
struct Result {
    std::optional<T> value;
    CoreError error{CoreError::none};

    [[nodiscard]] explicit operator bool() const noexcept {
        return value.has_value() && error == CoreError::none;
    }

    [[nodiscard]] static Result success(T result) {
        return Result{std::optional<T>{std::move(result)}, CoreError::none};
    }

    [[nodiscard]] static Result failure(CoreError result_error) noexcept {
        return Result{std::nullopt, result_error};
    }
};

struct FrameLayout {
    const std::byte* accessible_base{};
    std::size_t accessible_length{};
    std::int64_t top_row_offset{};
    std::int64_t signed_stride{};
    std::int32_t width{};
    std::int32_t height{};
};

struct ValidatedFrameLayout {
    const std::byte* accessible_base{};
    std::size_t accessible_length{};
    std::int64_t top_row_offset{};
    std::int64_t signed_stride{};
    std::int32_t width{};
    std::int32_t height{};
    std::size_t row_bytes{};
    std::size_t output_bytes{};
};

struct RgbaFrame {
    std::int32_t width{};
    std::int32_t height{};
    std::vector<std::byte> pixels;
};

[[nodiscard]] Result<ValidatedFrameLayout> validate_frame_layout(const FrameLayout& layout) noexcept;
[[nodiscard]] Result<RgbaFrame> convert_bgrx_to_rgba8(const FrameLayout& layout);
[[nodiscard]] CoreError validate_rgba_frame(const RgbaFrame& frame) noexcept;
[[nodiscard]] std::string_view to_string(CoreError error) noexcept;

} // namespace webcam_interface
