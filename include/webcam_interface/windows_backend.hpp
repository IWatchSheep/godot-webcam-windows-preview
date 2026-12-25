#pragma once

#include "webcam_interface/capture_mode.hpp"
#include "webcam_interface/color_format.hpp"
#include "webcam_interface/freshness.hpp"
#include "webcam_interface/identity.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace webcam_interface::windows {

namespace detail {
struct SessionControl;
} // namespace detail

inline constexpr std::uint32_t kFlagError = 0x00000001U;
inline constexpr std::uint32_t kFlagEndOfStream = 0x00000002U;
inline constexpr std::uint32_t kFlagNewStream = 0x00000004U;
inline constexpr std::uint32_t kFlagNativeMediaTypeChanged = 0x00000010U;
inline constexpr std::uint32_t kFlagCurrentMediaTypeChanged = 0x00000020U;
inline constexpr std::uint32_t kFlagStreamTick = 0x00000100U;
inline constexpr std::uint32_t kFlagAllEffectsRemoved = 0x00000200U;
inline constexpr std::uint32_t kAllStreams = 0xFFFFFFFEU;

enum class CaptureState {
    idle,
    starting,
    running,
    stopping,
    error
};

struct NativeStatus {
    bool succeeded{true};
    bool cleanup_confirmed{true};
    std::int32_t native_code{};
    std::string message;

    [[nodiscard]] static NativeStatus success() noexcept;
    [[nodiscard]] static NativeStatus failure(std::int32_t code, std::string message);
    [[nodiscard]] static NativeStatus cleanup_pending(std::int32_t code, std::string message);
};

template <typename T>
struct BackendResult {
    std::optional<T> value;
    NativeStatus status;

    [[nodiscard]] explicit operator bool() const noexcept {
        return value.has_value() && status.succeeded;
    }
};

// Choices made for one session. They are kept in memory only.
struct CaptureOptions {
    ColorOverrides color;
    ChromaMode chroma_mode{ChromaMode::linear};
    // Accept frames when nothing says whether video is interlaced, or when only the sample flag
    // says it is. A format that declares interlaced video is always refused.
    bool assume_progressive{};
};

// What was negotiated, including which colour values are assumptions.
struct CaptureFormat {
    CaptureMode mode;                    // What the camera sends
    CameraFormat delivered{CameraFormat::other}; // What reaches the converter
    std::optional<ColorSpec> color;      // YUV only
    ChromaMode chroma_mode{ChromaMode::replicate};
    TypeScan declared_scan{TypeScan::unknown};
    bool assume_progressive{};
};

struct DeviceToken {
    std::uint64_t generation{};
    std::uint64_t ordinal{};

    [[nodiscard]] bool operator==(const DeviceToken&) const noexcept = default;
};

struct DeviceDescriptor {
    std::string display_name;
    DeviceToken token;
};

struct NativeDevice {
    std::string display_name;
    std::wstring symbolic_link;
};

struct BufferLengths {
    std::uint64_t current{};
    std::uint64_t maximum{};
};

struct BufferPreflight {
    std::uint64_t current_total{};
    std::uint64_t maximum_total{};
};

struct LockedFrameResult {
    std::optional<RgbaFrame> frame;
    NativeStatus status;
};

[[nodiscard]] BackendResult<BufferPreflight> preflight_sample_buffers(
    std::span<const BufferLengths> buffers);
[[nodiscard]] LockedFrameResult convert_locked_rgb32(
    const FrameLayout& layout,
    const std::function<NativeStatus()>& unlock);

struct ReadNotification {
    std::int32_t status{};
    std::uint32_t stream_index{};
    std::uint32_t flags{};
    MonotonicClock::time_point received_at{};
    std::optional<RgbaFrame> frame;
    std::string message;
};

enum class CallbackKind {
    read,
    flush,
    event
};

// RAII lifetime lease for one native callback. Acquiring and completing a lease never allocates,
// so a callback cannot be lost because memory is exhausted.
class CallbackInvocation {
public:
    CallbackInvocation() noexcept = default;
    CallbackInvocation(const CallbackInvocation&) = delete;
    CallbackInvocation& operator=(const CallbackInvocation&) = delete;
    CallbackInvocation(CallbackInvocation&& other) noexcept;
    CallbackInvocation& operator=(CallbackInvocation&& other) noexcept;
    ~CallbackInvocation();

    [[nodiscard]] bool may_process_sample() const noexcept;
    void complete_read(ReadNotification notification) noexcept;
    void complete_flush(std::uint32_t stream_index) noexcept;
    void complete_event(std::int32_t status, std::string message) noexcept;

private:
    CallbackInvocation(std::shared_ptr<detail::SessionControl> control, CallbackKind kind) noexcept;
    void release() noexcept;

    std::shared_ptr<detail::SessionControl> control_;
    CallbackKind kind_{CallbackKind::event};
    std::uint64_t operation_id_{};
    bool process_sample_{};
    bool completed_{};

    friend class CaptureCallbacks;
};

class CaptureCallbacks final {
public:
    explicit CaptureCallbacks(std::weak_ptr<detail::SessionControl> control) noexcept;
    CaptureCallbacks(const CaptureCallbacks&) = delete;
    CaptureCallbacks& operator=(const CaptureCallbacks&) = delete;
    ~CaptureCallbacks();

    [[nodiscard]] CallbackInvocation begin_read(
        std::int32_t status,
        std::uint32_t stream_index,
        std::uint32_t flags,
        bool has_sample,
        MonotonicClock::time_point received_at) noexcept;
    [[nodiscard]] CallbackInvocation begin_flush() noexcept;
    [[nodiscard]] CallbackInvocation begin_event() noexcept;

    void configure_video_stream_index(std::uint32_t stream_index) noexcept;
    void register_callback_object() noexcept;
    void callback_object_final_release() noexcept;

private:
    std::weak_ptr<detail::SessionControl> control_;
};

class NativeCaptureSession {
public:
    virtual ~NativeCaptureSession() = default;

    virtual NativeStatus initialize(
        std::shared_ptr<CaptureCallbacks> callbacks,
        const std::function<bool()>& stop_requested) = 0;
    // The actual zero-based stream index reported by callbacks, never a Source Reader request constant.
    [[nodiscard]] virtual std::uint32_t video_stream_index() const noexcept = 0;
    [[nodiscard]] virtual std::optional<MonotonicClock::duration>
        nominal_frame_period() const noexcept = 0;

    [[nodiscard]] virtual std::optional<CaptureFormat> format() const {
        return std::nullopt;
    }

    virtual std::int32_t read_sample() noexcept = 0;
    virtual std::int32_t flush() noexcept = 0;
    virtual NativeStatus revalidate_current_media_type() = 0;

    [[nodiscard]] virtual bool reader_was_created() const noexcept = 0;
    virtual void release_reader_and_callback_references() noexcept = 0;
    [[nodiscard]] virtual bool source_was_created() const noexcept = 0;
    virtual NativeStatus shutdown_source_once() noexcept = 0;
    virtual NativeStatus finish_media_foundation() noexcept = 0;
    [[nodiscard]] virtual bool owner_must_remain_alive() const noexcept = 0;
};

class BackendPlatform {
public:
    virtual ~BackendPlatform() = default;
    [[nodiscard]] virtual NativeStatus availability() const noexcept {
        return NativeStatus::success();
    }
    // Whether this device can be started now. A failure must carry a message.
    [[nodiscard]] virtual NativeStatus device_availability(const NativeDevice& device) const noexcept {
        static_cast<void>(device);
        return availability();
    }
    // A success may carry a warning in its status message.
    virtual BackendResult<std::vector<NativeDevice>> enumerate_video_devices() = 0;
    [[nodiscard]] virtual std::unique_ptr<NativeCaptureSession> create_session(
        const NativeDevice& device,
        const CaptureOptions& options,
        NativeStatus& status) = 0;
};

struct CaptureSnapshot {
    CaptureState state{CaptureState::idle};
    std::int64_t session_id{};
    bool cleanup_confirmed{true};
    std::int32_t native_code{};
    std::string message;
    FreshnessSnapshot freshness{};
    std::optional<CaptureFormat> format;
};

enum class CatalogState {
    idle,
    in_progress,
    ready,
    failed
};

struct CatalogSnapshot {
    CatalogState state{CatalogState::idle};
    std::uint64_t request_id{};
    std::vector<DeviceDescriptor> devices;
    NativeStatus status;
};

class CaptureService final {
public:
    explicit CaptureService(std::shared_ptr<BackendPlatform> platform);
    CaptureService(const CaptureService&) = delete;
    CaptureService& operator=(const CaptureService&) = delete;
    ~CaptureService();

    // Queues enumeration and returns its request ID without waiting for any native call.
    // Poll catalog() for the outcome. Start and further enumeration are busy until it finishes.
    [[nodiscard]] BackendResult<std::uint64_t> begin_enumeration();
    [[nodiscard]] CatalogSnapshot catalog() const;
    [[nodiscard]] BackendResult<std::int64_t> start(
        DeviceToken token,
        const CaptureOptions& options = {});
    [[nodiscard]] NativeStatus stop(std::int64_t session_id) noexcept;
    // Without a time, the clock is read once the state is locked, so no frame can be newer than it.
    [[nodiscard]] CaptureSnapshot snapshot(
        std::optional<MonotonicClock::time_point> now = std::nullopt) const;
    [[nodiscard]] std::optional<FramePacket> take_latest();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

[[nodiscard]] std::shared_ptr<BackendPlatform> make_media_foundation_platform();

} // namespace webcam_interface::windows
