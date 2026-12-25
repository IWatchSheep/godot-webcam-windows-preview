#include "webcam_interface/yuv_convert.hpp"

#include "yuv_math.hpp"

#include <limits>
#include <new>
#include <stdexcept>

namespace webcam_interface {
namespace {

struct AddressRange {
    std::uintptr_t begin{};
    std::uintptr_t end{};
};

[[nodiscard]] YuvError validate_shape(
    YuvFormat format, std::int32_t width, std::int32_t height) noexcept {
    if (format != YuvFormat::yuy2 && format != YuvFormat::nv12) {
        return YuvError::invalid_format;
    }
    if (width <= 0 || height <= 0) {
        return YuvError::invalid_dimensions;
    }
    if (width > kMaxDimension || height > kMaxDimension) {
        return YuvError::dimension_limit_exceeded;
    }
    if (width % 2 != 0 || (format == YuvFormat::nv12 && height % 2 != 0)) {
        return YuvError::odd_dimensions;
    }
    // At most 16384 * 16384 * 4, so 64-bit arithmetic cannot overflow.
    const auto output =
        static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) * kBytesPerPixel;
    return output > kMaxRgbaFrameBytes ? YuvError::output_frame_too_large : YuvError::none;
}

// Pitch is positive, so checking the last row covers every row.
[[nodiscard]] YuvError validate_plane(
    const PlaneView& plane,
    std::uint64_t row_bytes,
    std::uint64_t rows,
    AddressRange& used) noexcept {
    constexpr auto max = std::numeric_limits<std::uint64_t>::max();
    if (plane.accessible_base == nullptr) {
        return YuvError::null_buffer;
    }
    if (plane.pitch <= 0) {
        return YuvError::pitch_not_positive;
    }
    const auto pitch = static_cast<std::uint64_t>(plane.pitch);
    if (pitch < row_bytes) {
        return YuvError::pitch_too_small;
    }
    const auto base = reinterpret_cast<std::uintptr_t>(plane.accessible_base);
    if (plane.accessible_length > std::numeric_limits<std::uintptr_t>::max() - base) {
        return YuvError::address_range_overflow;
    }
    const std::uint64_t last_row = rows - 1U;
    if (last_row != 0 && pitch > (max - row_bytes) / last_row) {
        return YuvError::arithmetic_overflow;
    }
    const std::uint64_t extent = last_row * pitch + row_bytes;
    const std::uint64_t first = plane.first_row_offset;
    if (extent > max - first) {
        return YuvError::arithmetic_overflow;
    }
    if (first + extent > plane.accessible_length) {
        return YuvError::row_out_of_bounds;
    }
    used.begin = base + static_cast<std::uintptr_t>(first);
    used.end = used.begin + static_cast<std::uintptr_t>(extent);
    return YuvError::none;
}

[[nodiscard]] bool add_input(std::size_t& total, std::size_t bytes) noexcept {
    if (bytes > kMaxAccessibleInputBytes - total) {
        return false;
    }
    total += bytes;
    return true;
}

[[nodiscard]] YuvError validate_total_input(const YuvLayout& layout) noexcept {
    std::size_t total{};
    const auto& first = layout.luma_or_packed;
    const auto& second = layout.chroma;
    if (!add_input(total, first.accessible_length) || !add_input(total, layout.other_input_bytes)) {
        return YuvError::input_too_large;
    }
    if (layout.format == YuvFormat::nv12) {
        const bool same_allocation = first.accessible_base == second.accessible_base &&
            first.accessible_length == second.accessible_length;
        if (!same_allocation && !add_input(total, second.accessible_length)) {
            return YuvError::input_too_large;
        }
    }
    return YuvError::none;
}

[[nodiscard]] YuvError validate_color(
    const YuvLayout& layout, const ColorSpec& color, ChromaMode mode) noexcept {
    if (color.matrix.value != YuvMatrix::bt601 && color.matrix.value != YuvMatrix::bt709) {
        return YuvError::unsupported_matrix;
    }
    if (color.range.value != YuvRange::limited && color.range.value != YuvRange::full) {
        return YuvError::unsupported_range;
    }
    if (mode == ChromaMode::replicate) {
        return YuvError::none;
    }
    const auto horizontal = color.horizontal_siting.value;
    if (mode != ChromaMode::linear ||
        (horizontal != ChromaSiting::cosited && horizontal != ChromaSiting::centred) ||
        (layout.format == YuvFormat::nv12 &&
         color.vertical_siting.value != ChromaSiting::centred)) {
        return YuvError::unsupported_siting;
    }
    return YuvError::none;
}

[[nodiscard]] std::int32_t load(const std::byte* row, std::int32_t offset) noexcept {
    return std::to_integer<std::int32_t>(row[offset]);
}

[[nodiscard]] const std::byte* row_at(const PlaneView& plane, std::int32_t row) noexcept {
    return plane.accessible_base + plane.first_row_offset +
        static_cast<std::size_t>(row) * static_cast<std::size_t>(plane.pitch);
}

} // namespace

YuvLayoutResult make_packed_yuv_layout(
    YuvFormat format,
    const std::byte* data,
    std::size_t length,
    std::int32_t width,
    std::int32_t height,
    std::size_t other_input_bytes) noexcept {
    YuvLayoutResult result;
    result.error = validate_shape(format, width, height);
    if (result.error != YuvError::none) {
        return result;
    }
    const auto pixels = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    const bool nv12 = format == YuvFormat::nv12;
    if (length != (nv12 ? pixels + pixels / 2U : pixels * 2U)) {
        result.error = YuvError::packed_length_mismatch;
        return result;
    }
    YuvLayout layout;
    layout.format = format;
    layout.width = width;
    layout.height = height;
    layout.other_input_bytes = other_input_bytes;
    layout.luma_or_packed =
        PlaneView{data, length, 0, nv12 ? std::int64_t{width} : std::int64_t{width} * 2};
    if (nv12) {
        layout.chroma = PlaneView{data, length, pixels, width};
    }
    result.error = validate_yuv_layout(layout);
    if (result.error == YuvError::none) {
        result.value = layout;
    }
    return result;
}

YuvError validate_yuv_layout(const YuvLayout& layout) noexcept {
    if (const auto error = validate_shape(layout.format, layout.width, layout.height);
        error != YuvError::none) {
        return error;
    }
    if (const auto error = validate_total_input(layout); error != YuvError::none) {
        return error;
    }
    const auto width = static_cast<std::uint64_t>(layout.width);
    const auto height = static_cast<std::uint64_t>(layout.height);
    AddressRange first;
    if (layout.format == YuvFormat::yuy2) {
        return validate_plane(layout.luma_or_packed, width * 2U, height, first);
    }
    AddressRange second;
    if (const auto error = validate_plane(layout.luma_or_packed, width, height, first);
        error != YuvError::none) {
        return error;
    }
    if (const auto error = validate_plane(layout.chroma, width, height / 2U, second);
        error != YuvError::none) {
        return error;
    }
    return first.begin < second.end && second.begin < first.end
        ? YuvError::planes_overlap
        : YuvError::none;
}

YuvFrameResult convert_yuv_to_rgba8(
    const YuvLayout& layout, const ColorSpec& color, ChromaMode chroma_mode) noexcept {
    if (const auto error = validate_yuv_layout(layout); error != YuvError::none) {
        return {std::nullopt, error};
    }
    if (const auto error = validate_color(layout, color, chroma_mode); error != YuvError::none) {
        return {std::nullopt, error};
    }

    const auto output_bytes = static_cast<std::size_t>(layout.width) *
        static_cast<std::size_t>(layout.height) * kBytesPerPixel;
    YuvFrameResult result;
    try {
        auto& created = result.value.emplace();
        created.width = layout.width;
        created.height = layout.height;
        created.pixels.resize(output_bytes);
    } catch (const std::bad_alloc&) {
        return {std::nullopt, YuvError::allocation_failed};
    } catch (const std::length_error&) {
        return {std::nullopt, YuvError::allocation_failed};
    }
    RgbaFrame& frame = *result.value;
    if (frame.pixels.capacity() > kMaxRgbaFrameBytes) {
        return {std::nullopt, YuvError::output_frame_too_large};
    }

    const bool yuy2 = layout.format == YuvFormat::yuy2;
    const bool linear = chroma_mode == ChromaMode::linear;
    const auto k = yuv_math::coefficients(color.matrix.value, color.range.value);
    const std::int32_t chroma_width = layout.width / 2;
    // Byte positions of luma and of the first Cb and Cr inside a row.
    const std::int32_t luma_step = yuy2 ? 2 : 1;
    const std::int32_t chroma_step = yuy2 ? 4 : 2;
    const std::int32_t cb_offset = yuy2 ? 1 : 0;
    const std::int32_t cr_offset = yuy2 ? 3 : 1;

    std::byte* output = frame.pixels.data();
    for (std::int32_t y = 0; y < layout.height; ++y) {
        const std::byte* const luma_row = row_at(layout.luma_or_packed, y);
        const std::byte* near_row = luma_row;
        const std::byte* far_row = luma_row;
        std::int32_t vertical_weight = 0;
        if (!yuy2) {
            near_row = far_row = row_at(layout.chroma, y / 2);
            if (linear) {
                const auto vertical =
                    yuv_math::axis_sample(y, layout.height / 2, ChromaSiting::centred);
                far_row = row_at(layout.chroma, vertical.far_index);
                vertical_weight = vertical.far_weight;
            }
        }
        for (std::int32_t x = 0; x < layout.width; ++x) {
            yuv_math::AxisSample horizontal{x / 2, x / 2, 0};
            if (linear) {
                horizontal =
                    yuv_math::axis_sample(x, chroma_width, color.horizontal_siting.value);
            }
            const std::int32_t near_column = horizontal.near_index * chroma_step;
            const std::int32_t far_column = horizontal.far_index * chroma_step;
            const auto chroma = [&](std::int32_t offset) noexcept {
                return yuv_math::interpolate(
                    load(near_row, near_column + offset),
                    load(near_row, far_column + offset),
                    load(far_row, near_column + offset),
                    load(far_row, far_column + offset),
                    horizontal.far_weight,
                    vertical_weight);
            };
            const auto rgb = yuv_math::to_rgb(
                k, load(luma_row, x * luma_step), chroma(cb_offset), chroma(cr_offset));
            output[0] = std::byte{rgb[0]};
            output[1] = std::byte{rgb[1]};
            output[2] = std::byte{rgb[2]};
            output[3] = std::byte{0xFF};
            output += kBytesPerPixel;
        }
    }
    return result;
}

} // namespace webcam_interface
