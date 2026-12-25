#pragma once

// Internal: turns Media Foundation media types into portable, fully checked descriptions.

#include "webcam_interface/windows_backend.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <mfapi.h>
#include <mfobjects.h>

#include <cstdint>
#include <optional>
#include <string>

namespace webcam_interface::windows {

// Everything needed to interpret one frame. It is built completely and replaced as one unit.
struct FrameFormat {
    CameraFormat delivered{CameraFormat::other};
    std::int32_t width{};
    std::int32_t height{};
    // RGB32: always known. YUV: only what the type declares.
    std::optional<std::int32_t> stride;
    ColorSpec color;
    ChromaMode chroma_mode{ChromaMode::replicate};
    TypeScan scan{TypeScan::unknown};
    bool assume_progressive{};
};

struct FrameFormatResult {
    std::optional<FrameFormat> value;
    std::string reason;
};

[[nodiscard]] CameraFormat camera_format(const GUID& subtype) noexcept;
[[nodiscard]] GUID media_subtype(CameraFormat format) noexcept;

// Reads size, rate and format. Missing values stay zero or "other".
[[nodiscard]] CaptureMode read_capture_mode(IMFMediaType* type, std::uint32_t index) noexcept;

// Returns why a native mode cannot be used, or an empty string.
[[nodiscard]] std::string native_mode_problem(IMFMediaType* type, const CaptureMode& mode);

// Describes the frames the Source Reader will deliver. source_format is what the camera sends.
[[nodiscard]] FrameFormatResult describe_output(
    IMFMediaType* type, CameraFormat source_format, const CaptureOptions& options);

} // namespace webcam_interface::windows
