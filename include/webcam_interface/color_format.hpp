#pragma once

// Portable colour description for YUV input. No Windows types.

#include <cstdint>
#include <string_view>

namespace webcam_interface {

enum class YuvFormat { yuy2, nv12 };
enum class YuvMatrix { bt601, bt709 };
enum class YuvRange { limited, full };
enum class ChromaSiting { cosited, centred, not_applicable };
enum class ChromaMode { replicate, linear };
enum class ValueOrigin { declared, assumed, user_override };

// What delivered the YUV data. It selects the assumptions for missing metadata.
enum class YuvSource { camera, mjpeg_decoder };

// Metadata as reported. "unsupported" is a known value this project does not convert.
enum class DeclaredMatrix { absent, bt601, bt709, unsupported };
enum class DeclaredRange { absent, limited, full, unsupported };
enum class DeclaredSiting { absent, cosited, centred, unsupported };

// User choices, kept in memory only. "automatic" leaves the declared or assumed value in place.
enum class MatrixOverride { automatic, bt601, bt709 };
enum class RangeOverride { automatic, limited, full };
enum class SitingOverride { automatic, cosited, centred };

struct ColorMetadata {
    YuvFormat format{YuvFormat::yuy2};
    YuvSource source{YuvSource::camera};
    DeclaredMatrix matrix{DeclaredMatrix::absent};
    DeclaredRange range{DeclaredRange::absent};
    DeclaredSiting horizontal_siting{DeclaredSiting::absent};
    DeclaredSiting vertical_siting{DeclaredSiting::absent};
};

struct ColorOverrides {
    MatrixOverride matrix{MatrixOverride::automatic};
    RangeOverride range{RangeOverride::automatic};
    SitingOverride horizontal_siting{SitingOverride::automatic};
    SitingOverride vertical_siting{SitingOverride::automatic};
};

template <typename T>
struct ColorValue {
    T value{};
    ValueOrigin origin{ValueOrigin::assumed};
};

struct ColorSpec {
    ColorValue<YuvMatrix> matrix;
    ColorValue<YuvRange> range;
    ColorValue<ChromaSiting> horizontal_siting;
    ColorValue<ChromaSiting> vertical_siting;
    // For MJPEG, "declared" means declared by the decoder, not proven for the camera.
    YuvSource source{YuvSource::camera};
};

enum class YuvError {
    none,
    null_buffer,
    invalid_format,
    invalid_dimensions,
    odd_dimensions,
    dimension_limit_exceeded,
    output_frame_too_large,
    input_too_large,
    pitch_not_positive,
    pitch_too_small,
    arithmetic_overflow,
    address_range_overflow,
    row_out_of_bounds,
    planes_overlap,
    packed_length_mismatch,
    allocation_failed,
    unsupported_matrix,
    unsupported_range,
    unsupported_siting
};

struct ColorSpecResult {
    ColorSpec value;
    YuvError error{YuvError::none};
    [[nodiscard]] explicit operator bool() const noexcept { return error == YuvError::none; }
};

// Applies overrides, then declared values, then documented assumptions. Every value keeps its
// origin. Unsupported declared metadata is always rejected, even when an override is set.
[[nodiscard]] ColorSpecResult resolve_color_spec(
    const ColorMetadata& metadata,
    const ColorOverrides& overrides = {}) noexcept;

[[nodiscard]] std::string_view to_string(YuvError error) noexcept;

} // namespace webcam_interface
