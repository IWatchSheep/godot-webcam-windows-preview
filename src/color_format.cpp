#include "webcam_interface/color_format.hpp"

namespace webcam_interface {
namespace {

[[nodiscard]] ColorValue<ChromaSiting> resolve_siting(
    DeclaredSiting declared, SitingOverride override_value, ChromaSiting assumption) noexcept {
    if (override_value != SitingOverride::automatic) {
        return {override_value == SitingOverride::cosited ? ChromaSiting::cosited
                                                          : ChromaSiting::centred,
                ValueOrigin::user_override};
    }
    if (declared != DeclaredSiting::absent) {
        return {declared == DeclaredSiting::cosited ? ChromaSiting::cosited
                                                    : ChromaSiting::centred,
                ValueOrigin::declared};
    }
    return {assumption, ValueOrigin::assumed};
}

} // namespace

ColorSpecResult resolve_color_spec(
    const ColorMetadata& metadata, const ColorOverrides& overrides) noexcept {
    const bool yuy2 = metadata.format == YuvFormat::yuy2;
    if (metadata.matrix == DeclaredMatrix::unsupported) {
        return {{}, YuvError::unsupported_matrix};
    }
    if (metadata.range == DeclaredRange::unsupported) {
        return {{}, YuvError::unsupported_range};
    }
    if (metadata.horizontal_siting == DeclaredSiting::unsupported ||
        (!yuy2 && metadata.vertical_siting == DeclaredSiting::unsupported)) {
        return {{}, YuvError::unsupported_siting};
    }

    const bool mjpeg = metadata.source == YuvSource::mjpeg_decoder;
    ColorSpec spec;
    spec.source = metadata.source;

    if (overrides.matrix != MatrixOverride::automatic) {
        spec.matrix = {overrides.matrix == MatrixOverride::bt601 ? YuvMatrix::bt601
                                                                 : YuvMatrix::bt709,
                       ValueOrigin::user_override};
    } else if (metadata.matrix != DeclaredMatrix::absent) {
        spec.matrix = {metadata.matrix == DeclaredMatrix::bt601 ? YuvMatrix::bt601
                                                                : YuvMatrix::bt709,
                       ValueOrigin::declared};
    } else {
        spec.matrix = {YuvMatrix::bt601, ValueOrigin::assumed};
    }

    if (overrides.range != RangeOverride::automatic) {
        spec.range = {overrides.range == RangeOverride::full ? YuvRange::full : YuvRange::limited,
                      ValueOrigin::user_override};
    } else if (metadata.range != DeclaredRange::absent) {
        spec.range = {metadata.range == DeclaredRange::full ? YuvRange::full : YuvRange::limited,
                      ValueOrigin::declared};
    } else {
        spec.range = {mjpeg ? YuvRange::full : YuvRange::limited, ValueOrigin::assumed};
    }

    spec.horizontal_siting = resolve_siting(
        metadata.horizontal_siting,
        overrides.horizontal_siting,
        mjpeg ? ChromaSiting::centred : ChromaSiting::cosited);
    // Every YUY2 row has its own chroma, so vertical siting has no meaning there.
    spec.vertical_siting = yuy2
        ? ColorValue<ChromaSiting>{ChromaSiting::not_applicable, ValueOrigin::assumed}
        : resolve_siting(
              metadata.vertical_siting, overrides.vertical_siting, ChromaSiting::centred);
    return {spec, YuvError::none};
}

std::string_view to_string(YuvError error) noexcept {
    switch (error) {
    case YuvError::none: return "None";
    case YuvError::null_buffer: return "NullBuffer";
    case YuvError::invalid_format: return "InvalidFormat";
    case YuvError::invalid_dimensions: return "InvalidDimensions";
    case YuvError::odd_dimensions: return "OddDimensions";
    case YuvError::dimension_limit_exceeded: return "DimensionLimitExceeded";
    case YuvError::output_frame_too_large: return "OutputFrameTooLarge";
    case YuvError::input_too_large: return "InputTooLarge";
    case YuvError::pitch_not_positive: return "PitchNotPositive";
    case YuvError::pitch_too_small: return "PitchTooSmall";
    case YuvError::arithmetic_overflow: return "ArithmeticOverflow";
    case YuvError::address_range_overflow: return "AddressRangeOverflow";
    case YuvError::row_out_of_bounds: return "RowOutOfBounds";
    case YuvError::planes_overlap: return "PlanesOverlap";
    case YuvError::packed_length_mismatch: return "PackedLengthMismatch";
    case YuvError::allocation_failed: return "AllocationFailed";
    case YuvError::unsupported_matrix: return "UnsupportedMatrix";
    case YuvError::unsupported_range: return "UnsupportedRange";
    case YuvError::unsupported_siting: return "UnsupportedSiting";
    }
    return "UnknownYuvError";
}

} // namespace webcam_interface
