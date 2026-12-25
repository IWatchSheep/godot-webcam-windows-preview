#include "webcam_interface/windows_backend.hpp"

#include <condition_variable>
#include <deque>
#include <exception>
#include <limits>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

namespace webcam_interface::windows {
namespace {

constexpr std::int32_t kBackendFailure = static_cast<std::int32_t>(0x80004005U);
constexpr std::int32_t kInvalidArgument = static_cast<std::int32_t>(0x80070057U);
constexpr std::int32_t kProtocolFailure = static_cast<std::int32_t>(0x8004A001U);
// A stop that takes longer than this names the step it is waiting for.
constexpr auto kSlowStop = std::chrono::seconds{1};

} // namespace

namespace detail {

struct ReadSlot {
    std::uint64_t id{};
    bool native_returned{};
    std::int32_t native_status{};
    bool callback_seen{};
    bool callback_returned{};
    bool callback_completed{};
    ReadNotification notification;
};

struct FlushSlot {
    std::uint64_t id{};
    bool native_returned{};
    std::int32_t native_status{};
    bool callback_seen{};
    bool callback_returned{};
    bool callback_completed{};
    // Contradictory evidence about this Flush only. Earlier read protocol failures do not set it.
    bool conflict{};
};

struct SessionControl {
    explicit SessionControl(std::int64_t requested_id)
        : session_id(requested_id),
          sequence(std::make_unique<FrameSequence>(requested_id)),
          freshness(std::make_unique<FreshnessTracker>(
              MonotonicClock::now(),
              std::nullopt)) {
        const auto result = mailbox.begin_session(requested_id);
        if (result != CoreError::none) {
            cleanup_confirmed = false;
            failure = NativeStatus::failure(kBackendFailure, "Frame mailbox rejected session.");
            state = CaptureState::error;
        }
    }

    void stop_mailbox_locked() noexcept {
        if (!mailbox_stopped) {
            mailbox_stopped = true;
            static_cast<void>(mailbox.stop(session_id));
        }
    }

    // Records the first failure. The state change always succeeds; only the text may be dropped
    // if memory is exhausted.
    void set_failure_locked(std::int32_t code, std::string_view message) noexcept {
        fatal_failure = true;
        if (failure.succeeded) {
            failure.succeeded = false;
            failure.native_code = code < 0 ? code : kBackendFailure;
            try {
                failure.message.assign(message);
            } catch (...) {
                failure.message.clear();
            }
        }
        state = CaptureState::stopping;
        cleanup_confirmed = false;
        stop_mailbox_locked();
        changed.notify_all();
    }

    mutable std::mutex gate;
    std::condition_variable changed;
    std::int64_t session_id{};
    CaptureState state{CaptureState::starting};
    bool stop_accepted{};
    bool user_stop{};
    bool fatal_failure{};
    bool reader_error_sticky{};
    bool cleanup_confirmed{};
    bool mailbox_stopped{};
    std::uint32_t expected_video_stream{};
    std::uint64_t next_operation_id{1};
    std::uint32_t admitted_operations{};
    std::uint32_t active_callbacks{};
    bool callback_final_release{true};
    std::optional<ReadSlot> read_slot;
    std::optional<FlushSlot> flush_slot;
    NativeStatus failure{NativeStatus::success()};
    // Shown while a failed or slow session is still stopping, so a stuck cleanup names its step.
    std::string cleanup_step;
    std::optional<MonotonicClock::time_point> stop_requested_at;
    std::unique_ptr<FrameSequence> sequence;
    std::unique_ptr<FreshnessTracker> freshness;
    LatestFrameMailbox mailbox;
    std::optional<CaptureFormat> format;
};

} // namespace detail

namespace {

using detail::SessionControl;

constexpr std::uint32_t kMediaTypeChangeFlags =
    kFlagNativeMediaTypeChanged | kFlagCurrentMediaTypeChanged;
constexpr std::uint32_t kTerminalFlags =
    kFlagEndOfStream | kFlagNewStream | kFlagAllEffectsRemoved;

[[nodiscard]] std::uint64_t next_operation_id_locked(SessionControl& control) noexcept {
    if (control.next_operation_id == 0) {
        control.set_failure_locked(kProtocolFailure, "Capture operation identity exhausted.");
        return 0;
    }
    const auto id = control.next_operation_id;
    if (control.next_operation_id == std::numeric_limits<std::uint64_t>::max()) {
        control.next_operation_id = 0;
    } else {
        ++control.next_operation_id;
    }
    return id;
}

} // namespace

CallbackInvocation::CallbackInvocation(
    std::shared_ptr<detail::SessionControl> control,
    CallbackKind kind) noexcept
    : control_(std::move(control)), kind_(kind) {}

CallbackInvocation::CallbackInvocation(CallbackInvocation&& other) noexcept
    : control_(std::move(other.control_)),
      kind_(other.kind_),
      operation_id_(other.operation_id_),
      process_sample_(other.process_sample_),
      completed_(other.completed_) {
    other.control_.reset();
}

CallbackInvocation& CallbackInvocation::operator=(CallbackInvocation&& other) noexcept {
    if (this != &other) {
        release();
        control_ = std::move(other.control_);
        other.control_.reset();
        kind_ = other.kind_;
        operation_id_ = other.operation_id_;
        process_sample_ = other.process_sample_;
        completed_ = other.completed_;
    }
    return *this;
}

CallbackInvocation::~CallbackInvocation() {
    release();
}

void CallbackInvocation::release() noexcept {
    const auto control = std::move(control_);
    control_.reset();
    if (!control) {
        return;
    }
    std::lock_guard lock(control->gate);
    if (control->active_callbacks > 0) {
        --control->active_callbacks;
    } else {
        control->set_failure_locked(kProtocolFailure, "Callback lease count underflow.");
    }
    if (operation_id_ != 0) {
        if (kind_ == CallbackKind::read && control->read_slot &&
            control->read_slot->id == operation_id_) {
            control->read_slot->callback_returned = true;
        } else if (kind_ == CallbackKind::flush && control->flush_slot &&
                   control->flush_slot->id == operation_id_) {
            control->flush_slot->callback_returned = true;
        }
    }
    control->changed.notify_all();
}

bool CallbackInvocation::may_process_sample() const noexcept {
    return control_ != nullptr && process_sample_;
}

void CallbackInvocation::complete_read(ReadNotification notification) noexcept {
    if (!control_ || kind_ != CallbackKind::read || completed_) {
        return;
    }
    completed_ = true;
    // Validation scans every pixel, so it runs before the session gate is taken.
    const bool invalid_frame = notification.frame.has_value() &&
        validate_rgba_frame(*notification.frame) != CoreError::none;

    auto& control = *control_;
    std::lock_guard lock(control.gate);
    if (!control.read_slot || operation_id_ == 0 || control.read_slot->id != operation_id_ ||
        !control.read_slot->callback_seen) {
        control.set_failure_locked(kProtocolFailure, "Read callback completion has no reservation.");
        return;
    }

    if (notification.status < 0) {
        control.set_failure_locked(notification.status, notification.message.empty()
            ? std::string_view{"Media Foundation reported a failed sample."}
            : std::string_view{notification.message});
    } else if (invalid_frame) {
        control.set_failure_locked(kInvalidArgument, "Native callback produced an invalid RGBA frame.");
    } else if (!notification.message.empty() && !notification.frame) {
        control.set_failure_locked(kBackendFailure, notification.message);
    }
    if (invalid_frame || !process_sample_ || control.stop_accepted ||
        control.state != CaptureState::running) {
        notification.frame.reset();
    }

    // Status, stream and flags were latched by begin_read and stay authoritative.
    auto& slot = *control.read_slot;
    slot.notification.frame = std::move(notification.frame);
    slot.callback_completed = true;
    control.changed.notify_all();
}

void CallbackInvocation::complete_flush(std::uint32_t stream_index) noexcept {
    if (!control_ || kind_ != CallbackKind::flush || completed_) {
        return;
    }
    completed_ = true;
    auto& control = *control_;
    std::lock_guard lock(control.gate);
    if (!control.flush_slot || operation_id_ == 0 || control.flush_slot->id != operation_id_) {
        // begin_flush already recorded this notification as unsolicited or duplicate.
        return;
    }
    if (stream_index != kAllStreams) {
        control.flush_slot->conflict = true;
        control.set_failure_locked(kProtocolFailure, "Flush callback reported an unexpected stream.");
    }
    control.flush_slot->callback_completed = true;
    control.changed.notify_all();
}

void CallbackInvocation::complete_event(std::int32_t status, std::string message) noexcept {
    if (!control_ || kind_ != CallbackKind::event || completed_) {
        return;
    }
    completed_ = true;
    if (status < 0) {
        std::lock_guard lock(control_->gate);
        control_->set_failure_locked(status, message.empty()
            ? std::string_view{"Media Foundation event reported a failure."}
            : std::string_view{message});
    }
}

CaptureCallbacks::CaptureCallbacks(std::weak_ptr<detail::SessionControl> control) noexcept
    : control_(std::move(control)) {}
CaptureCallbacks::~CaptureCallbacks() = default;

CallbackInvocation CaptureCallbacks::begin_read(
    std::int32_t status,
    std::uint32_t stream_index,
    std::uint32_t flags,
    bool has_sample,
    MonotonicClock::time_point received_at) noexcept {
    const auto control = control_.lock();
    if (!control) {
        return {};
    }
    CallbackInvocation invocation{control, CallbackKind::read};
    std::lock_guard lock(control->gate);
    ++control->active_callbacks;

    // Failure status and ERROR are latched in every state, even without a matching request.
    if ((flags & kFlagError) != 0) {
        control->reader_error_sticky = true;
        control->set_failure_locked(status, "Media Foundation reader error flag.");
    }
    if (status < 0) {
        control->set_failure_locked(status, "Media Foundation OnReadSample status failed.");
    }
    if (!control->read_slot || control->read_slot->callback_seen) {
        control->set_failure_locked(
            kProtocolFailure, "Unsolicited or duplicate OnReadSample callback.");
        return invocation;
    }

    auto& slot = *control->read_slot;
    slot.callback_seen = true;
    slot.notification.status = status;
    slot.notification.stream_index = stream_index;
    slot.notification.flags = flags;
    slot.notification.received_at = received_at;
    invocation.operation_id_ = slot.id;

    if (stream_index != control->expected_video_stream) {
        control->set_failure_locked(
            kProtocolFailure, "Source Reader returned an unexpected stream.");
    }
    if ((flags & kTerminalFlags) != 0) {
        control->set_failure_locked(kBackendFailure, "Capture stream ended or changed topology.");
    }
    constexpr std::uint32_t known_flags =
        kFlagError | kTerminalFlags | kMediaTypeChangeFlags | kFlagStreamTick;
    if ((flags & ~known_flags) != 0) {
        control->set_failure_locked(kBackendFailure, "Source Reader reported an unknown stream flag.");
    }
    invocation.process_sample_ =
        control->state == CaptureState::running &&
        !control->stop_accepted &&
        status >= 0 &&
        flags == 0 &&
        has_sample;
    control->changed.notify_all();
    return invocation;
}

CallbackInvocation CaptureCallbacks::begin_flush() noexcept {
    const auto control = control_.lock();
    if (!control) {
        return {};
    }
    CallbackInvocation invocation{control, CallbackKind::flush};
    std::lock_guard lock(control->gate);
    ++control->active_callbacks;
    if (!control->flush_slot || control->flush_slot->callback_seen) {
        if (control->flush_slot) {
            control->flush_slot->conflict = true;
        }
        control->set_failure_locked(kProtocolFailure, "Unsolicited or duplicate OnFlush callback.");
    } else {
        invocation.operation_id_ = control->flush_slot->id;
        control->flush_slot->callback_seen = true;
    }
    control->changed.notify_all();
    return invocation;
}

CallbackInvocation CaptureCallbacks::begin_event() noexcept {
    const auto control = control_.lock();
    if (!control) {
        return {};
    }
    CallbackInvocation invocation{control, CallbackKind::event};
    std::lock_guard lock(control->gate);
    ++control->active_callbacks;
    return invocation;
}

void CaptureCallbacks::configure_video_stream_index(std::uint32_t stream_index) noexcept {
    if (const auto control = control_.lock()) {
        std::lock_guard lock(control->gate);
        control->expected_video_stream = stream_index;
    }
}

void CaptureCallbacks::register_callback_object() noexcept {
    if (const auto control = control_.lock()) {
        std::lock_guard lock(control->gate);
        control->callback_final_release = false;
    }
}

void CaptureCallbacks::callback_object_final_release() noexcept {
    if (const auto control = control_.lock()) {
        std::lock_guard lock(control->gate);
        control->callback_final_release = true;
        control->changed.notify_all();
    }
}

NativeStatus NativeStatus::success() noexcept {
    return NativeStatus{true, true, 0, {}};
}

NativeStatus NativeStatus::failure(std::int32_t code, std::string message) {
    return NativeStatus{false, true, code, std::move(message)};
}

NativeStatus NativeStatus::cleanup_pending(std::int32_t code, std::string message) {
    return NativeStatus{false, false, code, std::move(message)};
}

BackendResult<BufferPreflight> preflight_sample_buffers(std::span<const BufferLengths> buffers) {
    if (buffers.empty() || buffers.size() > 128U) {
        return {std::nullopt, NativeStatus::failure(
            kInvalidArgument, "Sample buffer count is outside the supported bound.")};
    }
    constexpr auto limit = static_cast<std::uint64_t>(kMaxAccessibleInputBytes);
    BufferPreflight result{};
    for (const auto& buffer : buffers) {
        if (buffer.current > buffer.maximum ||
            buffer.current > limit - result.current_total ||
            buffer.maximum > limit - result.maximum_total) {
            return {std::nullopt, NativeStatus::failure(
                kInvalidArgument, "Sample buffer lengths exceed the 128 MiB checked limit.")};
        }
        result.current_total += buffer.current;
        result.maximum_total += buffer.maximum;
    }
    return {result, NativeStatus::success()};
}

LockedFrameResult convert_locked_rgb32(
    const FrameLayout& layout,
    const std::function<NativeStatus()>& unlock) {
    std::optional<RgbaFrame> converted_frame;
    NativeStatus conversion_status = NativeStatus::success();
    try {
        auto converted = convert_bgrx_to_rgba8(layout);
        if (converted) {
            converted_frame = std::move(*converted.value);
        } else {
            conversion_status = NativeStatus::failure(
                kInvalidArgument,
                "Locked RGB32 frame failed checked layout validation.");
        }
    } catch (const std::bad_alloc&) {
        conversion_status = NativeStatus::failure(
            kBackendFailure, "Unable to allocate bounded RGBA output.");
    } catch (...) {
        conversion_status = NativeStatus::failure(
            kBackendFailure, "Unexpected exception during bounded frame conversion.");
    }

    NativeStatus unlock_status;
    try {
        unlock_status = unlock
            ? unlock()
            : NativeStatus::cleanup_pending(kInvalidArgument, "A successful buffer lock has no unlock operation.");
    } catch (...) {
        unlock_status = NativeStatus::cleanup_pending(
            kBackendFailure, "Buffer unlock raised an exception; cleanup is unconfirmed.");
    }
    if (!unlock_status.succeeded || !unlock_status.cleanup_confirmed) {
        return {std::nullopt, NativeStatus::cleanup_pending(
            unlock_status.native_code,
            unlock_status.message.empty() ? "Buffer unlock failed; frame was discarded." : unlock_status.message)};
    }
    if (!conversion_status.succeeded) {
        return {std::nullopt, std::move(conversion_status)};
    }
    return {std::move(converted_frame), NativeStatus::success()};
}

struct CaptureService::Impl {
    struct PendingStart {
        std::shared_ptr<SessionControl> control;
        NativeDevice device;
        CaptureOptions options;
    };

    enum class ReadOutcome {
        next_read,
        revalidate_media_type,
        stop
    };

    explicit Impl(std::shared_ptr<BackendPlatform> configured_platform)
        : platform(std::move(configured_platform)) {
        if (!platform) {
            throw std::invalid_argument("CaptureService requires a backend platform.");
        }
        reaper = std::thread([this]() { reaper_loop(); });
    }

    ~Impl() {
        {
            std::lock_guard lock(service_gate);
            shutting_down = true;
            if (active) {
                std::lock_guard session_lock(active->gate);
                accept_stop_locked(*active);
            }
        }
        reaper_changed.notify_all();
        if (reaper.joinable()) {
            reaper.join();
        }
    }

    static void accept_stop_locked(SessionControl& control) noexcept {
        control.stop_accepted = true;
        control.user_stop = true;
        if (!control.stop_requested_at) {
            control.stop_requested_at = MonotonicClock::now();
        }
        control.state = CaptureState::stopping;
        control.stop_mailbox_locked();
        control.changed.notify_all();
    }

    [[nodiscard]] BackendResult<std::int64_t> start_locked(
        DeviceToken token, const CaptureOptions& options) {
        if (shutting_down) {
            return {std::nullopt, NativeStatus::failure(kBackendFailure, "Capture service is shutting down.")};
        }
        if (catalog.state == CatalogState::in_progress) {
            return {std::nullopt, NativeStatus::failure(kInvalidArgument, "Device enumeration is in progress.")};
        }
        // The reaper clears active only after confirmed cleanup and owner join.
        if (active) {
            return {std::nullopt, NativeStatus::failure(kInvalidArgument, "Capture service is busy.")};
        }
        if (token.generation == 0 || token.generation != catalog_generation ||
            token.ordinal >= devices.size()) {
            return {std::nullopt, NativeStatus::failure(kInvalidArgument, "Camera selection is stale.")};
        }
        auto availability =
            platform->device_availability(devices[static_cast<std::size_t>(token.ordinal)]);
        if (!availability.succeeded) {
            return {std::nullopt, std::move(availability)};
        }
        auto new_id = session_ids.next();
        if (!new_id) {
            return {std::nullopt, NativeStatus::failure(kInvalidArgument, "Capture session identifiers exhausted.")};
        }
        try {
            auto control = std::make_shared<SessionControl>(*new_id.value);
            if (control->state == CaptureState::error) {
                return {std::nullopt, control->failure};
            }
            start_queue.push_back(PendingStart{
                control, devices[static_cast<std::size_t>(token.ordinal)], options});
            active = std::move(control);
        } catch (const std::bad_alloc&) {
            return {std::nullopt, NativeStatus::failure(kBackendFailure, "Unable to allocate capture session state.")};
        }
        reaper_changed.notify_one();
        return {new_id.value, NativeStatus::success()};
    }

    // Reservation is the admission point. Once it succeeds, the call is grandfathered even if
    // Stop or ERROR is recorded before the native call begins.
    [[nodiscard]] static std::uint64_t reserve_read(SessionControl& control) {
        std::lock_guard lock(control.gate);
        if (control.state != CaptureState::running || control.stop_accepted ||
            control.reader_error_sticky || control.read_slot) {
            return 0;
        }
        const auto id = next_operation_id_locked(control);
        if (id != 0) {
            control.read_slot.emplace();
            control.read_slot->id = id;
            ++control.admitted_operations;
        }
        return id;
    }

    static void read_returned(
        SessionControl& control,
        std::uint64_t operation_id,
        std::int32_t native_status) {
        std::lock_guard lock(control.gate);
        finish_operation_locked(control);
        if (!control.read_slot || control.read_slot->id != operation_id) {
            control.set_failure_locked(kProtocolFailure, "ReadSample returned without its reservation.");
            return;
        }
        auto& slot = *control.read_slot;
        slot.native_returned = true;
        slot.native_status = native_status;
        if (native_status < 0) {
            control.set_failure_locked(native_status, slot.callback_seen
                ? "ReadSample failed after an early callback."
                : "ReadSample failed synchronously.");
            slot.notification.frame.reset();
            if (!slot.callback_seen) {
                control.read_slot.reset();
            }
        }
        control.changed.notify_all();
    }

    [[nodiscard]] static ReadOutcome reconcile_read(SessionControl& control) {
        std::unique_lock lock(control.gate);
        control.changed.wait(lock, [&control]() {
            return control.stop_accepted || control.state != CaptureState::running ||
                (control.read_slot && control.read_slot->native_returned &&
                 control.read_slot->callback_returned);
        });
        if (control.stop_accepted || control.state != CaptureState::running) {
            // Teardown reconciles or cancels the slot.
            return ReadOutcome::stop;
        }
        auto& slot = *control.read_slot;
        if (!slot.callback_completed) {
            control.set_failure_locked(kProtocolFailure, "ReadSample completion could not be reconciled.");
            return ReadOutcome::stop;
        }
        if ((slot.notification.flags & kMediaTypeChangeFlags) != 0) {
            control.read_slot.reset();
            return ReadOutcome::revalidate_media_type;
        }
        if (slot.notification.frame) {
            auto identity = control.sequence->next();
            if (!identity) {
                control.set_failure_locked(kBackendFailure, "Frame sequence exhausted.");
                return ReadOutcome::stop;
            }
            const auto received_at = slot.notification.received_at;
            static_cast<void>(control.freshness->observe_frame(received_at));
            FramePacket packet{*identity.value, std::move(*slot.notification.frame), received_at};
            // Publishing scans every pixel, so other threads must not wait for it. A Stop in the
            // meantime closes the mailbox, which then refuses the frame.
            lock.unlock();
            const auto publish_result = control.mailbox.publish(std::move(packet));
            lock.lock();
            if (control.stop_accepted || control.state != CaptureState::running) {
                return ReadOutcome::stop;
            }
            if (publish_result != CoreError::none) {
                control.set_failure_locked(kBackendFailure, "Frame mailbox rejected a validated capture frame.");
                return ReadOutcome::stop;
            }
        }
        control.read_slot.reset();
        return ReadOutcome::next_read;
    }

    static void finish_operation_locked(SessionControl& control) noexcept {
        if (control.admitted_operations > 0) {
            --control.admitted_operations;
        } else {
            control.set_failure_locked(kProtocolFailure, "Native operation admission count underflow.");
        }
        control.changed.notify_all();
    }

    [[nodiscard]] static NativeStatus revalidate_media_type(
        SessionControl& control,
        NativeCaptureSession& native) {
        struct OperationReturn {
            SessionControl& control;
            ~OperationReturn() {
                std::lock_guard lock(control.gate);
                finish_operation_locked(control);
            }
        } operation{control};
        return native.revalidate_current_media_type();
    }

    [[nodiscard]] static bool reserve_running_operation(SessionControl& control) {
        std::lock_guard lock(control.gate);
        if (control.state != CaptureState::running || control.stop_accepted ||
            control.reader_error_sticky) {
            return false;
        }
        ++control.admitted_operations;
        return true;
    }

    static void mark_failure(SessionControl& control, const NativeStatus& status) noexcept {
        std::lock_guard lock(control.gate);
        control.set_failure_locked(status.native_code, status.message.empty()
            ? std::string_view{"Windows capture backend failed."}
            : std::string_view{status.message});
    }

    static void mark_failure(
        SessionControl& control,
        std::int32_t code,
        std::string_view message) noexcept {
        std::lock_guard lock(control.gate);
        control.set_failure_locked(code, message);
    }

    // Cleanup could not be proven. The owner thread keeps every remaining native object alive
    // until process exit instead of reporting a false Idle or Error.
    [[noreturn]] static void hold_unconfirmed(SessionControl& control) {
        std::unique_lock lock(control.gate);
        for (;;) {
            control.changed.wait(lock);
        }
    }

    static void run_session(
        const std::shared_ptr<SessionControl>& control,
        NativeCaptureSession& native) {
        const auto callbacks = std::make_shared<CaptureCallbacks>(control);
        const std::weak_ptr<SessionControl> weak_control{control};
        const auto init = native.initialize(callbacks, [weak_control]() {
            const auto current = weak_control.lock();
            if (!current) {
                return true;
            }
            std::lock_guard lock(current->gate);
            return current->stop_accepted;
        });
        if (!init.succeeded) {
            std::lock_guard lock(control->gate);
            if (!control->user_stop) {
                control->set_failure_locked(init.native_code, init.message.empty()
                    ? std::string_view{"Capture initialization failed."}
                    : std::string_view{init.message});
            }
            return;
        }
        if (!native.source_was_created() || !native.reader_was_created()) {
            mark_failure(*control, kProtocolFailure,
                "Capture initialization reported success without source and reader.");
            return;
        }
        callbacks->configure_video_stream_index(native.video_stream_index());
        auto freshness = std::make_unique<FreshnessTracker>(
            MonotonicClock::now(), native.nominal_frame_period());
        auto format = native.format();
        {
            std::lock_guard lock(control->gate);
            if (control->stop_accepted || control->fatal_failure) {
                return;
            }
            control->freshness = std::move(freshness);
            control->format = std::move(format);
            control->state = CaptureState::running;
        }

        while (const auto request_id = reserve_read(*control)) {
            const auto read_status = native.read_sample();
            read_returned(*control, request_id, read_status);
            if (read_status < 0) {
                return;
            }
            const auto outcome = reconcile_read(*control);
            if (outcome == ReadOutcome::stop) {
                return;
            }
            if (outcome == ReadOutcome::revalidate_media_type) {
                if (!reserve_running_operation(*control)) {
                    return;
                }
                const auto type_status = revalidate_media_type(*control, native);
                if (!type_status.succeeded) {
                    mark_failure(*control, type_status);
                    return;
                }
                auto changed_format = native.format();
                std::lock_guard lock(control->gate);
                control->format = std::move(changed_format);
            }
        }
    }

    [[nodiscard]] static bool reserve_flush(SessionControl& control) {
        std::lock_guard lock(control.gate);
        if (control.reader_error_sticky || control.flush_slot) {
            return false;
        }
        const auto id = next_operation_id_locked(control);
        if (id == 0) {
            return false;
        }
        control.flush_slot.emplace();
        control.flush_slot->id = id;
        ++control.admitted_operations;
        return true;
    }

    [[nodiscard]] static bool confirm_flush(SessionControl& control, std::int32_t native_status) {
        std::unique_lock lock(control.gate);
        finish_operation_locked(control);
        auto& slot = *control.flush_slot;
        slot.native_returned = true;
        slot.native_status = native_status;
        if (native_status < 0) {
            slot.conflict = slot.callback_seen;
            control.set_failure_locked(native_status, slot.callback_seen
                ? "Flush failed after an OnFlush callback; cleanup is unconfirmed."
                : "Flush failed; cleanup is unconfirmed.");
            return false;
        }
        control.changed.wait(lock, [&slot]() {
            return slot.conflict || slot.callback_returned;
        });
        if (slot.conflict || !slot.callback_completed) {
            control.set_failure_locked(
                kProtocolFailure, "Flush completion is contradictory; cleanup is unconfirmed.");
            return false;
        }
        return true;
    }

    static void set_cleanup_step(SessionControl& control, std::string_view step) noexcept {
        std::lock_guard lock(control.gate);
        try {
            control.cleanup_step.assign(step);
        } catch (...) {
            control.cleanup_step.clear();
        }
    }

    // Returns true only when every required cleanup step succeeded.
    [[nodiscard]] static bool teardown(SessionControl& control, NativeCaptureSession& native) {
        const auto require_no_flush_conflict = [&control]() {
            bool conflict{};
            {
                std::lock_guard lock(control.gate);
                conflict = control.flush_slot && control.flush_slot->conflict;
            }
            if (conflict) {
                hold_unconfirmed(control);
            }
        };

        set_cleanup_step(control, "flushing the reader");
        if (native.reader_was_created() && reserve_flush(control)) {
            if (!confirm_flush(control, native.flush())) {
                hold_unconfirmed(control);
            }
        }
        set_cleanup_step(control, "waiting for running callbacks");
        {
            std::unique_lock lock(control.gate);
            control.changed.wait(lock, [&control]() { return control.active_callbacks == 0; });
            // A confirmed Flush, or ERROR, has ended the outstanding read.
            control.read_slot.reset();
        }
        require_no_flush_conflict();

        set_cleanup_step(control, "releasing the reader");
        native.release_reader_and_callback_references();
        set_cleanup_step(control, "waiting for Windows to release the callback");
        {
            std::unique_lock lock(control.gate);
            control.changed.wait(lock, [&control]() {
                return control.active_callbacks == 0 && control.callback_final_release;
            });
        }
        require_no_flush_conflict();

        if (native.source_was_created()) {
            set_cleanup_step(control, "shutting down the camera source");
            const auto status = native.shutdown_source_once();
            if (!status.succeeded || !status.cleanup_confirmed) {
                set_cleanup_step(control, status.message);
                mark_failure(control, status);
                hold_unconfirmed(control);
            }
        }
        set_cleanup_step(control, "closing Media Foundation");
        const auto status = native.finish_media_foundation();
        if (!status.succeeded || !status.cleanup_confirmed) {
            set_cleanup_step(control, status.message);
            mark_failure(control, status);
            if (native.owner_must_remain_alive()) {
                hold_unconfirmed(control);
            }
            return false;
        }
        return true;
    }

    void run_owner(
        const std::shared_ptr<SessionControl>& control,
        const NativeDevice& device,
        const CaptureOptions& options) {
        std::unique_ptr<NativeCaptureSession> native;
        bool stopped_before_start{};
        {
            std::lock_guard lock(control->gate);
            stopped_before_start = control->stop_accepted;
        }
        if (!stopped_before_start) {
            try {
                NativeStatus creation_status = NativeStatus::success();
                native = platform->create_session(device, options, creation_status);
                if (!creation_status.succeeded) {
                    mark_failure(*control, creation_status);
                } else if (!native) {
                    mark_failure(*control, kBackendFailure, "Unable to create native capture session.");
                } else {
                    run_session(control, *native);
                }
            } catch (const std::exception& exception) {
                mark_failure(*control, kBackendFailure, exception.what());
            } catch (...) {
                mark_failure(*control, kBackendFailure, "Unknown capture owner exception.");
            }
        }

        {
            std::lock_guard lock(control->gate);
            control->state = CaptureState::stopping;
            control->stop_accepted = true;
            control->stop_mailbox_locked();
        }

        // With no native session nothing was acquired, so there is nothing left to clean up.
        bool cleanup_ok = native == nullptr;
        if (native) {
            try {
                cleanup_ok = teardown(*control, *native);
            } catch (...) {
                mark_failure(*control, kBackendFailure, "Capture teardown raised an exception.");
                hold_unconfirmed(*control);
            }
        }

        std::lock_guard lock(control->gate);
        control->cleanup_confirmed = cleanup_ok;
    }

    void run_catalog() {
        BackendResult<std::vector<NativeDevice>> native_result;
        CatalogState outcome = CatalogState::failed;
        std::vector<DeviceDescriptor> visible;
        std::uint64_t generation{};
        {
            std::lock_guard lock(service_gate);
            generation = catalog_generation;
        }
        try {
            std::thread worker([this, &native_result]() {
                try {
                    native_result = platform->enumerate_video_devices();
                } catch (...) {
                    native_result.value.reset();
                    native_result.status.succeeded = false;
                    native_result.status.native_code = kBackendFailure;
                }
            });
            worker.join();
            if (native_result) {
                if (generation == std::numeric_limits<std::uint64_t>::max()) {
                    native_result.status = NativeStatus::failure(
                        kBackendFailure, "Device catalog generations exhausted.");
                } else {
                    ++generation;
                    visible.reserve(native_result.value->size());
                    for (std::size_t index = 0; index < native_result.value->size(); ++index) {
                        visible.push_back(DeviceDescriptor{
                            (*native_result.value)[index].display_name,
                            DeviceToken{generation, static_cast<std::uint64_t>(index)}});
                    }
                    outcome = CatalogState::ready;
                }
            } else if (native_result.status.succeeded) {
                native_result.status = NativeStatus::failure(
                    kBackendFailure, "Catalog returned no result.");
            } else if (native_result.status.message.empty()) {
                native_result.status.message = "Device enumeration failed.";
            }
        } catch (...) {
            outcome = CatalogState::failed;
            native_result.status.succeeded = false;
            native_result.status.native_code = kBackendFailure;
        }

        // Only non-throwing moves happen from here, so a request always reaches a final state.
        std::lock_guard lock(service_gate);
        if (outcome == CatalogState::ready) {
            catalog_generation = generation;
            devices = std::move(*native_result.value);
            catalog.devices = std::move(visible);
        }
        catalog.status = std::move(native_result.status);
        catalog.state = outcome;
    }

    void reaper_loop() {
        for (;;) {
            PendingStart next;
            bool enumerate{};
            {
                std::unique_lock lock(service_gate);
                reaper_changed.wait(lock, [this]() {
                    return shutting_down || catalog_requested || !start_queue.empty();
                });
                if (catalog_requested) {
                    catalog_requested = false;
                    if (shutting_down) {
                        catalog.state = CatalogState::failed;
                        catalog.status.succeeded = false;
                        catalog.status.native_code = kBackendFailure;
                    } else {
                        enumerate = true;
                    }
                } else if (!start_queue.empty()) {
                    next = std::move(start_queue.front());
                    start_queue.pop_front();
                } else {
                    return;
                }
            }
            if (enumerate) {
                run_catalog();
                continue;
            }
            if (!next.control) {
                continue;
            }

            try {
                std::thread owner([this, &next]() { run_owner(next.control, next.device, next.options); });
                owner.join();
            } catch (const std::exception&) {
                // The owner never ran, so no native resource exists.
                mark_failure(*next.control, kBackendFailure, "Unable to create the capture owner thread.");
                std::lock_guard lock(next.control->gate);
                next.control->cleanup_confirmed = true;
            }

            std::lock_guard service_lock(service_gate);
            std::lock_guard session_lock(next.control->gate);
            auto& control = *next.control;
            if (control.cleanup_confirmed) {
                control.state = control.fatal_failure ? CaptureState::error : CaptureState::idle;
                last_snapshot = CaptureSnapshot{
                    control.state,
                    control.session_id,
                    true,
                    control.failure.native_code,
                    std::move(control.failure.message),
                    {},
                    std::nullopt
                };
                if (active == next.control) {
                    active.reset();
                }
            }
            // Otherwise the session stays active and Stopping, which blocks any later session.
        }
    }

    std::shared_ptr<BackendPlatform> platform;
    mutable std::mutex service_gate;
    std::condition_variable reaper_changed;
    SessionIdGenerator session_ids;
    std::uint64_t catalog_generation{};
    bool catalog_requested{};
    CatalogSnapshot catalog;
    std::vector<NativeDevice> devices;
    CaptureSnapshot last_snapshot;
    std::shared_ptr<SessionControl> active;
    std::deque<PendingStart> start_queue;
    bool shutting_down{};
    std::thread reaper;
};

CaptureService::CaptureService(std::shared_ptr<BackendPlatform> platform)
    : impl_(std::make_unique<Impl>(std::move(platform))) {}

CaptureService::~CaptureService() = default;

BackendResult<std::uint64_t> CaptureService::begin_enumeration() {
    std::lock_guard lock(impl_->service_gate);
    if (impl_->catalog.state == CatalogState::in_progress) {
        return {std::nullopt, NativeStatus::failure(
            kInvalidArgument, "Device enumeration is already in progress.")};
    }
    if (impl_->active) {
        return {std::nullopt, NativeStatus::failure(
            kInvalidArgument, "Device enumeration is unavailable while capture is active.")};
    }
    auto availability = impl_->platform->availability();
    if (!availability.succeeded) {
        return {std::nullopt, std::move(availability)};
    }
    ++impl_->catalog.request_id;
    impl_->catalog.state = CatalogState::in_progress;
    impl_->catalog.devices.clear();
    impl_->catalog.status = NativeStatus::success();
    impl_->catalog_requested = true;
    impl_->reaper_changed.notify_one();
    return {impl_->catalog.request_id, NativeStatus::success()};
}

CatalogSnapshot CaptureService::catalog() const {
    std::lock_guard lock(impl_->service_gate);
    return impl_->catalog;
}

BackendResult<std::int64_t> CaptureService::start(
    DeviceToken token, const CaptureOptions& options) {
    std::lock_guard lock(impl_->service_gate);
    return impl_->start_locked(token, options);
}

NativeStatus CaptureService::stop(std::int64_t session_id) noexcept {
    std::lock_guard service_lock(impl_->service_gate);
    if (!impl_->active) {
        // Repeated Stop for the session that just finished stays idempotent.
        return session_id > 0 && session_id == impl_->last_snapshot.session_id
            ? NativeStatus::success()
            : NativeStatus::failure(kInvalidArgument, "No active capture session.");
    }
    std::lock_guard session_lock(impl_->active->gate);
    if (impl_->active->session_id != session_id) {
        return NativeStatus::failure(kInvalidArgument, "Capture session identifier is stale.");
    }
    Impl::accept_stop_locked(*impl_->active);
    return NativeStatus::success();
}

CaptureSnapshot CaptureService::snapshot(std::optional<MonotonicClock::time_point> now) const {
    std::lock_guard service_lock(impl_->service_gate);
    if (!impl_->active) {
        return impl_->last_snapshot;
    }
    const auto& active = *impl_->active;
    std::lock_guard session_lock(active.gate);
    const auto time = now.value_or(MonotonicClock::now());
    auto message = active.failure.message;
    if (active.fatal_failure) {
        if (!active.cleanup_step.empty()) {
            message += " Cleanup step: " + active.cleanup_step;
        }
    } else if (active.stop_requested_at && time - *active.stop_requested_at >= kSlowStop) {
        // Before cleanup starts, the owner is still inside a camera call.
        message = "Stopping is taking longer than usual. Cleanup step: " +
            (active.cleanup_step.empty() ? std::string{"waiting for the camera to respond"}
                                         : active.cleanup_step);
    }
    return CaptureSnapshot{
        active.state,
        active.session_id,
        active.cleanup_confirmed,
        active.failure.native_code,
        std::move(message),
        active.freshness->evaluate(time),
        active.format
    };
}

std::optional<FramePacket> CaptureService::take_latest() {
    std::shared_ptr<SessionControl> active;
    {
        std::lock_guard lock(impl_->service_gate);
        active = impl_->active;
    }
    if (!active) {
        return std::nullopt;
    }
    std::lock_guard session_lock(active->gate);
    if (active->state != CaptureState::running || active->stop_accepted) {
        return std::nullopt;
    }
    return active->mailbox.take_latest();
}

} // namespace webcam_interface::windows
