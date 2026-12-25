#include "media_foundation_format.hpp"

#include <mferror.h>
#include <mfidl.h>

#include <cstring>

namespace webcam_interface::windows {
namespace {

[[nodiscard]] std::optional<UINT32> read_uint32(IMFMediaType* type, const GUID& key) noexcept {
    UINT32 value{};
    return SUCCEEDED(type->GetUINT32(key, &value)) ? std::optional<UINT32>{value} : std::nullopt;
}

[[nodiscard]] TypeScan read_scan(IMFMediaType* type) noexcept {
    const auto mode = read_uint32(type, MF_MT_INTERLACE_MODE).value_or(0U);
    if (mode == MFVideoInterlace_Progressive) {
        return TypeScan::progressive;
    }
    return mode >= MFVideoInterlace_FieldInterleavedUpperFirst &&
            mode <= MFVideoInterlace_FieldSingleLower
        ? TypeScan::interlaced
        : TypeScan::unknown;
}

[[nodiscard]] ColorMetadata read_color(
    IMFMediaType* type, CameraFormat delivered, CameraFormat source_format) noexcept {
    ColorMetadata result;
    result.format = delivered == CameraFormat::nv12 ? YuvFormat::nv12 : YuvFormat::yuy2;
    result.source = source_format == CameraFormat::mjpeg
        ? YuvSource::mjpeg_decoder
        : YuvSource::camera;
    switch (read_uint32(type, MF_MT_YUV_MATRIX).value_or(0U)) {
    case MFVideoTransferMatrix_Unknown: result.matrix = DeclaredMatrix::absent; break;
    case MFVideoTransferMatrix_BT709: result.matrix = DeclaredMatrix::bt709; break;
    case MFVideoTransferMatrix_BT601: result.matrix = DeclaredMatrix::bt601; break;
    default: result.matrix = DeclaredMatrix::unsupported; break;
    }
    switch (read_uint32(type, MF_MT_VIDEO_NOMINAL_RANGE).value_or(0U)) {
    case MFNominalRange_Unknown: result.range = DeclaredRange::absent; break;
    case MFNominalRange_0_255: result.range = DeclaredRange::full; break;
    case MFNominalRange_16_235: result.range = DeclaredRange::limited; break;
    default: result.range = DeclaredRange::unsupported; break;
    }
    const auto siting = read_uint32(type, MF_MT_VIDEO_CHROMA_SITING).value_or(0U);
    if (siting != MFVideoChromaSubsampling_Unknown) {
        constexpr UINT32 known = MFVideoChromaSubsampling_ProgressiveChroma |
            MFVideoChromaSubsampling_Horizontally_Cosited |
            MFVideoChromaSubsampling_Vertically_Cosited |
            MFVideoChromaSubsampling_Vertically_AlignedChromaPlanes;
        const auto axis = [siting](UINT32 flag) {
            return (siting & flag) != 0U ? DeclaredSiting::cosited : DeclaredSiting::centred;
        };
        const bool recognised = (siting & ~known) == 0U;
        // Cb and Cr on different lines (DV PAL) cannot be described by one vertical position.
        const bool aligned =
            (siting & MFVideoChromaSubsampling_Vertically_AlignedChromaPlanes) != 0U;
        result.horizontal_siting = recognised
            ? axis(MFVideoChromaSubsampling_Horizontally_Cosited)
            : DeclaredSiting::unsupported;
        result.vertical_siting = recognised && aligned
            ? axis(MFVideoChromaSubsampling_Vertically_Cosited)
            : DeclaredSiting::unsupported;
    }
    return result;
}

// Cropping is not implemented, so any aperture other than the whole frame is refused.
[[nodiscard]] bool is_cropped(IMFMediaType* type, const CaptureMode& mode) noexcept {
    MFVideoArea area{};
    UINT32 size{};
    const HRESULT hr = type->GetBlob(
        MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof(area), &size);
    if (hr == MF_E_ATTRIBUTENOTFOUND) {
        return false;
    }
    return FAILED(hr) || size != sizeof(area) || area.OffsetX.value != 0 ||
        area.OffsetX.fract != 0 || area.OffsetY.value != 0 || area.OffsetY.fract != 0 ||
        area.Area.cx < 0 || area.Area.cy < 0 ||
        static_cast<std::uint32_t>(area.Area.cx) != mode.width ||
        static_cast<std::uint32_t>(area.Area.cy) != mode.height;
}

[[nodiscard]] std::string shape_problem(IMFMediaType* type, const CaptureMode& mode) {
    if (mode.width == 0 || mode.height == 0 ||
        mode.width > static_cast<std::uint32_t>(kMaxDimension) ||
        mode.height > static_cast<std::uint32_t>(kMaxDimension) ||
        std::uint64_t{mode.width} * mode.height * kBytesPerPixel > kMaxRgbaFrameBytes) {
        return "size is missing or outside the limits";
    }
    if (mode.format != CameraFormat::rgb32 && mode.width % 2U != 0U) {
        return "width is odd";
    }
    if (mode.format == CameraFormat::nv12 && mode.height % 2U != 0U) {
        return "height is odd";
    }
    if (read_scan(type) == TypeScan::interlaced) {
        return "video is interlaced";
    }
    return is_cropped(type, mode) ? "cropped display area is not supported" : std::string{};
}

} // namespace

CameraFormat camera_format(const GUID& subtype) noexcept {
    for (const auto format : {CameraFormat::rgb32, CameraFormat::yuy2, CameraFormat::nv12,
                              CameraFormat::mjpeg}) {
        if (IsEqualGUID(subtype, media_subtype(format))) {
            return format;
        }
    }
    return CameraFormat::other;
}

GUID media_subtype(CameraFormat format) noexcept {
    switch (format) {
    case CameraFormat::rgb32: return MFVideoFormat_RGB32;
    case CameraFormat::yuy2: return MFVideoFormat_YUY2;
    case CameraFormat::nv12: return MFVideoFormat_NV12;
    case CameraFormat::mjpeg: return MFVideoFormat_MJPG;
    case CameraFormat::other: break;
    }
    return GUID_NULL;
}

CaptureMode read_capture_mode(IMFMediaType* type, std::uint32_t index) noexcept {
    CaptureMode mode;
    mode.native_index = index;
    GUID major{};
    GUID subtype{};
    if (SUCCEEDED(type->GetGUID(MF_MT_MAJOR_TYPE, &major)) && IsEqualGUID(major, MFMediaType_Video) &&
        SUCCEEDED(type->GetGUID(MF_MT_SUBTYPE, &subtype))) {
        mode.format = camera_format(subtype);
    }
    if (FAILED(MFGetAttributeSize(type, MF_MT_FRAME_SIZE, &mode.width, &mode.height))) {
        mode.width = mode.height = 0;
    }
    if (FAILED(MFGetAttributeRatio(
            type, MF_MT_FRAME_RATE, &mode.rate_numerator, &mode.rate_denominator))) {
        mode.rate_numerator = mode.rate_denominator = 0;
    }
    return mode;
}

std::string native_mode_problem(IMFMediaType* type, const CaptureMode& mode) {
    if (mode.format == CameraFormat::other) {
        return "format is not supported";
    }
    if (auto problem = shape_problem(type, mode); !problem.empty()) {
        return problem;
    }
    // MJPEG colour is judged after decoding.
    if (mode.format == CameraFormat::yuy2 || mode.format == CameraFormat::nv12) {
        const auto color = resolve_color_spec(read_color(type, mode.format, mode.format));
        if (!color) {
            return "colour metadata: " + std::string(to_string(color.error));
        }
    }
    return {};
}

FrameFormatResult describe_output(
    IMFMediaType* type, CameraFormat source_format, const CaptureOptions& options) {
    const auto mode = read_capture_mode(type, 0);
    if (mode.format == CameraFormat::other || mode.format == CameraFormat::mjpeg) {
        return {std::nullopt, "delivered format cannot be converted"};
    }
    if (auto problem = shape_problem(type, mode); !problem.empty()) {
        return {std::nullopt, std::move(problem)};
    }
    FrameFormat result;
    result.delivered = mode.format;
    result.width = static_cast<std::int32_t>(mode.width);
    result.height = static_cast<std::int32_t>(mode.height);
    result.scan = read_scan(type);
    result.assume_progressive = options.assume_progressive;
    if (const auto stride = read_uint32(type, MF_MT_DEFAULT_STRIDE)) {
        result.stride = static_cast<std::int32_t>(*stride);
    }

    if (mode.format == CameraFormat::rgb32) {
        LONG computed{};
        if (!result.stride && SUCCEEDED(MFGetStrideForBitmapInfoHeader(
                MFVideoFormat_RGB32.Data1, mode.width, &computed))) {
            result.stride = computed;
        }
        const auto row = static_cast<std::int64_t>(mode.width) * 4;
        if (!result.stride || (*result.stride < row && *result.stride > -row)) {
            return {std::nullopt, "row stride is missing or too small"};
        }
        return {result, {}};
    }

    const auto color =
        resolve_color_spec(read_color(type, mode.format, source_format), options.color);
    if (!color) {
        return {std::nullopt, "colour metadata: " + std::string(to_string(color.error))};
    }
    result.color = color.value;
    result.chroma_mode = options.chroma_mode;
    // Linear interpolation does not support this siting; the format report shows the fallback.
    if (mode.format == CameraFormat::nv12 &&
        color.value.vertical_siting.value == ChromaSiting::cosited) {
        result.chroma_mode = ChromaMode::replicate;
    }
    return {result, {}};
}

} // namespace webcam_interface::windows
