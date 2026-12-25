#pragma once

#include "webcam_interface/preview_platform.hpp"

#include <godot_cpp/classes/image.hpp>
#include <godot_cpp/classes/ref_counted.hpp>
#include <godot_cpp/variant/dictionary.hpp>
#include <godot_cpp/variant/string.hpp>

#include <memory>

// Thin Godot adapter over CaptureService. Every method returns promptly and is meant to be
// called from the main thread. It applies no colour effect.
class WebcamCapture final : public godot::RefCounted {
    GDCLASS(WebcamCapture, godot::RefCounted)

public:
    WebcamCapture();
    ~WebcamCapture() override;

    // Lists devices without blocking; poll get_catalog(). With include_cameras false, only the
    // built-in test pattern is listed and Windows is not asked for cameras.
    bool refresh_devices(bool include_cameras);
    godot::Dictionary get_catalog() const;

    // Options: matrix ("auto", "bt601", "bt709"), range ("auto", "limited", "full"),
    // smooth_chroma (bool), assume_progressive (bool).
    bool start(int device_index, const godot::Dictionary& options);
    void stop();

    godot::Dictionary get_status() const;
    // The newest frame that was not taken before, or null.
    godot::Ref<godot::Image> take_image();
    int64_t get_last_sequence() const { return last_sequence_; }
    godot::String get_last_error() const { return last_error_; }

    // Called once when the extension is unloaded.
    static void finish_retired_services() noexcept;

protected:
    static void _bind_methods();

private:
    std::shared_ptr<webcam_interface::windows::PreviewPlatform> platform_;
    std::unique_ptr<webcam_interface::windows::CaptureService> service_;
    std::int64_t session_id_{};
    std::int64_t last_sequence_{};
    godot::String last_error_;
};
