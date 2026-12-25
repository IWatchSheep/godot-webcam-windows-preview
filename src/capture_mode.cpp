#include "webcam_interface/capture_mode.hpp"

namespace webcam_interface {
namespace {

constexpr std::uint32_t kTargetWidth = 640;
constexpr std::uint32_t kTargetHeight = 480;

// Returns -1, 0 or 1. Lower values come first.
template <typename T>
[[nodiscard]] int ascending(T left, T right) noexcept {
    return left < right ? -1 : (right < left ? 1 : 0);
}

[[nodiscard]] int size_group(const CaptureMode& mode) noexcept {
    if (mode.width == kTargetWidth && mode.height == kTargetHeight) {
        return 0;
    }
    return mode.width >= kTargetWidth && mode.height >= kTargetHeight ? 1 : 2;
}

[[nodiscard]] int compare_size(const CaptureMode& left, const CaptureMode& right) noexcept {
    const int group = size_group(left);
    if (const int order = ascending(group, size_group(right)); order != 0) {
        return order;
    }
    const int direction = group == 2 ? -1 : 1;
    const auto area = [](const CaptureMode& mode) {
        return std::uint64_t{mode.width} * mode.height;
    };
    if (const int order = ascending(area(left), area(right)); order != 0) {
        return order * direction;
    }
    const auto not_four_by_three = [](const CaptureMode& mode) {
        return std::uint64_t{mode.width} * 3U == std::uint64_t{mode.height} * 4U ? 0 : 1;
    };
    if (const int order = ascending(not_four_by_three(left), not_four_by_three(right));
        order != 0) {
        return order;
    }
    if (const int order = ascending(left.width, right.width); order != 0) {
        return order * direction;
    }
    return ascending(left.height, right.height) * direction;
}

[[nodiscard]] int compare_rate_group(const CaptureMode& left, const CaptureMode& right) noexcept {
    const auto group = rate_group(left);
    if (const int order = ascending(static_cast<int>(group), static_cast<int>(rate_group(right)));
        order != 0) {
        return order;
    }
    if (group == RateGroup::unknown) {
        return 0;
    }
    const int order = ascending(*rounded_rate(left), *rounded_rate(right));
    return group == RateGroup::preferred || group == RateGroup::below_preferred ? -order : order;
}

} // namespace

std::optional<std::uint64_t> rounded_rate(const CaptureMode& mode) noexcept {
    if (mode.rate_numerator == 0 || mode.rate_denominator == 0) {
        return std::nullopt;
    }
    const std::uint64_t denominator = mode.rate_denominator;
    return (2U * std::uint64_t{mode.rate_numerator} + denominator) / (2U * denominator);
}

RateGroup rate_group(const CaptureMode& mode) noexcept {
    const auto rate = rounded_rate(mode);
    if (!rate) {
        return RateGroup::unknown;
    }
    if (*rate < 24U) {
        return RateGroup::below_preferred;
    }
    if (*rate <= 30U) {
        return RateGroup::preferred;
    }
    return *rate <= 60U ? RateGroup::above_preferred : RateGroup::very_high;
}

bool capture_mode_before(const CaptureMode& left, const CaptureMode& right) noexcept {
    if (const int order = compare_size(left, right); order != 0) {
        return order < 0;
    }
    if (const int order = compare_rate_group(left, right); order != 0) {
        return order < 0;
    }
    if (const int order = ascending(static_cast<int>(left.format), static_cast<int>(right.format));
        order != 0) {
        return order < 0;
    }
    if (rate_group(left) != RateGroup::unknown) {
        // Exact rates compared as fractions; both products fit 64 bits. Higher comes first.
        const auto a = std::uint64_t{left.rate_numerator} * right.rate_denominator;
        const auto b = std::uint64_t{right.rate_numerator} * left.rate_denominator;
        if (a != b) {
            return a > b;
        }
    }
    return left.native_index < right.native_index;
}

ScanType classify_scan(TypeScan type, std::optional<bool> sample_interlaced) noexcept {
    if (type == TypeScan::interlaced || sample_interlaced == true) {
        return ScanType::interlaced;
    }
    if (sample_interlaced == false || type == TypeScan::progressive) {
        return ScanType::progressive;
    }
    return ScanType::ambiguous;
}

std::string_view to_string(CameraFormat format) noexcept {
    switch (format) {
    case CameraFormat::rgb32: return "RGB32";
    case CameraFormat::yuy2: return "YUY2";
    case CameraFormat::nv12: return "NV12";
    case CameraFormat::mjpeg: return "MJPEG";
    case CameraFormat::other: return "Other";
    }
    return "Other";
}

} // namespace webcam_interface
