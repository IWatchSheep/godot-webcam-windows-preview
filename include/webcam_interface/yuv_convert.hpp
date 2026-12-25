#pragma once

// Portable scalar YUY2 and NV12 conversion to the canonical RGBA8 frame.
// This is the reference: any later SIMD version must match it byte for byte.

#include "webcam_interface/color_format.hpp"
#include "webcam_interface/frame.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>

namespace webcam_interface {

// The caller guarantees that [accessible_base, +accessible_length) is readable and stays locked.
struct PlaneView {
    const std::byte* accessible_base{};
    std::size_t accessible_length{};
    std::size_t first_row_offset{};
    std::int64_t pitch{};
};

struct YuvLayout {
    YuvFormat format{YuvFormat::yuy2};
    std::int32_t width{};
    std::int32_t height{};
    PlaneView luma_or_packed;
    PlaneView chroma; // NV12 only. Its position must come from known geometry, never from a length.
    // Other input memory held for this frame, such as a locked source of a temporary copy.
    std::size_t other_input_bytes{};
};

struct YuvLayoutResult {
    YuvLayout value;
    YuvError error{YuvError::none};
    [[nodiscard]] explicit operator bool() const noexcept { return error == YuvError::none; }
};

struct YuvFrameResult {
    std::optional<RgbaFrame> value;
    YuvError error{YuvError::none};
    [[nodiscard]] explicit operator bool() const noexcept { return value.has_value(); }
};

// Describes a tightly packed frame. The length must match the packed size exactly.
[[nodiscard]] YuvLayoutResult make_packed_yuv_layout(
    YuvFormat format,
    const std::byte* data,
    std::size_t length,
    std::int32_t width,
    std::int32_t height,
    std::size_t other_input_bytes = 0) noexcept;

// Checks everything without reading pixels or allocating.
[[nodiscard]] YuvError validate_yuv_layout(const YuvLayout& layout) noexcept;

// Validates first. A failure never returns a partial frame. Linear mode supports vertically
// centred NV12 only; vertically co-sited NV12 returns unsupported_siting.
[[nodiscard]] YuvFrameResult convert_yuv_to_rgba8(
    const YuvLayout& layout,
    const ColorSpec& color,
    ChromaMode chroma_mode) noexcept;

} // namespace webcam_interface
