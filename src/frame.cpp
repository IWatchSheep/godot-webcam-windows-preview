#include "webcam_interface/frame.hpp"

#include <limits>
#include <new>
#include <utility>

namespace webcam_interface {
namespace {

[[nodiscard]] bool checked_multiply(
    std::uint64_t left,
    std::uint64_t right,
    std::uint64_t& result) noexcept {
    if (left != 0 && right > std::numeric_limits<std::uint64_t>::max() / left) {
        return false;
    }
    result = left * right;
    return true;
}

[[nodiscard]] bool checked_add(
    std::uint64_t left,
    std::uint64_t right,
    std::uint64_t& result) noexcept {
    if (right > std::numeric_limits<std::uint64_t>::max() - left) {
        return false;
    }
    result = left + right;
    return true;
}

[[nodiscard]] std::uint64_t stride_magnitude(std::int64_t stride) noexcept {
    if (stride >= 0) {
        return static_cast<std::uint64_t>(stride);
    }
    return static_cast<std::uint64_t>(-(stride + 1)) + 1U;
}

} // namespace

Result<ValidatedFrameLayout> validate_frame_layout(const FrameLayout& layout) noexcept {
    if (layout.accessible_base == nullptr) {
        return Result<ValidatedFrameLayout>::failure(CoreError::null_buffer);
    }
    if (layout.width <= 0 || layout.height <= 0) {
        return Result<ValidatedFrameLayout>::failure(CoreError::invalid_dimensions);
    }
    if (layout.width > kMaxDimension || layout.height > kMaxDimension) {
        return Result<ValidatedFrameLayout>::failure(CoreError::dimension_limit_exceeded);
    }

    std::uint64_t row_bytes_u64{};
    if (!checked_multiply(
            static_cast<std::uint64_t>(layout.width),
            static_cast<std::uint64_t>(kBytesPerPixel),
            row_bytes_u64)) {
        return Result<ValidatedFrameLayout>::failure(CoreError::output_size_overflow);
    }

    std::uint64_t output_bytes_u64{};
    if (!checked_multiply(
            row_bytes_u64,
            static_cast<std::uint64_t>(layout.height),
            output_bytes_u64)) {
        return Result<ValidatedFrameLayout>::failure(CoreError::output_size_overflow);
    }
    if (output_bytes_u64 > static_cast<std::uint64_t>(kMaxRgbaFrameBytes)) {
        return Result<ValidatedFrameLayout>::failure(CoreError::output_frame_too_large);
    }
    if (layout.accessible_length > kMaxAccessibleInputBytes) {
        return Result<ValidatedFrameLayout>::failure(CoreError::input_buffer_too_large);
    }
    if (layout.top_row_offset < 0) {
        return Result<ValidatedFrameLayout>::failure(CoreError::invalid_top_row_offset);
    }
    if (layout.signed_stride == std::numeric_limits<std::int64_t>::min()) {
        return Result<ValidatedFrameLayout>::failure(CoreError::extreme_stride);
    }

    const auto base_address = reinterpret_cast<std::uintptr_t>(layout.accessible_base);
    const auto address_max = std::numeric_limits<std::uintptr_t>::max();
    if (static_cast<std::uintmax_t>(layout.accessible_length) >
        static_cast<std::uintmax_t>(address_max)) {
        return Result<ValidatedFrameLayout>::failure(CoreError::address_range_overflow);
    }
    const auto accessible_length_address = static_cast<std::uintptr_t>(layout.accessible_length);
    if (accessible_length_address > address_max - base_address) {
        return Result<ValidatedFrameLayout>::failure(CoreError::address_range_overflow);
    }

    const auto magnitude = stride_magnitude(layout.signed_stride);
    const auto ptrdiff_max = static_cast<std::uint64_t>(std::numeric_limits<std::ptrdiff_t>::max());
    if (magnitude > ptrdiff_max) {
        return Result<ValidatedFrameLayout>::failure(CoreError::extreme_stride);
    }
    if (magnitude < row_bytes_u64) {
        return Result<ValidatedFrameLayout>::failure(CoreError::stride_too_small);
    }

    const auto top_offset = static_cast<std::uint64_t>(layout.top_row_offset);
    const auto accessible_length = static_cast<std::uint64_t>(layout.accessible_length);
    for (std::int32_t y = 0; y < layout.height; ++y) {
        std::uint64_t displacement{};
        if (!checked_multiply(
                static_cast<std::uint64_t>(y),
                magnitude,
                displacement) ||
            displacement > ptrdiff_max) {
            return Result<ValidatedFrameLayout>::failure(CoreError::arithmetic_overflow);
        }

        std::uint64_t row_start{};
        if (layout.signed_stride >= 0) {
            if (!checked_add(top_offset, displacement, row_start)) {
                return Result<ValidatedFrameLayout>::failure(CoreError::arithmetic_overflow);
            }
        } else {
            if (displacement > top_offset) {
                return Result<ValidatedFrameLayout>::failure(CoreError::row_out_of_bounds);
            }
            row_start = top_offset - displacement;
        }
        if (row_start > ptrdiff_max) {
            return Result<ValidatedFrameLayout>::failure(CoreError::arithmetic_overflow);
        }

        std::uint64_t row_end{};
        if (!checked_add(row_start, row_bytes_u64, row_end) || row_end > ptrdiff_max) {
            return Result<ValidatedFrameLayout>::failure(CoreError::arithmetic_overflow);
        }
        if (row_start > accessible_length || row_end > accessible_length) {
            return Result<ValidatedFrameLayout>::failure(CoreError::row_out_of_bounds);
        }
    }

    const ValidatedFrameLayout validated{
        layout.accessible_base,
        layout.accessible_length,
        layout.top_row_offset,
        layout.signed_stride,
        layout.width,
        layout.height,
        static_cast<std::size_t>(row_bytes_u64),
        static_cast<std::size_t>(output_bytes_u64)
    };
    return Result<ValidatedFrameLayout>::success(validated);
}

Result<RgbaFrame> convert_bgrx_to_rgba8(const FrameLayout& layout) {
    auto validation = validate_frame_layout(layout);
    if (!validation) {
        return Result<RgbaFrame>::failure(validation.error);
    }

    const auto& validated = *validation.value;
    RgbaFrame output{validated.width, validated.height, {}};
    if (validated.output_bytes > output.pixels.max_size()) {
        return Result<RgbaFrame>::failure(CoreError::output_frame_too_large);
    }
    try {
        output.pixels.resize(validated.output_bytes);
    } catch (const std::bad_alloc&) {
        return Result<RgbaFrame>::failure(CoreError::allocation_failed);
    }
    if (output.pixels.capacity() > kMaxRgbaFrameBytes) {
        return Result<RgbaFrame>::failure(CoreError::output_frame_too_large);
    }

    for (std::int32_t y = 0; y < validated.height; ++y) {
        const auto row_displacement =
            static_cast<std::int64_t>(y) * validated.signed_stride;
        const auto row_start_signed = validated.top_row_offset + row_displacement;
        const auto row_start = static_cast<std::ptrdiff_t>(row_start_signed);
        const auto* source_row = validated.accessible_base + row_start;
        const auto output_row_start =
            static_cast<std::size_t>(y) * validated.row_bytes;

        for (std::int32_t x = 0; x < validated.width; ++x) {
            const auto source_offset = static_cast<std::size_t>(x) * kBytesPerPixel;
            const auto output_offset = output_row_start + source_offset;
            output.pixels[output_offset] = source_row[source_offset + 2U];
            output.pixels[output_offset + 1U] = source_row[source_offset + 1U];
            output.pixels[output_offset + 2U] = source_row[source_offset];
            output.pixels[output_offset + 3U] = std::byte{0xFF};
        }
    }

    return Result<RgbaFrame>::success(std::move(output));
}

CoreError validate_rgba_frame(const RgbaFrame& frame) noexcept {
    if (frame.width <= 0 || frame.height <= 0) {
        return CoreError::invalid_dimensions;
    }
    if (frame.width > kMaxDimension || frame.height > kMaxDimension) {
        return CoreError::dimension_limit_exceeded;
    }
    std::uint64_t row_bytes{};
    if (!checked_multiply(
            static_cast<std::uint64_t>(frame.width),
            static_cast<std::uint64_t>(kBytesPerPixel),
            row_bytes)) {
        return CoreError::output_size_overflow;
    }
    std::uint64_t total_bytes{};
    if (!checked_multiply(row_bytes, static_cast<std::uint64_t>(frame.height), total_bytes)) {
        return CoreError::output_size_overflow;
    }
    if (total_bytes > static_cast<std::uint64_t>(kMaxRgbaFrameBytes)) {
        return CoreError::output_frame_too_large;
    }
    if (frame.pixels.capacity() > kMaxRgbaFrameBytes) {
        return CoreError::output_frame_too_large;
    }
    if (frame.pixels.size() != static_cast<std::size_t>(total_bytes)) {
        return CoreError::invalid_frame_data;
    }
    for (std::size_t alpha_offset = 3; alpha_offset < frame.pixels.size(); alpha_offset += kBytesPerPixel) {
        if (frame.pixels[alpha_offset] != std::byte{0xFF}) {
            return CoreError::invalid_frame_data;
        }
    }
    return CoreError::none;
}

std::string_view to_string(CoreError error) noexcept {
    switch (error) {
    case CoreError::none: return "None";
    case CoreError::null_buffer: return "NullBuffer";
    case CoreError::invalid_dimensions: return "InvalidDimensions";
    case CoreError::dimension_limit_exceeded: return "DimensionLimitExceeded";
    case CoreError::output_size_overflow: return "OutputSizeOverflow";
    case CoreError::output_frame_too_large: return "OutputFrameTooLarge";
    case CoreError::input_buffer_too_large: return "InputBufferTooLarge";
    case CoreError::invalid_top_row_offset: return "InvalidTopRowOffset";
    case CoreError::extreme_stride: return "ExtremeStride";
    case CoreError::stride_too_small: return "StrideTooSmall";
    case CoreError::arithmetic_overflow: return "ArithmeticOverflow";
    case CoreError::row_out_of_bounds: return "RowOutOfBounds";
    case CoreError::address_range_overflow: return "AddressRangeOverflow";
    case CoreError::allocation_failed: return "AllocationFailed";
    case CoreError::invalid_frame_data: return "InvalidFrameData";
    case CoreError::invalid_identity: return "InvalidIdentity";
    case CoreError::session_active: return "SessionActive";
    case CoreError::stale_session: return "StaleSession";
    case CoreError::out_of_order_sequence: return "OutOfOrderSequence";
    case CoreError::session_id_exhausted: return "SessionIdExhausted";
    case CoreError::sequence_exhausted: return "SequenceExhausted";
    case CoreError::invalid_time: return "InvalidTime";
    case CoreError::invalid_synthetic_layout: return "InvalidSyntheticLayout";
    case CoreError::synthetic_source_exhausted: return "SyntheticSourceExhausted";
    }
    return "UnknownCoreError";
}

} // namespace webcam_interface
