#include "webcam_interface/preview_platform.hpp"

#include "webcam_interface/yuv_convert.hpp"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>

namespace webcam_interface::windows {
namespace {

constexpr const wchar_t* kTestPatternLink = L"webcam-interface:test-pattern";
constexpr std::int32_t kFailure = static_cast<std::int32_t>(0x80004005U);
constexpr auto kFramePeriod = std::chrono::nanoseconds{33'333'333};

struct Yuv {
    std::uint8_t y;
    std::uint8_t cb;
    std::uint8_t cr;
};

// BT.601 limited-range white, yellow, cyan, green, magenta, red, blue and black.
constexpr std::array<Yuv, 8> kBars{{
    {235, 128, 128}, {210, 16, 146}, {170, 166, 16}, {145, 54, 34},
    {106, 202, 222}, {81, 90, 240}, {41, 240, 110}, {16, 128, 128}}};

// Colour bars above a grey band with one white block that moves right.
[[nodiscard]] std::vector<std::byte> draw_pattern(std::uint64_t frame) {
    constexpr std::int32_t band_top = kTestPatternHeight - 80;
    constexpr std::int32_t block = 40;
    const auto block_left = static_cast<std::int32_t>(
        (frame * 4U) % static_cast<std::uint64_t>(kTestPatternWidth - block));
    std::vector<std::byte> data(
        static_cast<std::size_t>(kTestPatternWidth) * kTestPatternHeight * 2U);
    auto* output = data.data();
    for (std::int32_t y = 0; y < kTestPatternHeight; ++y) {
        for (std::int32_t x = 0; x < kTestPatternWidth; x += 2) {
            Yuv color = kBars[static_cast<std::size_t>(x * 8 / kTestPatternWidth)];
            if (y >= band_top) {
                const bool inside = x >= block_left && x < block_left + block;
                color = Yuv{static_cast<std::uint8_t>(inside ? 235 : 60), 128, 128};
            }
            output[0] = std::byte{color.y};
            output[1] = std::byte{color.cb};
            output[2] = std::byte{color.y};
            output[3] = std::byte{color.cr};
            output += 4;
        }
    }
    return data;
}

// Follows the same asynchronous rules as a Source Reader: one read at a time, completed on
// another thread, and Flush cancels a read that has not completed.
class TestPatternSession final : public NativeCaptureSession {
public:
    explicit TestPatternSession(const CaptureOptions& options) : options_(options) {}
    ~TestPatternSession() override { join(); }

    NativeStatus initialize(
        std::shared_ptr<CaptureCallbacks> callbacks,
        const std::function<bool()>& stop_requested) override {
        if (stop_requested()) {
            return NativeStatus::failure(kFailure, "Capture startup stopped by request.");
        }
        ColorMetadata metadata;
        metadata.format = YuvFormat::yuy2;
        metadata.matrix = DeclaredMatrix::bt601;
        metadata.range = DeclaredRange::limited;
        metadata.horizontal_siting = DeclaredSiting::cosited;
        const auto color = resolve_color_spec(metadata, options_.color);
        if (!color) {
            return NativeStatus::failure(kFailure, "Test pattern colour description was rejected.");
        }
        color_ = color.value;
        callbacks_ = std::move(callbacks);
        worker_ = std::thread([this]() { run(); });
        created_ = true;
        return NativeStatus::success();
    }

    [[nodiscard]] std::uint32_t video_stream_index() const noexcept override { return 0; }
    [[nodiscard]] std::optional<MonotonicClock::duration>
    nominal_frame_period() const noexcept override {
        return std::chrono::duration_cast<MonotonicClock::duration>(kFramePeriod);
    }
    [[nodiscard]] std::optional<CaptureFormat> format() const override {
        CaptureFormat result;
        result.mode = CaptureMode{static_cast<std::uint32_t>(kTestPatternWidth),
            static_cast<std::uint32_t>(kTestPatternHeight), 30, 1, CameraFormat::yuy2, 0};
        result.delivered = CameraFormat::yuy2;
        result.color = color_;
        result.chroma_mode = options_.chroma_mode;
        result.declared_scan = TypeScan::progressive;
        return result;
    }

    std::int32_t read_sample() noexcept override {
        {
            std::lock_guard lock(gate_);
            read_pending_ = true;
        }
        changed_.notify_all();
        return 0;
    }
    std::int32_t flush() noexcept override {
        {
            // A frame that is already on its way must finish first, or it would arrive after the
            // session has forgotten the read it belongs to.
            std::unique_lock lock(gate_);
            read_pending_ = false;
            changed_.wait(lock, [this]() { return !delivering_; });
        }
        callbacks_->begin_flush().complete_flush(kAllStreams);
        return 0;
    }
    NativeStatus revalidate_current_media_type() override { return NativeStatus::success(); }
    [[nodiscard]] bool reader_was_created() const noexcept override { return created_; }
    void release_reader_and_callback_references() noexcept override {
        join();
        callbacks_.reset();
    }
    [[nodiscard]] bool source_was_created() const noexcept override { return created_; }
    NativeStatus shutdown_source_once() noexcept override {
        created_ = false;
        return NativeStatus::success();
    }
    NativeStatus finish_media_foundation() noexcept override { return NativeStatus::success(); }
    [[nodiscard]] bool owner_must_remain_alive() const noexcept override { return false; }

private:
    void join() noexcept {
        {
            std::lock_guard lock(gate_);
            stopping_ = true;
        }
        changed_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    void run() noexcept {
        auto due = MonotonicClock::now();
        for (std::uint64_t frame = 0;; ++frame) {
            {
                std::unique_lock lock(gate_);
                changed_.wait_until(lock, due, [this]() { return stopping_; });
                changed_.wait(lock, [this]() { return stopping_ || read_pending_; });
                if (stopping_) {
                    return;
                }
                read_pending_ = false;
                delivering_ = true;
            }
            const auto now = MonotonicClock::now();
            due = std::max(due + std::chrono::duration_cast<MonotonicClock::duration>(kFramePeriod), now);
            deliver(frame, now);
            {
                std::lock_guard lock(gate_);
                delivering_ = false;
            }
            changed_.notify_all();
        }
    }

    void deliver(std::uint64_t frame, MonotonicClock::time_point now) noexcept {
        auto invocation = callbacks_->begin_read(0, 0, 0, true, now);
        ReadNotification notification;
        notification.received_at = now;
        if (invocation.may_process_sample()) {
            try {
                const auto data = draw_pattern(frame);
                const auto layout = make_packed_yuv_layout(YuvFormat::yuy2, data.data(), data.size(),
                    kTestPatternWidth, kTestPatternHeight);
                notification.frame =
                    convert_yuv_to_rgba8(layout.value, color_, options_.chroma_mode).value;
            } catch (...) {
                notification.frame.reset();
            }
            if (!notification.frame) {
                notification.status = kFailure;
            }
        }
        invocation.complete_read(std::move(notification));
    }

    CaptureOptions options_;
    ColorSpec color_;
    std::shared_ptr<CaptureCallbacks> callbacks_;
    std::mutex gate_;
    std::condition_variable changed_;
    bool read_pending_{};
    bool delivering_{};
    bool stopping_{};
    bool created_{};
    std::thread worker_;
};

} // namespace

PreviewPlatform::PreviewPlatform(std::shared_ptr<BackendPlatform> cameras)
    : cameras_(std::move(cameras)) {
    if (!cameras_) {
        throw std::invalid_argument("PreviewPlatform requires a camera platform.");
    }
}

NativeStatus PreviewPlatform::device_availability(const NativeDevice& device) const noexcept {
    return device.symbolic_link == kTestPatternLink
        ? NativeStatus::success()
        : cameras_->device_availability(device);
}

BackendResult<std::vector<NativeDevice>> PreviewPlatform::enumerate_video_devices() {
    BackendResult<std::vector<NativeDevice>> result{
        std::vector<NativeDevice>{}, NativeStatus::success()};
    if (cameras_included_.load()) {
        try {
            result = cameras_->enumerate_video_devices();
        } catch (...) {
            result = {std::nullopt, NativeStatus::failure(kFailure, {})};
        }
        if (!result) {
            // The test pattern still works, so the camera problem becomes a warning.
            result.value.emplace();
            result.status.succeeded = true;
            if (result.status.message.empty()) {
                result.status.message = "Device enumeration failed.";
            }
        }
    }
    result.value->push_back(NativeDevice{"Test pattern (no camera)", kTestPatternLink});
    return result;
}

std::unique_ptr<NativeCaptureSession> PreviewPlatform::create_session(
    const NativeDevice& device, const CaptureOptions& options, NativeStatus& status) {
    if (device.symbolic_link != kTestPatternLink) {
        return cameras_->create_session(device, options, status);
    }
    status = NativeStatus::success();
    return std::make_unique<TestPatternSession>(options);
}

} // namespace webcam_interface::windows
