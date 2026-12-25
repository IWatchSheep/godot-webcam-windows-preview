#pragma once

// Internal integer arithmetic for the scalar converter, separated so tests can check the
// matrix step and the chroma interpolation independently.

#include "webcam_interface/color_format.hpp"

#include <array>
#include <cstdint>

namespace webcam_interface::yuv_math {

struct Coefficients {
    std::int32_t luma;
    std::int32_t red_cr;
    std::int32_t green_cb;
    std::int32_t green_cr;
    std::int32_t blue_cb;
    std::int32_t luma_offset;
};

// Derived from the published Kr and Kb values, rounded to 13 fractional bits.
[[nodiscard]] constexpr Coefficients coefficients(YuvMatrix matrix, YuvRange range) noexcept {
    if (matrix == YuvMatrix::bt601) {
        return range == YuvRange::limited
            ? Coefficients{9539, 13075, -3209, -6660, 16525, 16}
            : Coefficients{8192, 11485, -2819, -5850, 14516, 0};
    }
    return range == YuvRange::limited
        ? Coefficients{9539, 14686, -1747, -4366, 17305, 16}
        : Coefficients{8192, 12901, -1535, -3835, 15201, 0};
}

[[nodiscard]] constexpr std::uint8_t round_and_clamp(std::int32_t value) noexcept {
    const std::int32_t rounded = (value + 4096) >> 13;
    return static_cast<std::uint8_t>(rounded < 0 ? 0 : (rounded > 255 ? 255 : rounded));
}

[[nodiscard]] constexpr std::array<std::uint8_t, 3> to_rgb(
    const Coefficients& k, std::int32_t y, std::int32_t cb, std::int32_t cr) noexcept {
    const std::int32_t luma = k.luma * (y - k.luma_offset);
    const std::int32_t d = cb - 128;
    const std::int32_t e = cr - 128;
    return {
        round_and_clamp(luma + k.red_cr * e),
        round_and_clamp(luma + k.green_cb * d + k.green_cr * e),
        round_and_clamp(luma + k.blue_cb * d)};
}

// Chroma columns and rows used for one output pixel, already clamped to the plane.
// Weights are out of 4: near gets 4 - far_weight.
struct AxisSample {
    std::int32_t near_index;
    std::int32_t far_index;
    std::int32_t far_weight;
};

[[nodiscard]] constexpr AxisSample axis_sample(
    std::int32_t position, std::int32_t chroma_count, ChromaSiting siting) noexcept {
    const std::int32_t near_index = position / 2;
    const bool odd = position % 2 != 0;
    if (siting == ChromaSiting::cosited) {
        const std::int32_t next = near_index + 1 < chroma_count ? near_index + 1 : near_index;
        return odd ? AxisSample{near_index, next, 2} : AxisSample{near_index, near_index, 0};
    }
    std::int32_t neighbour = odd ? near_index + 1 : near_index - 1;
    if (neighbour < 0 || neighbour >= chroma_count) {
        neighbour = near_index;
    }
    return AxisSample{near_index, neighbour, 1};
}

// One rounding only, to nearest with ties upward. Weights sum to 16.
[[nodiscard]] constexpr std::int32_t interpolate(
    std::int32_t near_near,
    std::int32_t near_far,
    std::int32_t far_near,
    std::int32_t far_far,
    std::int32_t horizontal_far_weight,
    std::int32_t vertical_far_weight) noexcept {
    const std::int32_t near_row =
        (4 - horizontal_far_weight) * near_near + horizontal_far_weight * near_far;
    const std::int32_t far_row =
        (4 - horizontal_far_weight) * far_near + horizontal_far_weight * far_far;
    return ((4 - vertical_far_weight) * near_row + vertical_far_weight * far_row + 8) / 16;
}

} // namespace webcam_interface::yuv_math
