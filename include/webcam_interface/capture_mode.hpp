#pragma once

// Portable camera-mode ordering and interlace classification. No Windows types.

#include <cstdint>
#include <optional>
#include <string_view>

namespace webcam_interface {

enum class CameraFormat { rgb32, yuy2, nv12, mjpeg, other };

struct CaptureMode {
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t rate_numerator{};
    std::uint32_t rate_denominator{};
    CameraFormat format{CameraFormat::other};
    std::uint32_t native_index{};
};

enum class RateGroup { preferred, above_preferred, below_preferred, very_high, unknown };

// Rate rounded to the nearest whole frame per second, or nothing if it is missing.
[[nodiscard]] std::optional<std::uint64_t> rounded_rate(const CaptureMode& mode) noexcept;
[[nodiscard]] RateGroup rate_group(const CaptureMode& mode) noexcept;

// Strict order: true if left should be tried before right. Two modes are only equivalent when
// they have the same native index and the same values.
[[nodiscard]] bool capture_mode_before(const CaptureMode& left, const CaptureMode& right) noexcept;

enum class TypeScan { unknown, progressive, interlaced };
enum class ScanType { progressive, interlaced, ambiguous };

// sample_interlaced is the per-sample attribute, or nothing when the sample does not carry it.
[[nodiscard]] ScanType classify_scan(
    TypeScan type, std::optional<bool> sample_interlaced) noexcept;

[[nodiscard]] std::string_view to_string(CameraFormat format) noexcept;

} // namespace webcam_interface
