#pragma once

// Internal seam around the process-wide Media Foundation and COM entry points.
// It is not part of the public interface. Offline tests replace it with fakes so that no test
// enumerates or activates a device.

#include "webcam_interface/windows_backend.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <mfidl.h>
#include <mfreadwrite.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>

namespace webcam_interface::windows {

struct MediaFoundationProcessState {
    // Held by the one owner or catalog thread that is using Media Foundation.
    std::timed_mutex gate;
    // How long to wait for the gate. An earlier capture may still be closing its camera.
    std::chrono::milliseconds gate_wait{5000};
    // Set after a failed MFShutdown. It is never cleared.
    std::atomic<bool> unusable{false};
};

class MediaFoundationApi {
public:
    virtual ~MediaFoundationApi() = default;

    [[nodiscard]] virtual MediaFoundationProcessState& process_state() noexcept = 0;
    virtual HRESULT co_initialize() noexcept = 0;
    virtual void co_uninitialize() noexcept = 0;
    virtual HRESULT mf_startup() noexcept = 0;
    virtual HRESULT mf_shutdown() noexcept = 0;
    virtual HRESULT enum_device_sources(
        IMFAttributes* attributes,
        IMFActivate*** activations,
        UINT32* count) noexcept = 0;
    virtual HRESULT create_device_source(
        IMFAttributes* attributes,
        IMFMediaSource** source) noexcept = 0;
    virtual HRESULT create_source_reader(
        IMFMediaSource* source,
        IMFAttributes* attributes,
        IMFSourceReader** reader) noexcept = 0;
    virtual HRESULT pin_module() noexcept = 0;
};

[[nodiscard]] std::shared_ptr<BackendPlatform> make_media_foundation_platform(
    std::shared_ptr<MediaFoundationApi> api);

} // namespace webcam_interface::windows
