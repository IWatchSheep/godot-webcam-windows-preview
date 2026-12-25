#include "backend_test_support.hpp"
#include "webcam_interface/preview_platform.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <condition_variable>
#include <exception>
#include <functional>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using namespace backend_test;

std::vector<std::byte> golden_frame() {
    return {
        std::byte{0x11}, std::byte{0x22}, std::byte{0x33}, std::byte{0xFF},
        std::byte{0x44}, std::byte{0x55}, std::byte{0x66}, std::byte{0xFF},
        std::byte{0x77}, std::byte{0x88}, std::byte{0x99}, std::byte{0xFF},
        std::byte{0xAA}, std::byte{0xBB}, std::byte{0xCC}, std::byte{0xFF}
    };
}

RgbaFrame one_pixel(std::byte value = std::byte{0x44}) {
    return RgbaFrame{1, 1, {value, value, value, std::byte{0xFF}}};
}

enum class CallbackMode {
    none,
    complete_inline,
    hold_open
};

struct ReadPlan {
    bool callback{};
    bool has_sample{};
    bool hold_open{};
    bool duplicate{};
    std::int32_t native_status{};
    std::int32_t callback_status{};
    std::uint32_t flags{};
    std::uint32_t stream_index{};
    std::optional<RgbaFrame> frame;
};

struct FakeBehavior {
    mutable std::mutex gate;
    std::condition_variable changed;
    std::vector<NativeDevice> catalog{
        {"Synthetic Camera A", L"synthetic-private-a"},
        {"Synthetic Camera B", L"synthetic-private-b"}
    };
    std::thread::id catalog_thread;
    std::thread::id owner_thread;
    std::vector<ReadPlan> reads;
    std::vector<CallbackMode> flush_modes{CallbackMode::complete_inline};
    std::int32_t init_status{};
    std::int32_t flush_status{};
    bool source_created{true};
    bool reader_created{true};
    bool pause_initialize{};
    bool allow_initialize{};
    bool pause_read{};
    bool allow_read{};
    bool delay_final_release{};
    bool fail_source_shutdown{};
    bool fail_mf_shutdown{};
    bool throw_create{};
    bool throw_initialize{};
    bool throw_revalidate{};
    bool throw_catalog{};
    bool fail_catalog{};
    bool pause_catalog{};
    bool allow_catalog{};
    bool catalog_entered{};
    std::function<void(CaptureCallbacks&)> during_flush;
    bool owner_must_stay{};
    bool initialize_entered{};
    bool read_entered{};
    bool flush_entered{};
    std::size_t next_read{};
    std::size_t next_flush{};
    std::uint32_t read_calls{};
    std::uint32_t flush_calls{};
    std::uint32_t revalidate_calls{};
    std::uint32_t reader_release_calls{};
    std::uint32_t callback_release_calls{};
    std::uint32_t source_shutdown_calls{};
    std::uint32_t finish_calls{};
    std::optional<CallbackInvocation> held_read;
    ReadNotification held_read_notification;
    std::optional<CallbackInvocation> held_flush;
    std::shared_ptr<CaptureCallbacks> callback_target;
    std::shared_ptr<CaptureCallbacks> delayed_final_target;
};

class FakeSession final : public NativeCaptureSession {
public:
    explicit FakeSession(std::shared_ptr<FakeBehavior> state) : state_(std::move(state)) {}

    NativeStatus initialize(
        std::shared_ptr<CaptureCallbacks> callbacks,
        const std::function<bool()>& stop_requested) override {
        callbacks_ = std::move(callbacks);
        {
            std::unique_lock lock(state_->gate);
            state_->owner_thread = std::this_thread::get_id();
            state_->initialize_entered = true;
            state_->callback_target = callbacks_;
            source_created_ = state_->source_created;
            reader_created_ = state_->reader_created;
            state_->changed.notify_all();
            state_->changed.wait(lock, [this, &stop_requested]() {
                return !state_->pause_initialize ||
                    state_->allow_initialize ||
                    stop_requested();
            });
        }
        if (source_created_) {
            callbacks_->register_callback_object();
        }
        if (stop_requested()) {
            return NativeStatus::failure(-1, "Fake initialization cancelled.");
        }
        if (state_->throw_initialize) {
            throw std::runtime_error("Injected initialize exception.");
        }
        const auto status = state_->init_status;
        if (status < 0) {
            return NativeStatus::failure(status, "Injected initialization failure.");
        }
        if (!source_created_ || !reader_created_) {
            return NativeStatus::failure(-2, "Injected partial initialization.");
        }
        return NativeStatus::success();
    }

    [[nodiscard]] std::uint32_t video_stream_index() const noexcept override {
        return 3;
    }

    [[nodiscard]] std::optional<MonotonicClock::duration>
    nominal_frame_period() const noexcept override {
        return std::chrono::milliseconds{33};
    }

    std::int32_t read_sample() noexcept override {
        ReadPlan plan;
        {
            std::unique_lock lock(state_->gate);
            ++state_->read_calls;
            state_->read_entered = true;
            state_->changed.notify_all();
            state_->changed.wait(lock, [this]() {
                return !state_->pause_read || state_->allow_read;
            });
            if (state_->next_read < state_->reads.size()) {
                plan = state_->reads[state_->next_read++];
            } else {
                ++state_->next_read;
            }
        }
        if (plan.callback && callbacks_) {
            auto invocation = callbacks_->begin_read(
                plan.callback_status,
                plan.stream_index,
                plan.flags,
                plan.has_sample,
                MonotonicClock::now());
            ReadNotification notification{
                plan.callback_status,
                plan.stream_index,
                plan.flags,
                MonotonicClock::now(),
                plan.frame,
                {}
            };
            if (plan.hold_open) {
                std::lock_guard lock(state_->gate);
                state_->held_read.emplace(std::move(invocation));
                state_->held_read_notification = std::move(notification);
            } else {
                invocation.complete_read(std::move(notification));
            }
            if (plan.duplicate) {
                auto duplicate = callbacks_->begin_read(
                    plan.callback_status,
                    plan.stream_index,
                    plan.flags,
                    plan.has_sample,
                    MonotonicClock::now());
                duplicate.complete_read(ReadNotification{
                    plan.callback_status,
                    plan.stream_index,
                    plan.flags,
                    MonotonicClock::now(),
                    plan.frame,
                    {}
                });
            }
        }
        return plan.native_status;
    }

    std::int32_t flush() noexcept override {
        CallbackMode mode = CallbackMode::complete_inline;
        std::int32_t status{};
        {
            std::lock_guard lock(state_->gate);
            ++state_->flush_calls;
            state_->flush_entered = true;
            if (state_->next_flush < state_->flush_modes.size()) {
                mode = state_->flush_modes[state_->next_flush++];
            }
            status = state_->flush_status;
            state_->changed.notify_all();
        }
        if (state_->during_flush && callbacks_) {
            state_->during_flush(*callbacks_);
        }
        if (mode != CallbackMode::none && callbacks_) {
            auto invocation = callbacks_->begin_flush();
            if (mode == CallbackMode::hold_open) {
                std::lock_guard lock(state_->gate);
                state_->held_flush.emplace(std::move(invocation));
            } else {
                invocation.complete_flush(kAllStreams);
            }
        }
        return status;
    }

    NativeStatus revalidate_current_media_type() override {
        std::lock_guard lock(state_->gate);
        ++state_->revalidate_calls;
        if (state_->throw_revalidate) {
            throw std::runtime_error("Injected revalidation exception.");
        }
        return NativeStatus::success();
    }

    [[nodiscard]] bool reader_was_created() const noexcept override {
        return reader_created_;
    }

    void release_reader_and_callback_references() noexcept override {
        std::shared_ptr<CaptureCallbacks> target;
        bool signal_final{};
        {
            std::lock_guard lock(state_->gate);
            ++state_->reader_release_calls;
            target = callbacks_;
            callbacks_.reset();
            if (state_->delay_final_release) {
                state_->delayed_final_target = target;
            } else {
                signal_final = true;
            }
            ++state_->callback_release_calls;
            state_->changed.notify_all();
        }
        if (target && signal_final) {
            target->callback_object_final_release();
        }
    }

    [[nodiscard]] bool source_was_created() const noexcept override {
        return source_created_;
    }

    NativeStatus shutdown_source_once() noexcept override {
        std::lock_guard lock(state_->gate);
        ++state_->source_shutdown_calls;
        if (!source_created_) {
            return NativeStatus::success();
        }
        if (state_->fail_source_shutdown) {
            state_->owner_must_stay = true;
            return NativeStatus::cleanup_pending(-3, "Injected source Shutdown failure.");
        }
        source_created_ = false;
        return NativeStatus::success();
    }

    NativeStatus finish_media_foundation() noexcept override {
        std::lock_guard lock(state_->gate);
        ++state_->finish_calls;
        if (state_->fail_mf_shutdown) {
            return NativeStatus::cleanup_pending(-4, "Injected MFShutdown failure.");
        }
        return NativeStatus::success();
    }

    [[nodiscard]] bool owner_must_remain_alive() const noexcept override {
        std::lock_guard lock(state_->gate);
        return state_->owner_must_stay;
    }

private:
    std::shared_ptr<FakeBehavior> state_;
    std::shared_ptr<CaptureCallbacks> callbacks_;
    bool source_created_{};
    bool reader_created_{};
};

class FakePlatform final : public BackendPlatform {
public:
    explicit FakePlatform(std::shared_ptr<FakeBehavior> state) : state_(std::move(state)) {}

    [[nodiscard]] NativeStatus availability() const noexcept override {
        if (!unavailable_) {
            return NativeStatus::success();
        }
        NativeStatus status;
        status.succeeded = false;
        status.native_code = -8;
        status.message = "Injected loss.";
        return status;
    }

    BackendResult<std::vector<NativeDevice>> enumerate_video_devices() override {
        std::unique_lock lock(state_->gate);
        state_->catalog_thread = std::this_thread::get_id();
        state_->catalog_entered = true;
        state_->changed.wait(lock, [this]() {
            return !state_->pause_catalog || state_->allow_catalog;
        });
        if (state_->throw_catalog) {
            throw std::runtime_error("Injected catalog exception.");
        }
        if (state_->fail_catalog) {
            return {std::nullopt, NativeStatus::failure(-7, "Injected catalog failure.")};
        }
        return {state_->catalog, NativeStatus::success()};
    }

    [[nodiscard]] std::unique_ptr<NativeCaptureSession> create_session(
        const NativeDevice& device,
        const CaptureOptions& options,
        NativeStatus& status) override {
        static_cast<void>(device);
        static_cast<void>(options);
        status = NativeStatus::success();
        if (state_->throw_create) {
            throw std::runtime_error("Injected create exception.");
        }
        return std::make_unique<FakeSession>(state_);
    }

    std::atomic<bool> unavailable_{};

private:
    std::shared_ptr<FakeBehavior> state_;
};

void finish_held_read(const std::shared_ptr<FakeBehavior>& state) {
    std::optional<CallbackInvocation> held;
    ReadNotification notification;
    {
        std::lock_guard lock(state->gate);
        held = std::move(state->held_read);
        state->held_read.reset();
        notification = std::move(state->held_read_notification);
    }
    CHECK(held.has_value());
    held->complete_read(std::move(notification));
    held.reset();
}

void finish_held_flush(const std::shared_ptr<FakeBehavior>& state) {
    wait_until([&state]() {
        std::lock_guard lock(state->gate);
        return state->held_flush.has_value();
    }, "Flush callback lease was not held.");
    std::optional<CallbackInvocation> held;
    {
        std::lock_guard lock(state->gate);
        held = std::move(state->held_flush);
        state->held_flush.reset();
    }
    CHECK(held.has_value());
    held->complete_flush(kAllStreams);
    held.reset();
}

void finish_delayed_final_release(const std::shared_ptr<FakeBehavior>& state) {
    std::shared_ptr<CaptureCallbacks> target;
    {
        std::lock_guard lock(state->gate);
        target = std::move(state->delayed_final_target);
    }
    CHECK(target != nullptr);
    target->callback_object_final_release();
}

void wait_for_read(const std::shared_ptr<FakeBehavior>& state) {
    wait_until([&state]() {
        std::lock_guard lock(state->gate);
        return state->read_calls != 0;
    }, "The first read was not issued.");
}

void test_tc64_catalog_is_synthetic_and_uses_worker() {
    auto state = std::make_shared<FakeBehavior>();
    auto platform = std::make_shared<FakePlatform>(state);
    TestService service(platform);
    const auto caller = std::this_thread::get_id();
    CHECK(service.catalog().state == CatalogState::idle);
    CHECK(!service.start(DeviceToken{}));
    const auto catalog = enumerate_devices(service);
    CHECK(catalog.state == CatalogState::ready);
    CHECK_EQ(catalog.devices.size(), 2U);
    CHECK(catalog.devices.at(0).display_name == "Synthetic Camera A");
    CHECK(catalog.devices.at(0).token.generation != 0);
    CHECK(state->catalog_thread != caller);
    const auto stale = catalog.devices.at(0).token;
    CHECK(enumerate_devices(service).state == CatalogState::ready);
    auto rejected = service.start(stale);
    CHECK(!rejected);
    CHECK_EQ(rejected.status.succeeded, false);

    state->catalog.clear();
    const auto empty = enumerate_devices(service);
    CHECK(empty.state == CatalogState::ready);
    CHECK(empty.devices.empty());
}

void test_tc65_tc66_video_only_and_startup_failure() {
    auto state = std::make_shared<FakeBehavior>();
    state->init_status = -50;
    TestService service(std::make_shared<FakePlatform>(state));
    const auto session_id = start_service(service);
    wait_until([&service]() {
        const auto value = service.snapshot();
        return value.state == CaptureState::error && value.cleanup_confirmed;
    }, "Partial startup error did not finish cleanly.");
    CHECK_EQ(service.snapshot().session_id, session_id);
    std::lock_guard lock(state->gate);
    CHECK_EQ(state->source_shutdown_calls, 1U);
    CHECK_EQ(state->read_calls, 0U);
    CHECK_EQ(state->finish_calls, 1U);
}

void test_tc67_callback_and_sync_failures_are_fatal() {
    auto state = std::make_shared<FakeBehavior>();
    state->reads = {ReadPlan{false, false, false, false, -60, 0, 0, 3, std::nullopt}};
    TestService service(std::make_shared<FakePlatform>(state));
    static_cast<void>(start_service(service));
    wait_until([&service]() {
        const auto value = service.snapshot();
        return value.state == CaptureState::error && value.cleanup_confirmed;
    }, "Synchronous ReadSample failure was not cleaned.");
    std::lock_guard lock(state->gate);
    CHECK_EQ(state->read_calls, 1U);
    CHECK_EQ(state->flush_calls, 1U);

    auto callback_state = std::make_shared<FakeBehavior>();
    callback_state->reads = {
        ReadPlan{true, true, false, false, 0, -61, kFlagStreamTick, 3, one_pixel()}
    };
    TestService callback_service(std::make_shared<FakePlatform>(callback_state));
    static_cast<void>(start_service(callback_service));
    wait_until([&callback_service]() {
        const auto value = callback_service.snapshot();
        return value.state == CaptureState::error && value.cleanup_confirmed;
    }, "Failed callback status was not fatal.");
    CHECK(!callback_service.take_latest().has_value());
}

void test_tc68_gaps_do_not_publish_or_refresh() {
    auto state = std::make_shared<FakeBehavior>();
    state->reads = {
        ReadPlan{true, false, false, false, 0, 0, kFlagStreamTick, 3, std::nullopt},
        ReadPlan{true, false, false, false, 0, 0, 0, 3, std::nullopt},
        ReadPlan{true, true, false, false, 0, 0, 0, 3, one_pixel()}
    };
    TestService service(std::make_shared<FakePlatform>(state));
    static_cast<void>(start_service(service));
    auto frame = std::optional<FramePacket>{};
    wait_until([&]() {
        frame = service.take_latest();
        return frame.has_value();
    }, "Valid frame after temporary gaps was not published.");
    CHECK_EQ(frame->identity.sequence, 1);
    CHECK_EQ(frame->frame.pixels.size(), 4U);
    CHECK_EQ(service.snapshot().freshness.state, FreshnessState::fresh);
    wait_until([&state]() {
        std::lock_guard lock(state->gate);
        return state->read_calls == 4U;
    }, "Exactly one read did not follow each completed read.");
    CHECK_EQ(service.stop(frame->identity.session_id).succeeded, true);
    wait_until([&service]() {
        return service.snapshot().state == CaptureState::idle;
    }, "Gap test did not stop cleanly.");
}

void test_tc70_sample_preflight_boundaries() {
    const std::array exact{
        BufferLengths{20, 24}
    };
    auto accepted = preflight_sample_buffers(exact);
    CHECK(accepted);
    CHECK_EQ(accepted.value->current_total, 20U);
    CHECK_EQ(accepted.value->maximum_total, 24U);

    const std::array too_large{
        BufferLengths{kMaxAccessibleInputBytes, kMaxAccessibleInputBytes},
        BufferLengths{1, 1}
    };
    CHECK(!preflight_sample_buffers(too_large));
    const std::array inconsistent{BufferLengths{25, 24}};
    CHECK(!preflight_sample_buffers(inconsistent));
    const std::array overflow{
        BufferLengths{std::numeric_limits<std::uint64_t>::max(), std::numeric_limits<std::uint64_t>::max()}
    };
    CHECK(!preflight_sample_buffers(overflow));
}

void test_tc71_tc90_tc91_frame_bounds_and_unlock_once() {
    const std::array<std::byte, 20> input{
        std::byte{0x33}, std::byte{0x22}, std::byte{0x11}, std::byte{0xA1},
        std::byte{0x66}, std::byte{0x55}, std::byte{0x44}, std::byte{0xA2},
        std::byte{0xEE}, std::byte{0xEE}, std::byte{0xEE}, std::byte{0xEE},
        std::byte{0x99}, std::byte{0x88}, std::byte{0x77}, std::byte{0xA3},
        std::byte{0xCC}, std::byte{0xBB}, std::byte{0xAA}, std::byte{0xA4}
    };
    std::uint32_t unlock_calls{};
    const auto surface = FrameLayout{input.data(), input.size(), 0, 12, 2, 2};
    auto converted = convert_locked_rgb32(surface, [&unlock_calls]() {
        ++unlock_calls;
        return NativeStatus::success();
    });
    CHECK(converted.status.succeeded);
    CHECK(converted.frame.has_value());
    CHECK_EQ(converted.frame->pixels, golden_frame());
    CHECK_EQ(unlock_calls, 1U);

    const auto truncated = FrameLayout{input.data(), 19, 0, 12, 2, 2};
    auto rejected = convert_locked_rgb32(truncated, [&unlock_calls]() {
        ++unlock_calls;
        return NativeStatus::success();
    });
    CHECK(!rejected.status.succeeded);
    CHECK(!rejected.frame.has_value());
    CHECK_EQ(unlock_calls, 2U);

    auto failed_unlock = convert_locked_rgb32(surface, [&unlock_calls]() {
        ++unlock_calls;
        return NativeStatus::failure(-70, "Injected Unlock failure.");
    });
    CHECK(!failed_unlock.status.cleanup_confirmed);
    CHECK(!failed_unlock.frame.has_value());
    CHECK_EQ(unlock_calls, 3U);
}

void test_tc72_tc73_tc86_flush_reconciliation() {
    auto state = std::make_shared<FakeBehavior>();
    state->reads = {ReadPlan{false, false, false, false, 0, 0, 0, 3, std::nullopt}};
    state->flush_modes = {CallbackMode::hold_open};
    TestService service(std::make_shared<FakePlatform>(state));
    const auto token = enumerate_devices(service).devices.front().token;
    auto started = service.start(token);
    CHECK(started);
    const auto id = *started.value;
    wait_until([&state]() {
        std::lock_guard lock(state->gate);
        return state->read_calls == 1;
    }, "Pending read was not issued.");
    CHECK(service.stop(id).succeeded);
    CHECK(service.stop(id).succeeded);
    wait_until([&state]() {
        std::lock_guard lock(state->gate);
        return state->flush_entered;
    }, "Stop did not issue Flush.");
    auto busy = service.start(token);
    CHECK(!busy);
    CHECK_EQ(service.snapshot().state, CaptureState::stopping);
    finish_held_flush(state);
    wait_until([&service]() {
        return service.snapshot().state == CaptureState::idle;
    }, "Flush completion did not finish teardown.");
    std::lock_guard lock(state->gate);
    CHECK_EQ(state->flush_calls, 1U);
    CHECK_EQ(state->source_shutdown_calls, 1U);
}

void test_tc74_partial_source_shutdown_paths() {
    auto no_reader = std::make_shared<FakeBehavior>();
    no_reader->reader_created = false;
    no_reader->init_status = -80;
    TestService service(std::make_shared<FakePlatform>(no_reader));
    static_cast<void>(start_service(service));
    wait_until([&service]() {
        const auto snapshot = service.snapshot();
        return snapshot.state == CaptureState::error && snapshot.cleanup_confirmed;
    }, "Source-only partial initialization did not clean up.");
    {
        std::lock_guard lock(no_reader->gate);
        CHECK_EQ(no_reader->flush_calls, 0U);
        CHECK_EQ(no_reader->source_shutdown_calls, 1U);
    }

    auto partial_reader = std::make_shared<FakeBehavior>();
    partial_reader->reader_created = true;
    partial_reader->init_status = -81;
    TestService reader_service(std::make_shared<FakePlatform>(partial_reader));
    static_cast<void>(start_service(reader_service));
    wait_until([&reader_service]() {
        const auto snapshot = reader_service.snapshot();
        return snapshot.state == CaptureState::error && snapshot.cleanup_confirmed;
    }, "Partial reader initialization did not clean up.");
    std::lock_guard lock(partial_reader->gate);
    CHECK_EQ(partial_reader->flush_calls, 1U);
    CHECK_EQ(partial_reader->source_shutdown_calls, 1U);
}

void test_tc75_callback_lease_and_final_release_barriers() {
    auto state = std::make_shared<FakeBehavior>();
    state->reads = {ReadPlan{true, true, true, false, 0, 0, 0, 3, one_pixel()}};
    state->flush_modes = {CallbackMode::hold_open};
    state->delay_final_release = true;
    TestService service(std::make_shared<FakePlatform>(state));
    const auto id = start_service(service);
    wait_until([&state]() {
        std::lock_guard lock(state->gate);
        return state->read_entered;
    }, "Callback test did not enter ReadSample.");
    CHECK(service.stop(id).succeeded);
    wait_until([&state]() {
        std::lock_guard lock(state->gate);
        return state->flush_entered;
    }, "Callback test did not enter Flush.");
    finish_held_flush(state);
    wait_until([&state]() {
        std::lock_guard lock(state->gate);
        return state->held_read.has_value();
    }, "Read callback lease was not held.");
    {
        std::lock_guard lock(state->gate);
        CHECK_EQ(state->source_shutdown_calls, 0U);
    }
    finish_held_read(state);
    wait_until([&state]() {
        std::lock_guard lock(state->gate);
        return state->reader_release_calls == 1U;
    }, "Reader references were not released after callback return.");
    {
        std::lock_guard lock(state->gate);
        CHECK_EQ(state->source_shutdown_calls, 0U);
        CHECK(state->delayed_final_target != nullptr);
    }
    finish_delayed_final_release(state);
    wait_until([&service]() {
        return service.snapshot().state == CaptureState::idle;
    }, "Final COM-release notification did not wake cleanup owner.");
}

void test_tc77_stop_during_start_and_repeat_stop() {
    auto state = std::make_shared<FakeBehavior>();
    state->pause_initialize = true;
    TestService service(std::make_shared<FakePlatform>(state));
    const auto id = start_service(service);
    wait_until([&state]() {
        std::lock_guard lock(state->gate);
        return state->initialize_entered;
    }, "Initialization did not enter its barrier.");
    CHECK_EQ(service.snapshot().state, CaptureState::starting);
    CHECK(service.stop(id).succeeded);
    CHECK(service.stop(id).succeeded);
    {
        std::lock_guard lock(state->gate);
        state->allow_initialize = true;
    }
    state->changed.notify_all();
    wait_until([&service]() {
        return service.snapshot().state == CaptureState::idle;
    }, "Stop during Starting did not finish as Idle.");
    std::lock_guard lock(state->gate);
    CHECK_EQ(state->read_calls, 0U);
    CHECK_EQ(state->source_shutdown_calls, 1U);
}

void test_tc78_tc84_admitted_read_stop_race() {
    auto state = std::make_shared<FakeBehavior>();
    state->pause_read = true;
    state->reads = {ReadPlan{true, true, false, false, 0, 0, 0, 3, one_pixel()}};
    TestService service(std::make_shared<FakePlatform>(state));
    const auto id = start_service(service);
    wait_until([&state]() {
        std::lock_guard lock(state->gate);
        return state->read_entered;
    }, "ReadSample admission was not reached.");
    CHECK(service.stop(id).succeeded);
    {
        std::lock_guard lock(state->gate);
        state->allow_read = true;
    }
    state->changed.notify_all();
    wait_until([&service]() {
        return service.snapshot().state == CaptureState::idle;
    }, "Admitted ReadSample did not finish checked teardown.");
    CHECK(!service.take_latest().has_value());
    std::lock_guard lock(state->gate);
    CHECK_EQ(state->read_calls, 1U);
}

void test_tc80_tc89_combined_flag_precedence_and_type_change() {
    const std::array<std::uint32_t, 3> terminal_combinations{
        kFlagEndOfStream | kFlagStreamTick,
        kFlagNewStream | kFlagStreamTick,
        kFlagAllEffectsRemoved | kFlagStreamTick
    };
    for (const auto flags : terminal_combinations) {
        auto state = std::make_shared<FakeBehavior>();
        state->reads = {ReadPlan{true, false, false, false, 0, 0, flags, 3, std::nullopt}};
        TestService service(std::make_shared<FakePlatform>(state));
        static_cast<void>(start_service(service));
        wait_until([&service]() {
            const auto snapshot = service.snapshot();
            return snapshot.state == CaptureState::error && snapshot.cleanup_confirmed;
        }, "Terminal/stream flag combination was not treated as control flow.");
        CHECK(!service.take_latest().has_value());
    }

    auto media_change = std::make_shared<FakeBehavior>();
    media_change->reads = {
        ReadPlan{true, false, false, false, 0, 0, kFlagCurrentMediaTypeChanged, 3, std::nullopt},
        ReadPlan{false, false, false, false, 0, 0, 0, 3, std::nullopt}
    };
    TestService media_service(std::make_shared<FakePlatform>(media_change));
    const auto id = start_service(media_service);
    wait_until([&media_change]() {
        std::lock_guard lock(media_change->gate);
        return media_change->revalidate_calls == 1U;
    }, "Media-type change was not revalidated.");
    CHECK(media_service.stop(id).succeeded);
    wait_until([&media_service]() {
        return media_service.snapshot().state == CaptureState::idle;
    }, "Supported media-type change did not stop cleanly.");
}

void test_tc81_stale_session_notification_isolated() {
    auto state = std::make_shared<FakeBehavior>();
    state->reads = {
        ReadPlan{true, true, false, false, 0, 0, 0, 3, one_pixel()},
        ReadPlan{false, false, false, false, 0, 0, 0, 3, std::nullopt}
    };
    TestService service(std::make_shared<FakePlatform>(state));
    const auto old_id = start_service(service);
    wait_until([&state]() {
        std::lock_guard lock(state->gate);
        return state->read_calls >= 2U;
    }, "Session A did not start its next read.");
    std::shared_ptr<CaptureCallbacks> old_callbacks;
    {
        std::lock_guard lock(state->gate);
        old_callbacks = state->callback_target;
    }
    CHECK(service.stop(old_id).succeeded);
    wait_until([&service]() {
        return service.snapshot().state == CaptureState::idle;
    }, "Session A did not clean up.");
    auto next = service.start(enumerate_devices(service).devices.front().token);
    CHECK(next);
    auto stale = old_callbacks->begin_read(0, 3, 0, true, MonotonicClock::now());
    stale.complete_read(ReadNotification{0, 3, 0, MonotonicClock::now(), one_pixel(), {}});
    CHECK(next.value.has_value());
    CHECK_EQ(service.snapshot().session_id, *next.value);
    CHECK(service.stop(*next.value).succeeded);
    wait_until([&service]() {
        return service.snapshot().state == CaptureState::idle;
    }, "Session B did not clean up.");
}

void test_tc82_tc83_early_callback_and_sync_failure() {
    auto success = std::make_shared<FakeBehavior>();
    success->reads = {
        ReadPlan{true, true, false, false, 0, 0, 0, 3, one_pixel()},
        ReadPlan{false, false, false, false, 0, 0, 0, 3, std::nullopt}
    };
    TestService service(std::make_shared<FakePlatform>(success));
    const auto id = start_service(service);
    std::optional<FramePacket> frame;
    wait_until([&]() {
        frame = service.take_latest();
        return frame.has_value();
    }, "Early callback frame was not published after native success.");
    CHECK_EQ(frame->identity.sequence, 1);
    CHECK(service.stop(id).succeeded);
    wait_until([&service]() {
        return service.snapshot().state == CaptureState::idle;
    }, "Early callback success did not clean up.");

    auto failed = std::make_shared<FakeBehavior>();
    failed->reads = {
        ReadPlan{true, true, false, false, -90, 0, 0, 3, one_pixel()}
    };
    TestService failed_service(std::make_shared<FakePlatform>(failed));
    static_cast<void>(start_service(failed_service));
    wait_until([&failed_service]() {
        const auto snapshot = failed_service.snapshot();
        return snapshot.state == CaptureState::error && snapshot.cleanup_confirmed;
    }, "Early callback candidate was not discarded on synchronous failure.");
    CHECK(!failed_service.take_latest().has_value());
    CHECK_EQ(failed_service.snapshot().native_code, -90);
    std::lock_guard lock(failed->gate);
    CHECK_EQ(failed->read_calls, 1U);
    CHECK_EQ(failed->flush_calls, 1U);
}

void test_tc85_unsolicited_and_duplicate_callbacks_fail_closed() {
    auto state = std::make_shared<FakeBehavior>();
    state->reads = {
        ReadPlan{true, true, false, true, 0, 0, 0, 3, one_pixel()}
    };
    TestService service(std::make_shared<FakePlatform>(state));
    static_cast<void>(start_service(service));
    wait_until([&service]() {
        const auto snapshot = service.snapshot();
        return snapshot.state == CaptureState::error && snapshot.cleanup_confirmed;
    }, "Detectable duplicate callback did not fail closed.");
    CHECK(!service.take_latest().has_value());
}

void test_tc86_onflush_before_native_return_and_wakeup() {
    auto state = std::make_shared<FakeBehavior>();
    state->reads = {ReadPlan{false, false, false, false, 0, 0, 0, 3, std::nullopt}};
    state->flush_modes = {CallbackMode::complete_inline};
    TestService service(std::make_shared<FakePlatform>(state));
    const auto id = start_service(service);
    wait_until([&state]() {
        std::lock_guard lock(state->gate);
        return state->read_calls == 1U;
    }, "No pending read was submitted.");
    CHECK(service.stop(id).succeeded);
    wait_until([&service]() {
        return service.snapshot().state == CaptureState::idle;
    }, "Early OnFlush notification was lost.");
    std::lock_guard lock(state->gate);
    CHECK_EQ(state->flush_calls, 1U);
    CHECK_EQ(state->source_shutdown_calls, 1U);
}

void test_tc79_service_destruction_waits_for_callback() {
    auto state = std::make_shared<FakeBehavior>();
    state->reads = {ReadPlan{true, true, true, false, 0, 0, 0, 3, one_pixel()}};
    auto service = std::make_unique<TestService>(std::make_shared<FakePlatform>(state));
    const auto id = start_service(*service);
    wait_until([&state]() {
        std::lock_guard lock(state->gate);
        return state->held_read.has_value();
    }, "Callback was not held for destruction test.");
    std::atomic<bool> destroyed{false};
    std::thread destroyer([instance = std::move(service), &destroyed]() mutable {
        instance.reset();
        destroyed.store(true, std::memory_order_release);
    });
    wait_until([&state]() {
        std::lock_guard lock(state->gate);
        return state->flush_entered;
    }, "Destructor did not request Stop and Flush.");
    CHECK(!destroyed.load(std::memory_order_acquire));
    finish_held_read(state);
    destroyer.join();
    CHECK(destroyed.load(std::memory_order_acquire));
    static_cast<void>(id);
}

void test_tc76_owner_and_catalog_thread_contract() {
    auto state = std::make_shared<FakeBehavior>();
    TestService service(std::make_shared<FakePlatform>(state));
    const auto caller = std::this_thread::get_id();
    CHECK(enumerate_devices(service).state == CatalogState::ready);
    CHECK(state->catalog_thread != caller);
    const auto id = start_service(service);
    wait_until([&state]() {
        std::lock_guard lock(state->gate);
        return state->read_calls != 0;
    }, "Owner thread did not execute a read.");
    {
        std::lock_guard lock(state->gate);
        CHECK(state->owner_thread != caller);
    }
    CHECK(service.stop(id).succeeded);
    wait_until([&service]() {
        return service.snapshot().state == CaptureState::idle;
    }, "Owner thread session did not finish.");
}

void test_tc67_tc88_error_flag_blocks_flush() {
    // ERROR wins before Flush admission, alone and combined with other flags or a sample.
    for (const auto extra : std::array<std::uint32_t, 3>{
             0U, kFlagStreamTick, kFlagStreamTick | kFlagEndOfStream}) {
        auto state = std::make_shared<FakeBehavior>();
        state->reads = {ReadPlan{true, true, false, false, 0, 0, kFlagError | extra, 3, one_pixel()}};
        TestService service(std::make_shared<FakePlatform>(state));
        static_cast<void>(start_service(service));
        wait_for_state(service, CaptureState::error, "ERROR flag did not reach a clean Error.");
        CHECK(!service.take_latest().has_value());
        CHECK(service.snapshot().native_code < 0);
        std::lock_guard lock(state->gate);
        CHECK_EQ(state->read_calls, 1U);
        CHECK_EQ(state->flush_calls, 0U);
        CHECK_EQ(state->source_shutdown_calls, 1U);
    }
}

void test_tc88_flush_admitted_before_error() {
    auto state = std::make_shared<FakeBehavior>();
    state->during_flush = [](CaptureCallbacks& callbacks) {
        // The pending read completes with ERROR while the admitted Flush is inside the call.
        auto read = callbacks.begin_read(0, 3, kFlagError, false, MonotonicClock::now());
        read.complete_read(ReadNotification{});
    };
    TestService service(std::make_shared<FakePlatform>(state));
    const auto id = start_service(service);
    wait_until([&state]() {
        std::lock_guard lock(state->gate);
        return state->read_calls == 1U;
    }, "Pending read was not issued.");
    CHECK(service.stop(id).succeeded);
    wait_for_state(service, CaptureState::error, "Admitted Flush did not complete after ERROR.");
    std::lock_guard lock(state->gate);
    CHECK_EQ(state->flush_calls, 1U);
    CHECK_EQ(state->read_calls, 1U);
    CHECK_EQ(state->source_shutdown_calls, 1U);
}

void test_tc73_missing_onflush_stays_unconfirmed() {
    auto state = std::make_shared<FakeBehavior>();
    state->flush_modes = {CallbackMode::none};
    TestService service(std::make_shared<FakePlatform>(state));
    const auto id = start_service(service);
    wait_for_read(state);
    CHECK(service.stop(id).succeeded);
    wait_until([&state]() {
        std::lock_guard lock(state->gate);
        return state->flush_entered;
    }, "Stop did not issue Flush.");
    check_unconfirmed(service);
    // A normal stop shows no text at first. A slow one names the step it is waiting for.
    const auto now = MonotonicClock::now();
    CHECK(service.snapshot(now).message.empty());
    const auto slow = service.snapshot(now + 2s);
    CHECK(slow.state == CaptureState::stopping);
    CHECK(slow.message.find("Cleanup step: flushing the reader") != std::string::npos);
    CHECK(service.stop(id).succeeded); // A repeated Stop does not restart the clock.
    CHECK(!service.snapshot(now + 1s).message.empty());
    service.keep_until_process_exit();
    std::lock_guard lock(state->gate);
    CHECK_EQ(state->flush_calls, 1U);
    CHECK_EQ(state->reader_release_calls, 0U);
    CHECK_EQ(state->source_shutdown_calls, 0U);
}

void run_contradictory_flush(
    const std::shared_ptr<FakeBehavior>& state,
    std::optional<std::int32_t> expected_code) {
    TestService service(std::make_shared<FakePlatform>(state));
    const auto id = start_service(service);
    wait_for_read(state);
    CHECK(service.stop(id).succeeded);
    wait_until([&service]() {
        return service.snapshot().native_code != 0;
    }, "Unconfirmed cleanup did not report an error.");
    check_unconfirmed(service);
    const auto snapshot = service.snapshot();
    CHECK(!snapshot.message.empty());
    if (expected_code) {
        CHECK_EQ(snapshot.native_code, *expected_code);
    }
    service.keep_until_process_exit();
    std::lock_guard lock(state->gate);
    CHECK_EQ(state->flush_calls, 1U);
    CHECK_EQ(state->reader_release_calls, 0U);
    CHECK_EQ(state->source_shutdown_calls, 0U);
}

void test_tc87_failed_and_duplicate_flush() {
    auto failed = std::make_shared<FakeBehavior>();
    failed->flush_modes = {CallbackMode::none};
    failed->flush_status = -100;
    run_contradictory_flush(failed, -100);

    auto early_then_failed = std::make_shared<FakeBehavior>();
    early_then_failed->flush_status = -101;
    run_contradictory_flush(early_then_failed, -101);

    auto duplicate = std::make_shared<FakeBehavior>();
    duplicate->during_flush = [](CaptureCallbacks& callbacks) {
        auto extra = callbacks.begin_flush();
        extra.complete_flush(kAllStreams);
    };
    run_contradictory_flush(duplicate, std::nullopt);

    auto wrong_stream = std::make_shared<FakeBehavior>();
    wrong_stream->flush_modes = {CallbackMode::none};
    wrong_stream->during_flush = [](CaptureCallbacks& callbacks) {
        auto only = callbacks.begin_flush();
        only.complete_flush(3);
    };
    run_contradictory_flush(wrong_stream, std::nullopt);
}

void test_tc85_unsolicited_callbacks() {
    for (const bool use_flush : {false, true}) {
        auto state = std::make_shared<FakeBehavior>();
        state->pause_read = true;
        TestService service(std::make_shared<FakePlatform>(state));
        static_cast<void>(start_service(service));
        std::shared_ptr<CaptureCallbacks> callbacks;
        wait_until([&]() {
            std::lock_guard lock(state->gate);
            callbacks = state->callback_target;
            return state->read_entered;
        }, "Read was not entered.");
        if (use_flush) {
            // No Flush was requested yet.
            callbacks->begin_flush().complete_flush(kAllStreams);
        } else {
            callbacks->begin_read(0, 3, 0, false, MonotonicClock::now()).complete_read({});
            callbacks->begin_read(0, 3, 0, true, MonotonicClock::now()).complete_read({});
        }
        CHECK(service.snapshot().state == CaptureState::stopping);
        callbacks.reset();
        {
            std::lock_guard lock(state->gate);
            state->allow_read = true;
        }
        state->changed.notify_all();
        wait_for_state(service, CaptureState::error, "Unsolicited callback did not fail cleanly.");
        CHECK(!service.take_latest().has_value());
        std::lock_guard lock(state->gate);
        CHECK_EQ(state->read_calls, 1U);
        CHECK_EQ(state->flush_calls, 1U);
    }
}

void test_wrong_stream_and_unknown_flag_fail_closed() {
    for (const auto& plan : {
             ReadPlan{true, true, false, false, 0, 0, 0, 4, one_pixel()},
             ReadPlan{true, true, false, false, 0, 0, 0x400U, 3, one_pixel()}}) {
        auto state = std::make_shared<FakeBehavior>();
        state->reads = {plan};
        TestService service(std::make_shared<FakePlatform>(state));
        static_cast<void>(start_service(service));
        wait_for_state(service, CaptureState::error, "Unexpected stream or flag was accepted.");
        CHECK(!service.take_latest().has_value());
    }
}

void test_tc75_flush_and_event_leases_block_cleanup() {
    auto state = std::make_shared<FakeBehavior>();
    TestService service(std::make_shared<FakePlatform>(state));
    const auto id = start_service(service);
    std::shared_ptr<CaptureCallbacks> callbacks;
    wait_until([&]() {
        std::lock_guard lock(state->gate);
        callbacks = state->callback_target;
        return state->read_calls == 1U;
    }, "Read was not issued.");
    {
        auto event = callbacks->begin_event();
        CHECK(service.stop(id).succeeded);
        wait_until([&state]() {
            std::lock_guard lock(state->gate);
            return state->flush_entered;
        }, "Flush was not issued.");
        std::this_thread::sleep_for(50ms);
        {
            std::lock_guard lock(state->gate);
            CHECK_EQ(state->reader_release_calls, 0U);
            CHECK_EQ(state->source_shutdown_calls, 0U);
        }
        event.complete_event(0, {});
    }
    wait_for_state(service, CaptureState::idle, "Released event lease did not allow cleanup.");

    auto flush_state = std::make_shared<FakeBehavior>();
    flush_state->flush_modes = {CallbackMode::hold_open};
    TestService flush_service(std::make_shared<FakePlatform>(flush_state));
    const auto flush_id = start_service(flush_service);
    wait_for_read(flush_state);
    CHECK(flush_service.stop(flush_id).succeeded);
    std::this_thread::sleep_for(50ms);
    {
        std::lock_guard lock(flush_state->gate);
        CHECK_EQ(flush_state->reader_release_calls, 0U);
    }
    finish_held_flush(flush_state);
    wait_for_state(flush_service, CaptureState::idle, "Released Flush lease did not allow cleanup.");
}

void test_failed_event_is_fatal() {
    auto state = std::make_shared<FakeBehavior>();
    TestService service(std::make_shared<FakePlatform>(state));
    static_cast<void>(start_service(service));
    std::shared_ptr<CaptureCallbacks> callbacks;
    wait_until([&]() {
        std::lock_guard lock(state->gate);
        callbacks = state->callback_target;
        return state->read_calls == 1U;
    }, "Read was not issued.");
    callbacks->begin_event().complete_event(-120, {});
    wait_for_state(service, CaptureState::error, "Failed event did not stop the session.");
    CHECK_EQ(service.snapshot().native_code, -120);
}

void test_tc74_tc76_cleanup_failures_block_restart() {
    auto source_failure = std::make_shared<FakeBehavior>();
    source_failure->fail_source_shutdown = true;
    TestService service(std::make_shared<FakePlatform>(source_failure));
    const auto id = start_service(service);
    wait_for_read(source_failure);
    CHECK(service.stop(id).succeeded);
    wait_until([&service]() { return service.snapshot().native_code == -3; },
        "Source Shutdown failure was not reported.");
    check_unconfirmed(service);
    service.keep_until_process_exit();
    {
        std::lock_guard lock(source_failure->gate);
        CHECK_EQ(source_failure->source_shutdown_calls, 1U);
        CHECK_EQ(source_failure->finish_calls, 0U);
    }

    auto mf_failure = std::make_shared<FakeBehavior>();
    mf_failure->fail_mf_shutdown = true;
    TestService mf_service(std::make_shared<FakePlatform>(mf_failure));
    const auto mf_id = start_service(mf_service);
    wait_for_read(mf_failure);
    CHECK(mf_service.stop(mf_id).succeeded);
    wait_until([&mf_service]() { return mf_service.snapshot().native_code == -4; },
        "MFShutdown failure was not reported.");
    check_unconfirmed(mf_service);
    // The owner has already returned, so destruction completes without claiming a clean stop.
    mf_service.destroy();
    std::lock_guard lock(mf_failure->gate);
    CHECK_EQ(mf_failure->finish_calls, 1U);
}

void test_exceptions_clean_up_and_allow_retry() {
    auto state = std::make_shared<FakeBehavior>();
    state->throw_create = true;
    TestService service(std::make_shared<FakePlatform>(state));
    static_cast<void>(start_service(service));
    wait_for_state(service, CaptureState::error, "create_session exception was not cleaned up.");
    CHECK(service.snapshot().message == "Injected create exception.");

    {
        std::lock_guard lock(state->gate);
        state->throw_create = false;
        state->throw_initialize = true;
    }
    static_cast<void>(start_service(service));
    wait_for_state(service, CaptureState::error, "initialize exception was not cleaned up.");
    {
        std::lock_guard lock(state->gate);
        CHECK_EQ(state->flush_calls, 1U);
        CHECK_EQ(state->source_shutdown_calls, 1U);
        CHECK_EQ(state->finish_calls, 1U);
        state->throw_initialize = false;
        state->throw_revalidate = true;
        state->reads = {
            ReadPlan{true, false, false, false, 0, 0, kFlagCurrentMediaTypeChanged, 3, std::nullopt}};
    }
    static_cast<void>(start_service(service));
    wait_for_state(service, CaptureState::error, "Revalidation exception was not cleaned up.");
    {
        std::lock_guard lock(state->gate);
        CHECK_EQ(state->flush_calls, 2U);
        CHECK_EQ(state->source_shutdown_calls, 2U);
        state->throw_revalidate = false;
    }
    const auto id = start_service(service);
    CHECK(service.stop(id).succeeded);
    wait_for_state(service, CaptureState::idle, "Clean retry failed.");
    CHECK(service.stop(id).succeeded);
    CHECK(!service.stop(id + 1).succeeded);
}

void test_enumeration_is_asynchronous() {
    auto state = std::make_shared<FakeBehavior>();
    TestService service(std::make_shared<FakePlatform>(state));
    const auto token = enumerate_devices(service).devices.front().token;
    {
        std::lock_guard lock(state->gate);
        state->pause_catalog = true;
        state->catalog_entered = false;
    }
    // This returns although the native call cannot finish until allow_catalog is set below.
    const auto request = service.begin_enumeration();
    CHECK(request);
    wait_until([&state]() {
        std::lock_guard lock(state->gate);
        return state->catalog_entered;
    }, "Catalog worker did not start.");
    CHECK(service.catalog().state == CatalogState::in_progress);
    CHECK(service.catalog().devices.empty());
    CHECK(!service.begin_enumeration());
    CHECK(!service.start(token));
    CHECK(service.snapshot().state == CaptureState::idle);
    {
        std::lock_guard lock(state->gate);
        state->allow_catalog = true;
    }
    state->changed.notify_all();
    wait_until([&service]() { return service.catalog().state == CatalogState::ready; },
        "Catalog did not become ready.");
    CHECK_EQ(service.catalog().request_id, *request.value);
    CHECK(!service.start(token));

    const auto id = start_service(service);
    CHECK(!service.begin_enumeration());
    CHECK(service.stop(id).succeeded);
    wait_for_state(service, CaptureState::idle, "Session after enumeration did not stop.");
}

void test_enumeration_failure_and_destruction() {
    auto state = std::make_shared<FakeBehavior>();
    state->fail_catalog = true;
    TestService service(std::make_shared<FakePlatform>(state));
    const auto failed = enumerate_devices(service);
    CHECK(failed.state == CatalogState::failed);
    CHECK_EQ(failed.status.native_code, -7);
    CHECK(failed.devices.empty());
    state->fail_catalog = false;
    state->throw_catalog = true;
    CHECK(enumerate_devices(service).state == CatalogState::failed);
    state->throw_catalog = false;
    CHECK(enumerate_devices(service).state == CatalogState::ready);

    auto blocked = std::make_shared<FakeBehavior>();
    blocked->pause_catalog = true;
    auto owner = std::make_unique<TestService>(std::make_shared<FakePlatform>(blocked));
    CHECK(owner->begin_enumeration());
    wait_until([&blocked]() {
        std::lock_guard lock(blocked->gate);
        return blocked->catalog_entered;
    }, "Catalog worker did not start.");
    std::atomic<bool> destroyed{false};
    std::thread destroyer([instance = std::move(owner), &destroyed]() mutable {
        instance.reset();
        destroyed.store(true);
    });
    std::this_thread::sleep_for(50ms);
    const bool waited = !destroyed.load();
    {
        std::lock_guard lock(blocked->gate);
        blocked->allow_catalog = true;
    }
    blocked->changed.notify_all();
    destroyer.join();
    CHECK(waited);
}

void test_preview_platform() {
    auto state = std::make_shared<FakeBehavior>();
    state->throw_catalog = true; // Any camera enumeration would be reported as a failure.
    const auto platform = std::make_shared<PreviewPlatform>(std::make_shared<FakePlatform>(state));
    TestService service(platform);
    const auto only_pattern = enumerate_devices(service);
    CHECK(only_pattern.state == CatalogState::ready);
    CHECK_EQ(only_pattern.devices.size(), 1U);
    CHECK(!state->catalog_entered);

    for (int round = 0; round < 3; ++round) {
        const auto started = service.start(enumerate_devices(service).devices.back().token);
        CHECK(started);
        std::optional<FramePacket> frame;
        wait_until([&]() {
            if (auto next = service.take_latest()) {
                frame = std::move(next);
            }
            return frame && frame->identity.sequence >= 3;
        }, "The test pattern did not keep producing frames.");
        CHECK_EQ(frame->frame.width, kTestPatternWidth);
        const auto pixel = [&frame](int x, int y) {
            const auto offset = (static_cast<std::size_t>(y) * kTestPatternWidth +
                                 static_cast<std::size_t>(x)) * 4U;
            return std::array{std::to_integer<int>(frame->frame.pixels[offset]),
                std::to_integer<int>(frame->frame.pixels[offset + 1]),
                std::to_integer<int>(frame->frame.pixels[offset + 2])};
        };
        CHECK(pixel(40, 100) == (std::array{255, 255, 255}));
        CHECK(pixel(280, 100) == (std::array{0, 255, 1}));
        CHECK(pixel(440, 100) == (std::array{254, 0, 0}));
        CHECK(pixel(520, 100) == (std::array{0, 0, 255}));
        CHECK(service.snapshot().format.has_value());
        CHECK(service.stop(*started.value).succeeded);
        wait_for_state(service, CaptureState::idle, "The test pattern did not stop.");
    }

    // A failed camera list still offers the test pattern, together with the reason.
    platform->set_cameras_included(true);
    const auto thrown = enumerate_devices(service);
    CHECK(thrown.state == CatalogState::ready);
    CHECK_EQ(thrown.devices.size(), 1U);
    CHECK(!thrown.status.message.empty());
    state->throw_catalog = false;
    state->fail_catalog = true;
    const auto failed = enumerate_devices(service);
    CHECK(failed.state == CatalogState::ready);
    CHECK_EQ(failed.devices.size(), 1U);
    CHECK(failed.status.message == "Injected catalog failure.");
    const auto started = service.start(failed.devices.front().token);
    CHECK(started);
    CHECK(service.stop(*started.value).succeeded);
    wait_for_state(service, CaptureState::idle, "The test pattern did not stop after a failed list.");
    state->fail_catalog = false;
    const auto all = enumerate_devices(service);
    CHECK_EQ(all.devices.size(), state->catalog.size() + 1U);
    CHECK(all.status.message.empty());
}

// The test pattern does not need the cameras, so losing them must not block it.
void test_pattern_without_cameras() {
    const auto cameras = std::make_shared<FakePlatform>(std::make_shared<FakeBehavior>());
    const auto platform = std::make_shared<PreviewPlatform>(cameras);
    platform->set_cameras_included(true);
    TestService service(platform);
    const auto catalog = enumerate_devices(service);
    CHECK_EQ(catalog.devices.size(), 3U);
    cameras->unavailable_ = true;
    const auto refused = service.start(catalog.devices.front().token);
    CHECK(!refused);
    CHECK(refused.status.message == "Injected loss.");
    const auto started = service.start(catalog.devices.back().token);
    CHECK(started);
    wait_until([&service]() { return service.take_latest().has_value(); },
        "The test pattern needs the cameras.");
    CHECK(service.stop(*started.value).succeeded);
    wait_for_state(service, CaptureState::idle, "The test pattern did not stop.");
}

// Forwards to the real test pattern, but presses Stop just before the first read is issued. The
// first frame is due at once, so its delivery races with the Flush that follows.
class StopRacePlatform final : public BackendPlatform {
public:
    BackendResult<std::vector<NativeDevice>> enumerate_video_devices() override {
        return pattern_.enumerate_video_devices();
    }
    std::unique_ptr<NativeCaptureSession> create_session(
        const NativeDevice& device, const CaptureOptions& options, NativeStatus& status) override {
        return std::make_unique<Session>(*this, pattern_.create_session(device, options, status));
    }
    std::function<void()> press_stop;
    std::chrono::nanoseconds flush_delay{};

private:
    class Session final : public NativeCaptureSession {
    public:
        Session(StopRacePlatform& owner, std::unique_ptr<NativeCaptureSession> inner)
            : owner_(owner), inner_(std::move(inner)) {}
        NativeStatus initialize(std::shared_ptr<CaptureCallbacks> callbacks,
            const std::function<bool()>& stop_requested) override {
            return inner_->initialize(std::move(callbacks), stop_requested);
        }
        std::uint32_t video_stream_index() const noexcept override { return inner_->video_stream_index(); }
        std::optional<MonotonicClock::duration> nominal_frame_period() const noexcept override {
            return inner_->nominal_frame_period();
        }
        std::int32_t read_sample() noexcept override {
            owner_.press_stop();
            return inner_->read_sample();
        }
        std::int32_t flush() noexcept override {
            const auto until = MonotonicClock::now() + owner_.flush_delay;
            while (MonotonicClock::now() < until) {
            }
            return inner_->flush();
        }
        NativeStatus revalidate_current_media_type() override { return NativeStatus::success(); }
        bool reader_was_created() const noexcept override { return inner_->reader_was_created(); }
        void release_reader_and_callback_references() noexcept override {
            inner_->release_reader_and_callback_references();
        }
        bool source_was_created() const noexcept override { return inner_->source_was_created(); }
        NativeStatus shutdown_source_once() noexcept override { return inner_->shutdown_source_once(); }
        NativeStatus finish_media_foundation() noexcept override { return inner_->finish_media_foundation(); }
        bool owner_must_remain_alive() const noexcept override { return false; }

    private:
        StopRacePlatform& owner_;
        std::unique_ptr<NativeCaptureSession> inner_;
    };

    PreviewPlatform pattern_{std::make_shared<FakePlatform>(std::make_shared<FakeBehavior>())};
};

void test_pattern_stop_race() {
    const auto platform = std::make_shared<StopRacePlatform>();
    TestService service(platform);
    const auto token = enumerate_devices(service).devices.front().token;
    std::atomic<std::int64_t> id{};
    platform->press_stop = [&service, &id]() {
        while (id == 0) {
            std::this_thread::yield();
        }
        static_cast<void>(service.stop(id));
    };
    for (int round = 0; round < 6000; ++round) {
        id = 0;
        platform->flush_delay = std::chrono::nanoseconds{(round % 100) * 200};
        const auto started = service.start(token);
        CHECK(started);
        id = *started.value;
        // Sleeping would take up to 16 ms a round on Windows, so this waits without it.
        const auto deadline = MonotonicClock::now() + 3s;
        while (service.snapshot().state != CaptureState::idle &&
               service.snapshot().state != CaptureState::error) {
            if (MonotonicClock::now() >= deadline) {
                throw TestFailure("Stop " + std::to_string(round) + " did not finish.");
            }
            std::this_thread::yield();
        }
        if (service.snapshot().state != CaptureState::idle) {
            throw TestFailure("Stop " + std::to_string(round) + " ended in an error: " +
                service.snapshot().message);
        }
    }
}

// Reading the clock before waiting for the state could make the newest frame look like it came
// from the future.
void test_snapshot_clock() {
    auto state = std::make_shared<FakeBehavior>();
    ReadPlan plan;
    plan.callback = true;
    plan.has_sample = true;
    plan.stream_index = 3;
    plan.frame = one_pixel();
    state->reads.assign(1, plan);
    TestService service(std::make_shared<FakePlatform>(state));
    const auto before = MonotonicClock::now();
    const auto id = start_service(service);
    wait_until([&service]() { return service.take_latest().has_value(); }, "No frame arrived.");
    CHECK(service.snapshot(before).freshness.state == FreshnessState::invalid_time);
    CHECK(service.snapshot().freshness.state == FreshnessState::fresh);
    CHECK(service.stop(id).succeeded);
    wait_for_state(service, CaptureState::idle, "Session did not stop.");
}

static_assert(noexcept(std::declval<CaptureCallbacks&>().begin_read(0, 0, 0, false, {})));
static_assert(noexcept(std::declval<CaptureCallbacks&>().begin_flush()));
static_assert(noexcept(std::declval<CaptureCallbacks&>().begin_event()));

} // namespace

int main(int argc, char** argv) {
    const std::array tests{
        TestCase{"TC64.CatalogSyntheticWorker", test_tc64_catalog_is_synthetic_and_uses_worker},
        TestCase{"TC74.StartupFailureCleanup", test_tc65_tc66_video_only_and_startup_failure},
        TestCase{"TC67.CallbackAndSynchronousFailures", test_tc67_callback_and_sync_failures_are_fatal},
        TestCase{"TC68.GapsAndFreshness", test_tc68_gaps_do_not_publish_or_refresh},
        TestCase{"TC70.AggregateBufferPreflight", test_tc70_sample_preflight_boundaries},
        TestCase{"TC71.LockedFrameBoundsAndUnlock", test_tc71_tc90_tc91_frame_bounds_and_unlock_once},
        TestCase{"TC72.StopWithPendingRead", test_tc72_tc73_tc86_flush_reconciliation},
        TestCase{"TC74.PartialInitializationShutdown", test_tc74_partial_source_shutdown_paths},
        TestCase{"TC75.ReadLeaseAndFinalRelease", test_tc75_callback_lease_and_final_release_barriers},
        TestCase{"TC77.StopDuringStarting", test_tc77_stop_during_start_and_repeat_stop},
        TestCase{"TC78.AdmittedReadStopRace", test_tc78_tc84_admitted_read_stop_race},
        TestCase{"TC80.FlagsAndMediaChanges", test_tc80_tc89_combined_flag_precedence_and_type_change},
        TestCase{"TC81.StaleSessionIsolation", test_tc81_stale_session_notification_isolated},
        TestCase{"TC82.EarlyCallbackAndFailure", test_tc82_tc83_early_callback_and_sync_failure},
        TestCase{"TC85.DuplicateReadCallback", test_tc85_unsolicited_and_duplicate_callbacks_fail_closed},
        TestCase{"TC86.EarlyOnFlush", test_tc86_onflush_before_native_return_and_wakeup},
        TestCase{"TC79.DestructionBarrier", test_tc79_service_destruction_waits_for_callback},
        TestCase{"TC76.ThreadOwnership", test_tc76_owner_and_catalog_thread_contract},
        TestCase{"TC67.ErrorFlagBlocksFlush", test_tc67_tc88_error_flag_blocks_flush},
        TestCase{"TC88.FlushAdmittedBeforeError", test_tc88_flush_admitted_before_error},
        TestCase{"TC73.MissingOnFlush", test_tc73_missing_onflush_stays_unconfirmed},
        TestCase{"TC87.FailedAndDuplicateFlush", test_tc87_failed_and_duplicate_flush},
        TestCase{"TC85.UnsolicitedCallbacks", test_tc85_unsolicited_callbacks},
        TestCase{"TC80.WrongStreamAndUnknownFlag", test_wrong_stream_and_unknown_flag_fail_closed},
        TestCase{"TC75.FlushAndEventLeases", test_tc75_flush_and_event_leases_block_cleanup},
        TestCase{"TC75.FailedEvent", test_failed_event_is_fatal},
        TestCase{"TC74.CleanupFailures", test_tc74_tc76_cleanup_failures_block_restart},
        TestCase{"TC77.ExceptionsAndRetry", test_exceptions_clean_up_and_allow_retry},
        TestCase{"TC64.AsynchronousEnumeration", test_enumeration_is_asynchronous},
        TestCase{"TC64.EnumerationFailureAndDestruction", test_enumeration_failure_and_destruction},
        TestCase{"PATTERN.PreviewPlatform", test_preview_platform},
        TestCase{"PATTERN.WithoutCameras", test_pattern_without_cameras},
        TestCase{"PATTERN.StopRace", test_pattern_stop_race},
        TestCase{"TC68.SnapshotClock", test_snapshot_clock}
    };
    return run_tests(tests, argc, argv);
}
