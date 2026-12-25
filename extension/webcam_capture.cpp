#include "webcam_capture.hpp"

#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>

#include <chrono>
#include <cstring>
#include <exception>
#include <thread>
#include <utility>
#include <vector>

using namespace godot;
using namespace webcam_interface;
using namespace webcam_interface::windows;

namespace {

// Services whose Godot object is gone but whose camera may still be closing. Destroying a
// service waits for cleanup, so this is never done on the main thread while the game runs.
std::vector<std::unique_ptr<CaptureService>>& retired_services() {
    static std::vector<std::unique_ptr<CaptureService>> services;
    return services;
}

bool is_finished(const CaptureService& service) {
    return service.snapshot().cleanup_confirmed &&
        service.catalog().state != CatalogState::in_progress;
}

String text(const std::string& value) {
    return String::utf8(value.data(), static_cast<int64_t>(value.size()));
}

String text(std::string_view value) {
    return String::utf8(value.data(), static_cast<int64_t>(value.size()));
}

// A refusal must always say something, even if its own text could not be stored.
String reason(const NativeStatus& status) {
    return status.message.empty()
        ? String("Cameras are unavailable until the application restarts.")
        : text(status.message);
}

const char* name_of(CaptureState state) {
    switch (state) {
    case CaptureState::idle: return "idle";
    case CaptureState::starting: return "starting";
    case CaptureState::running: return "running";
    case CaptureState::stopping: return "stopping";
    case CaptureState::error: return "error";
    }
    return "error";
}

const char* name_of(CatalogState state) {
    switch (state) {
    case CatalogState::idle: return "idle";
    case CatalogState::in_progress: return "in_progress";
    case CatalogState::ready: return "ready";
    case CatalogState::failed: return "failed";
    }
    return "failed";
}

const char* name_of(FreshnessState state) {
    switch (state) {
    case FreshnessState::waiting: return "waiting";
    case FreshnessState::no_frame_received: return "no_frame";
    case FreshnessState::fresh: return "fresh";
    case FreshnessState::stale: return "stale";
    case FreshnessState::invalid_time: return "invalid_time";
    }
    return "invalid_time";
}

const char* name_of(ValueOrigin origin) {
    switch (origin) {
    case ValueOrigin::declared: return "declared";
    case ValueOrigin::assumed: return "assumed";
    case ValueOrigin::user_override: return "chosen";
    }
    return "assumed";
}

Dictionary describe(const CaptureFormat& format) {
    Dictionary result;
    result["width"] = static_cast<int64_t>(format.mode.width);
    result["height"] = static_cast<int64_t>(format.mode.height);
    result["frames_per_second"] = rate_group(format.mode) == RateGroup::unknown
        ? 0.0
        : static_cast<double>(format.mode.rate_numerator) / format.mode.rate_denominator;
    result["camera_format"] = text(to_string(format.mode.format));
    result["delivered_format"] = text(to_string(format.delivered));
    result["smooth_chroma"] = format.chroma_mode == ChromaMode::linear;
    result["progressive_assumed"] = format.assume_progressive;
    if (format.color) {
        result["matrix"] = format.color->matrix.value == YuvMatrix::bt601 ? "BT.601" : "BT.709";
        result["matrix_origin"] = name_of(format.color->matrix.origin);
        result["range"] = format.color->range.value == YuvRange::full ? "full" : "limited";
        result["range_origin"] = name_of(format.color->range.origin);
    }
    return result;
}

// Returns false for a name or value that is not one of the documented choices.
bool read_options(const Dictionary& input, CaptureOptions& output) {
    const Array names = input.keys();
    for (int64_t index = 0; index < names.size(); ++index) {
        const String name = names[index];
        if (name != "matrix" && name != "range" && name != "smooth_chroma" &&
            name != "assume_progressive") {
            return false;
        }
    }
    const String matrix = input.get("matrix", "auto");
    const String range = input.get("range", "auto");
    if (matrix == "bt601") {
        output.color.matrix = MatrixOverride::bt601;
    } else if (matrix == "bt709") {
        output.color.matrix = MatrixOverride::bt709;
    } else if (matrix != "auto") {
        return false;
    }
    if (range == "limited") {
        output.color.range = RangeOverride::limited;
    } else if (range == "full") {
        output.color.range = RangeOverride::full;
    } else if (range != "auto") {
        return false;
    }
    output.chroma_mode =
        static_cast<bool>(input.get("smooth_chroma", true)) ? ChromaMode::linear : ChromaMode::replicate;
    output.assume_progressive = static_cast<bool>(input.get("assume_progressive", false));
    return true;
}

} // namespace

WebcamCapture::WebcamCapture() {
    try {
        platform_ = std::make_shared<PreviewPlatform>(make_media_foundation_platform());
        service_ = std::make_unique<CaptureService>(platform_);
    } catch (const std::exception& exception) {
        last_error_ = String("Webcam service could not start: ") + exception.what();
    }
}

WebcamCapture::~WebcamCapture() {
    if (!service_) {
        return;
    }
    stop();
    try {
        auto& retired = retired_services();
        std::erase_if(retired, [](const auto& service) { return is_finished(*service); });
        retired.push_back(std::move(service_));
    } catch (...) {
        // Keep the service alive rather than blocking the main thread or unloading unsafely.
        static_cast<void>(service_.release());
    }
}

void WebcamCapture::finish_retired_services() noexcept {
    try {
        auto& retired = retired_services();
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        for (auto& service : retired) {
            while (!is_finished(*service) && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            if (!is_finished(*service)) {
                // Cleanup is unproven. The module stays loaded, so leaving the service alive
                // until the process ends is safe; destroying it could hang the exit.
                static_cast<void>(service.release());
            }
        }
        retired.clear();
    } catch (...) {
    }
}

bool WebcamCapture::refresh_devices(bool include_cameras) {
    last_error_ = String();
    if (!service_) {
        last_error_ = "Webcam service is unavailable.";
        return false;
    }
    // Do not change what a running enumeration includes.
    if (service_->catalog().state == CatalogState::in_progress) {
        last_error_ = "Device enumeration is already in progress.";
        return false;
    }
    platform_->set_cameras_included(include_cameras);
    const auto result = service_->begin_enumeration();
    if (!result) {
        last_error_ = reason(result.status);
    }
    return static_cast<bool>(result);
}

Dictionary WebcamCapture::get_catalog() const {
    Dictionary result;
    Array devices;
    if (!service_) {
        result["state"] = "failed";
        result["message"] = last_error_;
        result["devices"] = devices;
        return result;
    }
    const auto catalog = service_->catalog();
    for (const auto& device : catalog.devices) {
        devices.push_back(text(device.display_name));
    }
    result["state"] = name_of(catalog.state);
    result["message"] = text(catalog.status.message);
    result["devices"] = devices;
    return result;
}

bool WebcamCapture::start(int device_index, const Dictionary& options) {
    last_error_ = String();
    if (!service_) {
        last_error_ = "Webcam service is unavailable.";
        return false;
    }
    CaptureOptions capture_options;
    if (!read_options(options, capture_options)) {
        last_error_ = "Unknown option name or value.";
        return false;
    }
    const auto catalog = service_->catalog();
    if (device_index < 0 || static_cast<std::size_t>(device_index) >= catalog.devices.size()) {
        last_error_ = "Select a device first.";
        return false;
    }
    const auto started = service_->start(
        catalog.devices[static_cast<std::size_t>(device_index)].token, capture_options);
    if (!started) {
        last_error_ = reason(started.status);
        return false;
    }
    session_id_ = *started.value;
    last_sequence_ = 0;
    return true;
}

void WebcamCapture::stop() {
    if (service_ && session_id_ > 0) {
        // Stop is idempotent; a session that already ended needs nothing more.
        static_cast<void>(service_->stop(session_id_));
    }
}

Dictionary WebcamCapture::get_status() const {
    Dictionary result;
    if (!service_) {
        result["state"] = "error";
        result["message"] = last_error_;
        return result;
    }
    const auto snapshot = service_->snapshot();
    result["state"] = name_of(snapshot.state);
    result["message"] = text(snapshot.message);
    result["native_code"] = static_cast<int64_t>(snapshot.native_code);
    result["session_id"] = snapshot.session_id;
    result["cleanup_confirmed"] = snapshot.cleanup_confirmed;
    result["freshness"] = name_of(snapshot.freshness.state);
    result["frame_age_ms"] = static_cast<int64_t>(snapshot.freshness.age.count());
    result["format"] = snapshot.format ? describe(*snapshot.format) : Dictionary();
    return result;
}

Ref<Image> WebcamCapture::take_image() {
    if (!service_) {
        return {};
    }
    const auto packet = service_->take_latest();
    if (!packet || packet->identity.session_id != session_id_) {
        return {};
    }
    const auto& frame = packet->frame;
    PackedByteArray data;
    if (data.resize(static_cast<int64_t>(frame.pixels.size())) != 0) {
        last_error_ = "Not enough memory for the preview image.";
        return {};
    }
    std::memcpy(data.ptrw(), frame.pixels.data(), frame.pixels.size());
    last_sequence_ = packet->identity.sequence;
    return Image::create_from_data(frame.width, frame.height, false, Image::FORMAT_RGBA8, data);
}

void WebcamCapture::_bind_methods() {
    ClassDB::bind_method(D_METHOD("refresh_devices", "include_cameras"), &WebcamCapture::refresh_devices);
    ClassDB::bind_method(D_METHOD("get_catalog"), &WebcamCapture::get_catalog);
    ClassDB::bind_method(D_METHOD("start", "device_index", "options"), &WebcamCapture::start,
        DEFVAL(Dictionary()));
    ClassDB::bind_method(D_METHOD("stop"), &WebcamCapture::stop);
    ClassDB::bind_method(D_METHOD("get_status"), &WebcamCapture::get_status);
    ClassDB::bind_method(D_METHOD("take_image"), &WebcamCapture::take_image);
    ClassDB::bind_method(D_METHOD("get_last_sequence"), &WebcamCapture::get_last_sequence);
    ClassDB::bind_method(D_METHOD("get_last_error"), &WebcamCapture::get_last_error);
}
