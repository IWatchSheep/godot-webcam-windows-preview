#pragma once

#include "webcam_interface/windows_backend.hpp"

#include <atomic>
#include <memory>

namespace webcam_interface::windows {

inline constexpr std::int32_t kTestPatternWidth = 640;
inline constexpr std::int32_t kTestPatternHeight = 480;

// Offers a built-in moving test pattern beside the real cameras. The pattern is YUY2 video that
// passes through the normal colour converter and session code, so it needs no camera.
class PreviewPlatform final : public BackendPlatform {
public:
    explicit PreviewPlatform(std::shared_ptr<BackendPlatform> cameras);

    // When false, enumeration returns only the test pattern and makes no device call.
    void set_cameras_included(bool included) noexcept { cameras_included_.store(included); }

    // The test pattern never depends on the cameras.
    [[nodiscard]] NativeStatus device_availability(const NativeDevice& device) const noexcept override;
    // If the cameras cannot be listed, returns the test pattern alone with a warning message.
    BackendResult<std::vector<NativeDevice>> enumerate_video_devices() override;
    [[nodiscard]] std::unique_ptr<NativeCaptureSession> create_session(
        const NativeDevice& device,
        const CaptureOptions& options,
        NativeStatus& status) override;

private:
    std::shared_ptr<BackendPlatform> cameras_;
    std::atomic<bool> cameras_included_{false};
};

} // namespace webcam_interface::windows
