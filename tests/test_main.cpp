#include "webcam_interface/freshness.hpp"
#include "webcam_interface/identity.hpp"
#include "webcam_interface/latest_frame_mailbox.hpp"
#include "webcam_interface/synthetic_frame_source.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using namespace webcam_interface;

class TestFailure final : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

void expect(bool condition, const char* expression, int line) {
    if (!condition) {
        throw TestFailure("line " + std::to_string(line) + ": " + expression);
    }
}

#define EXPECT_TRUE(expression) expect(static_cast<bool>(expression), #expression, __LINE__)
#define EXPECT_EQ(actual, expected) \
    expect((actual) == (expected), #actual " == " #expected, __LINE__)

void expect_error(CoreError actual, CoreError expected, int line) {
    if (actual != expected) {
        throw TestFailure(
            "line " + std::to_string(line) + ": expected " +
            std::string(to_string(expected)) + ", got " + std::string(to_string(actual)));
    }
}

#define EXPECT_ERROR(actual, expected) expect_error((actual), (expected), __LINE__)

void expect_output(const RgbaFrame& frame, const std::vector<std::byte>& expected, int line) {
    if (frame.pixels != expected) {
        throw TestFailure("line " + std::to_string(line) + ": RGBA bytes differ from golden vector");
    }
}

#define EXPECT_OUTPUT(frame, expected) expect_output((frame), (expected), __LINE__)

std::vector<std::byte> golden_2x2() {
    return {
        std::byte{0x11}, std::byte{0x22}, std::byte{0x33}, std::byte{0xFF},
        std::byte{0x44}, std::byte{0x55}, std::byte{0x66}, std::byte{0xFF},
        std::byte{0x77}, std::byte{0x88}, std::byte{0x99}, std::byte{0xFF},
        std::byte{0xAA}, std::byte{0xBB}, std::byte{0xCC}, std::byte{0xFF}
    };
}

void test_positive_orientation_golden() {
    const std::array input{
        std::byte{0x33}, std::byte{0x22}, std::byte{0x11}, std::byte{0x00},
        std::byte{0x66}, std::byte{0x55}, std::byte{0x44}, std::byte{0x00},
        std::byte{0xEE}, std::byte{0xEE}, std::byte{0xEE}, std::byte{0xEE},
        std::byte{0x99}, std::byte{0x88}, std::byte{0x77}, std::byte{0x00},
        std::byte{0xCC}, std::byte{0xBB}, std::byte{0xAA}, std::byte{0x00}
    };
    const FrameLayout layout{input.data(), input.size(), 0, 12, 2, 2};
    const auto converted = convert_bgrx_to_rgba8(layout);

    EXPECT_TRUE(converted);
    EXPECT_OUTPUT(*converted.value, golden_2x2());
}

void test_negative_orientation_golden() {
    const std::array input{
        std::byte{0x99}, std::byte{0x88}, std::byte{0x77}, std::byte{0x00},
        std::byte{0xCC}, std::byte{0xBB}, std::byte{0xAA}, std::byte{0x00},
        std::byte{0xEE}, std::byte{0xEE}, std::byte{0xEE}, std::byte{0xEE},
        std::byte{0x33}, std::byte{0x22}, std::byte{0x11}, std::byte{0x00},
        std::byte{0x66}, std::byte{0x55}, std::byte{0x44}, std::byte{0x00}
    };
    const FrameLayout layout{input.data(), input.size(), 12, -12, 2, 2};
    const auto converted = convert_bgrx_to_rgba8(layout);

    EXPECT_TRUE(converted);
    EXPECT_OUTPUT(*converted.value, golden_2x2());
}

void test_exact_and_truncated_input_spans() {
    const std::array input{
        std::byte{0x33}, std::byte{0x22}, std::byte{0x11}, std::byte{0x00},
        std::byte{0x66}, std::byte{0x55}, std::byte{0x44}, std::byte{0x00},
        std::byte{0xEE}, std::byte{0xEE}, std::byte{0xEE}, std::byte{0xEE},
        std::byte{0x99}, std::byte{0x88}, std::byte{0x77}, std::byte{0x00},
        std::byte{0xCC}, std::byte{0xBB}, std::byte{0xAA}, std::byte{0x00}
    };

    const FrameLayout exact{input.data(), 20, 0, 12, 2, 2};
    EXPECT_TRUE(validate_frame_layout(exact));

    const FrameLayout truncated{input.data(), 19, 0, 12, 2, 2};
    const auto rejected = convert_bgrx_to_rgba8(truncated);
    EXPECT_ERROR(rejected.error, CoreError::row_out_of_bounds);
    EXPECT_TRUE(!rejected.value.has_value());
}

void test_invalid_dimensions_stride_and_offset() {
    const std::array input{
        std::byte{0x03}, std::byte{0x02}, std::byte{0x01}, std::byte{0xA5}
    };

    EXPECT_ERROR(
        validate_frame_layout(FrameLayout{input.data(), input.size(), 0, 4, 0, 1}).error,
        CoreError::invalid_dimensions);
    EXPECT_ERROR(
        validate_frame_layout(FrameLayout{input.data(), input.size(), 0, 4, -1, 1}).error,
        CoreError::invalid_dimensions);
    EXPECT_ERROR(
        validate_frame_layout(FrameLayout{input.data(), input.size(), -1, 4, 1, 1}).error,
        CoreError::invalid_top_row_offset);
    EXPECT_ERROR(
        validate_frame_layout(FrameLayout{input.data(), input.size(), 0, 3, 1, 1}).error,
        CoreError::stride_too_small);
    EXPECT_ERROR(
        validate_frame_layout(FrameLayout{
            input.data(), input.size(), 0, std::numeric_limits<std::int64_t>::min(), 1, 1
        }).error,
        CoreError::extreme_stride);
    EXPECT_ERROR(
        validate_frame_layout(FrameLayout{
            input.data(), input.size(), std::numeric_limits<std::int64_t>::max(), 4, 1, 2
        }).error,
        CoreError::arithmetic_overflow);
    EXPECT_ERROR(
        validate_frame_layout(FrameLayout{input.data(), input.size(), 13, 8, 2, 1}).error,
        CoreError::row_out_of_bounds);
    EXPECT_ERROR(
        validate_frame_layout(FrameLayout{input.data(), input.size(), 0, -12, 2, 2}).error,
        CoreError::row_out_of_bounds);
}

void test_null_and_overflowing_base_addresses() {
    const FrameLayout null_layout{nullptr, 4, 0, 4, 1, 1};
    EXPECT_ERROR(validate_frame_layout(null_layout).error, CoreError::null_buffer);

    const auto max_address = std::numeric_limits<std::uintptr_t>::max();
    const auto near_end = reinterpret_cast<const std::byte*>(max_address - 4U);
    const FrameLayout overflowing_address{near_end, 20, 0, 4, 1, 1};
    EXPECT_ERROR(
        validate_frame_layout(overflowing_address).error,
        CoreError::address_range_overflow);
}

void test_nonzero_x_is_opaque_alpha() {
    const std::array input{
        std::byte{0x03}, std::byte{0x02}, std::byte{0x01}, std::byte{0x10},
        std::byte{0x30}, std::byte{0x20}, std::byte{0x10}, std::byte{0xFE}
    };
    const FrameLayout layout{input.data(), input.size(), 0, 8, 2, 1};
    const auto converted = convert_bgrx_to_rgba8(layout);

    EXPECT_TRUE(converted);
    EXPECT_OUTPUT(*converted.value, (std::vector<std::byte>{
        std::byte{0x01}, std::byte{0x02}, std::byte{0x03}, std::byte{0xFF},
        std::byte{0x10}, std::byte{0x20}, std::byte{0x30}, std::byte{0xFF}
    }));
}

void test_frame_size_and_dimension_boundaries() {
    std::vector<std::byte> exact_cap(kMaxRgbaFrameBytes);
    const FrameLayout exact{
        exact_cap.data(),
        exact_cap.size(),
        0,
        16384,
        4096,
        4096
    };
    const auto exact_check = validate_frame_layout(exact);
    EXPECT_TRUE(exact_check);
    EXPECT_EQ(exact_check.value->output_bytes, 67108864U);

    const std::array small_input{std::byte{0}};
    const FrameLayout above_cap{small_input.data(), 1, 0, 16384, 4096, 4097};
    EXPECT_ERROR(
        validate_frame_layout(above_cap).error,
        CoreError::output_frame_too_large);

    const FrameLayout too_wide{small_input.data(), 1, 0, 65540, 16385, 1};
    EXPECT_ERROR(
        validate_frame_layout(too_wide).error,
        CoreError::dimension_limit_exceeded);

    const FrameLayout too_tall{small_input.data(), 1, 0, 4, 1, 16385};
    EXPECT_ERROR(
        validate_frame_layout(too_tall).error,
        CoreError::dimension_limit_exceeded);
}

void test_input_buffer_limit() {
    const std::array input{std::byte{0}};
    const FrameLayout too_large{
        input.data(),
        kMaxAccessibleInputBytes + 1U,
        0,
        4,
        1,
        1
    };
    EXPECT_ERROR(
        validate_frame_layout(too_large).error,
        CoreError::input_buffer_too_large);
}

void test_synthetic_source_is_deterministic_for_both_orientations() {
    SyntheticFrameSource top_source_a;
    SyntheticFrameSource top_source_b;
    SyntheticFrameSource bottom_source;

    const auto top_a = top_source_a.next(2, 2, 4, RowOrientation::top_down);
    const auto top_b = top_source_b.next(2, 2, 4, RowOrientation::top_down);
    const auto bottom = bottom_source.next(2, 2, 4, RowOrientation::bottom_up);
    EXPECT_TRUE(top_a);
    EXPECT_TRUE(top_b);
    EXPECT_TRUE(bottom);
    EXPECT_EQ(top_a.value->storage, top_b.value->storage);

    const auto top_rgba = convert_bgrx_to_rgba8(top_a.value->layout());
    const auto bottom_rgba = convert_bgrx_to_rgba8(bottom.value->layout());
    EXPECT_TRUE(top_rgba);
    EXPECT_TRUE(bottom_rgba);
    EXPECT_EQ(top_rgba.value->pixels, bottom_rgba.value->pixels);
    EXPECT_OUTPUT(*top_rgba.value, (std::vector<std::byte>{
        std::byte{0x00}, std::byte{0x00}, std::byte{0x00}, std::byte{0xFF},
        std::byte{0x01}, std::byte{0x00}, std::byte{0x01}, std::byte{0xFF},
        std::byte{0x01}, std::byte{0x01}, std::byte{0x00}, std::byte{0xFF},
        std::byte{0x02}, std::byte{0x01}, std::byte{0x01}, std::byte{0xFF}
    }));
    EXPECT_TRUE(top_a.value->storage[3] == std::byte{0xA5});
}

void test_identity_generators_do_not_wrap() {
    SessionIdGenerator sessions;
    const auto first_session = sessions.next();
    const auto second_session = sessions.next();
    EXPECT_TRUE(first_session);
    EXPECT_TRUE(second_session);
    EXPECT_EQ(*first_session.value, 1);
    EXPECT_EQ(*second_session.value, 2);

    SessionIdGenerator exhausted_session{std::numeric_limits<std::int64_t>::max()};
    EXPECT_ERROR(exhausted_session.next().error, CoreError::session_id_exhausted);

    FrameSequence sequence{*first_session.value};
    const auto first_frame = sequence.next();
    const auto second_frame = sequence.next();
    EXPECT_TRUE(first_frame);
    EXPECT_TRUE(second_frame);
    EXPECT_EQ(first_frame.value->session_id, *first_session.value);
    EXPECT_EQ(first_frame.value->sequence, 1);
    EXPECT_EQ(second_frame.value->sequence, 2);

    FrameSequence exhausted_sequence{*first_session.value, std::numeric_limits<std::int64_t>::max()};
    EXPECT_ERROR(exhausted_sequence.next().error, CoreError::sequence_exhausted);
}

void test_session_id_generator_has_single_owner() {
    EXPECT_TRUE(!std::is_copy_constructible_v<SessionIdGenerator>);
    EXPECT_TRUE(!std::is_copy_assignable_v<SessionIdGenerator>);
    EXPECT_TRUE(!std::is_move_constructible_v<SessionIdGenerator>);
    EXPECT_TRUE(!std::is_move_assignable_v<SessionIdGenerator>);
    EXPECT_TRUE(!std::is_copy_constructible_v<FrameSequence>);
    EXPECT_TRUE(!std::is_copy_assignable_v<FrameSequence>);
    EXPECT_TRUE(!std::is_move_constructible_v<FrameSequence>);
    EXPECT_TRUE(!std::is_move_assignable_v<FrameSequence>);
}

FramePacket make_packet(std::int64_t session_id, std::int64_t sequence, std::byte value) {
    RgbaFrame frame{1, 1, {
        value, value, value, std::byte{0xFF}
    }};
    return FramePacket{
        FrameIdentity{session_id, sequence},
        std::move(frame),
        MonotonicClock::time_point{}
    };
}

void test_mailbox_replaces_and_moves_latest() {
    LatestFrameMailbox mailbox;
    EXPECT_ERROR(mailbox.begin_session(1), CoreError::none);
    EXPECT_ERROR(mailbox.publish(make_packet(1, 1, std::byte{1})), CoreError::none);
    EXPECT_ERROR(mailbox.publish(make_packet(1, 2, std::byte{2})), CoreError::none);
    EXPECT_ERROR(mailbox.publish(make_packet(1, 3, std::byte{3})), CoreError::none);

    auto latest = mailbox.take_latest();
    EXPECT_TRUE(latest.has_value());
    EXPECT_EQ(latest->identity.sequence, 3);
    EXPECT_TRUE(latest->frame.pixels[0] == std::byte{3});
    EXPECT_TRUE(!mailbox.take_latest().has_value());
}

void test_mailbox_rejects_stale_session_and_sequence() {
    LatestFrameMailbox mailbox;
    EXPECT_ERROR(mailbox.begin_session(1), CoreError::none);
    EXPECT_ERROR(mailbox.begin_session(2), CoreError::session_active);
    EXPECT_ERROR(mailbox.publish(make_packet(1, 2, std::byte{2})), CoreError::none);
    EXPECT_ERROR(
        mailbox.publish(make_packet(1, 1, std::byte{1})),
        CoreError::out_of_order_sequence);
    EXPECT_ERROR(mailbox.stop(2), CoreError::stale_session);
    EXPECT_ERROR(mailbox.stop(1), CoreError::none);
    EXPECT_ERROR(mailbox.begin_session(2), CoreError::none);
    EXPECT_ERROR(mailbox.publish(make_packet(1, 3, std::byte{3})), CoreError::stale_session);
    EXPECT_ERROR(mailbox.publish(make_packet(2, 1, std::byte{4})), CoreError::none);
}

void test_mailbox_never_reuses_session_ids() {
    LatestFrameMailbox mailbox;
    EXPECT_ERROR(mailbox.begin_session(7), CoreError::none);
    EXPECT_ERROR(mailbox.stop(7), CoreError::none);
    EXPECT_ERROR(mailbox.begin_session(7), CoreError::stale_session);

    EXPECT_ERROR(mailbox.begin_session(9), CoreError::none);
    EXPECT_ERROR(mailbox.stop(9), CoreError::none);
    EXPECT_ERROR(mailbox.begin_session(8), CoreError::stale_session);
    EXPECT_ERROR(mailbox.begin_session(10), CoreError::none);
    EXPECT_ERROR(mailbox.stop(10), CoreError::none);
    EXPECT_ERROR(mailbox.begin_session(10), CoreError::stale_session);
}

void test_mailbox_rejected_start_preserves_state() {
    LatestFrameMailbox mailbox;
    EXPECT_ERROR(mailbox.begin_session(30), CoreError::none);
    EXPECT_ERROR(mailbox.publish(make_packet(30, 1, std::byte{0x30})), CoreError::none);
    EXPECT_ERROR(mailbox.begin_session(31), CoreError::session_active);

    auto latest = mailbox.take_latest();
    EXPECT_TRUE(latest.has_value());
    EXPECT_EQ(latest->identity.session_id, 30);
    EXPECT_EQ(latest->identity.sequence, 1);
    EXPECT_ERROR(mailbox.stop(30), CoreError::none);
    EXPECT_ERROR(mailbox.begin_session(31), CoreError::none);
    EXPECT_ERROR(mailbox.publish(make_packet(31, 1, std::byte{0x31})), CoreError::none);
    auto latest_after_restart = mailbox.take_latest();
    EXPECT_TRUE(latest_after_restart.has_value());
    EXPECT_EQ(latest_after_restart->identity.session_id, 31);
}

void test_mailbox_rejects_delayed_stopped_session_frame() {
    LatestFrameMailbox mailbox;
    EXPECT_ERROR(mailbox.begin_session(40), CoreError::none);
    EXPECT_ERROR(mailbox.publish(make_packet(40, 1, std::byte{0x40})), CoreError::none);
    EXPECT_ERROR(mailbox.stop(40), CoreError::none);
    EXPECT_ERROR(mailbox.begin_session(41), CoreError::none);
    EXPECT_ERROR(mailbox.publish(make_packet(41, 1, std::byte{0x41})), CoreError::none);

    EXPECT_ERROR(
        mailbox.publish(make_packet(40, 2, std::byte{0x42})),
        CoreError::stale_session);
    auto latest = mailbox.take_latest();
    EXPECT_TRUE(latest.has_value());
    EXPECT_EQ(latest->identity.session_id, 41);
    EXPECT_EQ(latest->identity.sequence, 1);
    EXPECT_TRUE(latest->frame.pixels[0] == std::byte{0x41});
}

void test_mailbox_session_id_exhaustion() {
    LatestFrameMailbox mailbox;
    const auto last_usable_id = std::numeric_limits<std::int64_t>::max() - 1;
    EXPECT_ERROR(mailbox.begin_session(last_usable_id), CoreError::none);
    EXPECT_ERROR(mailbox.stop(last_usable_id), CoreError::none);
    EXPECT_ERROR(
        mailbox.begin_session(std::numeric_limits<std::int64_t>::max()),
        CoreError::session_id_exhausted);
    EXPECT_ERROR(mailbox.begin_session(last_usable_id), CoreError::stale_session);
}

void test_mailbox_rejects_malformed_rgba() {
    LatestFrameMailbox mailbox;
    EXPECT_ERROR(mailbox.begin_session(1), CoreError::none);
    auto malformed = make_packet(1, 1, std::byte{0});
    malformed.frame.pixels.pop_back();
    EXPECT_ERROR(mailbox.publish(std::move(malformed)), CoreError::invalid_frame_data);
    auto translucent = make_packet(1, 1, std::byte{0});
    translucent.frame.pixels[3] = std::byte{0x00};
    EXPECT_ERROR(mailbox.publish(std::move(translucent)), CoreError::invalid_frame_data);
    EXPECT_TRUE(!mailbox.take_latest().has_value());
}

void test_mailbox_enforces_frame_storage_capacity() {
    LatestFrameMailbox mailbox;
    EXPECT_ERROR(mailbox.begin_session(50), CoreError::none);

    auto at_limit = make_packet(50, 1, std::byte{0x50});
    at_limit.frame.pixels.reserve(kMaxRgbaFrameBytes);
    EXPECT_EQ(at_limit.frame.pixels.capacity(), kMaxRgbaFrameBytes);
    EXPECT_ERROR(mailbox.publish(std::move(at_limit)), CoreError::none);

    auto oversized = make_packet(50, 2, std::byte{0x51});
    oversized.frame.pixels.reserve(kMaxRgbaFrameBytes + 1U);
    EXPECT_TRUE(oversized.frame.pixels.capacity() > kMaxRgbaFrameBytes);
    EXPECT_ERROR(
        mailbox.publish(std::move(oversized)),
        CoreError::output_frame_too_large);
    EXPECT_EQ(oversized.frame.pixels.size(), 4U);
    EXPECT_TRUE(oversized.frame.pixels.capacity() > kMaxRgbaFrameBytes);

    auto latest = mailbox.take_latest();
    EXPECT_TRUE(latest.has_value());
    EXPECT_EQ(latest->identity.sequence, 1);
    EXPECT_EQ(latest->frame.pixels.capacity(), kMaxRgbaFrameBytes);
    EXPECT_TRUE(latest->frame.pixels[0] == std::byte{0x50});
}

void test_mailbox_concurrent_producer_consumer() {
    constexpr std::int64_t session_id = 4;
    constexpr std::int64_t frame_count = 10000;
    LatestFrameMailbox mailbox;
    EXPECT_ERROR(mailbox.begin_session(session_id), CoreError::none);

    std::atomic<bool> producer_done{false};
    std::vector<std::int64_t> consumed_sequences;
    std::thread producer([&mailbox, &producer_done, session_id, frame_count]() {
        for (std::int64_t sequence = 1; sequence <= frame_count; ++sequence) {
            const auto result =
                mailbox.publish(make_packet(
                    session_id,
                    sequence,
                    static_cast<std::byte>(static_cast<unsigned char>(sequence & 0xFF))));
            if (result != CoreError::none) {
                producer_done.store(true, std::memory_order_release);
                return;
            }
        }
        producer_done.store(true, std::memory_order_release);
    });
    std::thread consumer([&mailbox, &producer_done, &consumed_sequences]() {
        while (!producer_done.load(std::memory_order_acquire)) {
            auto packet = mailbox.take_latest();
            if (packet.has_value()) {
                consumed_sequences.push_back(packet->identity.sequence);
            }
            std::this_thread::yield();
        }
        auto packet = mailbox.take_latest();
        if (packet.has_value()) {
            consumed_sequences.push_back(packet->identity.sequence);
        }
    });

    producer.join();
    consumer.join();
    EXPECT_TRUE(!consumed_sequences.empty());
    EXPECT_EQ(consumed_sequences.back(), frame_count);
    for (std::size_t index = 1; index < consumed_sequences.size(); ++index) {
        EXPECT_TRUE(consumed_sequences[index] > consumed_sequences[index - 1]);
    }
    EXPECT_TRUE(!mailbox.take_latest().has_value());
}

void test_freshness_known_period_threshold() {
    const auto start = MonotonicClock::time_point{};
    const auto period = std::chrono::duration_cast<MonotonicClock::duration>(
        std::chrono::seconds{1}) / 30;
    FreshnessTracker tracker{start, period};
    EXPECT_EQ(
        tracker.stale_threshold(),
        std::chrono::duration_cast<MonotonicClock::duration>(std::chrono::seconds{1}));
    EXPECT_TRUE(tracker.observe_frame(start));
    EXPECT_EQ(
        tracker.evaluate(start + std::chrono::milliseconds{999}).state,
        FreshnessState::fresh);
    EXPECT_EQ(
        tracker.evaluate(start + std::chrono::seconds{1}).state,
        FreshnessState::stale);
}

void test_freshness_unknown_period_and_no_first_frame() {
    const auto start = MonotonicClock::time_point{};
    FreshnessTracker waiting{start, std::nullopt};
    EXPECT_EQ(
        waiting.evaluate(start + std::chrono::milliseconds{1999}).state,
        FreshnessState::waiting);
    EXPECT_EQ(
        waiting.evaluate(start + std::chrono::seconds{2}).state,
        FreshnessState::no_frame_received);

    FreshnessTracker receiving{start, std::nullopt};
    EXPECT_TRUE(receiving.observe_frame(start));
    EXPECT_EQ(
        receiving.evaluate(start + std::chrono::milliseconds{1999}).state,
        FreshnessState::fresh);
    EXPECT_EQ(
        receiving.evaluate(start + std::chrono::seconds{2}).state,
        FreshnessState::stale);
}

void test_freshness_rejects_regressing_receipt_and_clock() {
    const auto start = MonotonicClock::time_point{};
    FreshnessTracker tracker{start, std::nullopt};
    EXPECT_TRUE(!tracker.observe_frame(start - std::chrono::milliseconds{1}));
    EXPECT_TRUE(tracker.observe_frame(start + std::chrono::milliseconds{10}));
    EXPECT_TRUE(!tracker.observe_frame(start + std::chrono::milliseconds{9}));
    EXPECT_EQ(
        tracker.evaluate(start + std::chrono::milliseconds{9}).state,
        FreshnessState::invalid_time);

    FreshnessTracker extreme{
        MonotonicClock::time_point::min(),
        std::nullopt
    };
    EXPECT_EQ(
        extreme.evaluate(MonotonicClock::time_point::max()).state,
        FreshnessState::invalid_time);
}

struct TestCase {
    const char* name;
    void (*run)();
};

} // namespace

int main() {
    const std::array tests{
        TestCase{"FrameLayout.Positive2x2", test_positive_orientation_golden},
        TestCase{"FrameLayout.Negative2x2", test_negative_orientation_golden},
        TestCase{"FrameLayout.ExactAndShortSpan", test_exact_and_truncated_input_spans},
        TestCase{"FrameLayout.InvalidDimensionsStrideOffset", test_invalid_dimensions_stride_and_offset},
        TestCase{"FrameLayout.NullAndAddressOverflow", test_null_and_overflowing_base_addresses},
        TestCase{"FrameLayout.NonzeroXAlpha", test_nonzero_x_is_opaque_alpha},
        TestCase{"FrameLayout.SizeAndDimensionBoundaries", test_frame_size_and_dimension_boundaries},
        TestCase{"FrameLayout.InputBufferLimit", test_input_buffer_limit},
        TestCase{"SyntheticSource.DeterministicOrientations", test_synthetic_source_is_deterministic_for_both_orientations},
        TestCase{"Identity.NoWrap", test_identity_generators_do_not_wrap},
        TestCase{"Identity.SessionGeneratorOwnership", test_session_id_generator_has_single_owner},
        TestCase{"Mailbox.LatestOnly", test_mailbox_replaces_and_moves_latest},
        TestCase{"Mailbox.SessionAndSequenceValidation", test_mailbox_rejects_stale_session_and_sequence},
        TestCase{"Mailbox.SessionIdsNeverReused", test_mailbox_never_reuses_session_ids},
        TestCase{"Mailbox.RejectedStartPreservesState", test_mailbox_rejected_start_preserves_state},
        TestCase{"Mailbox.DelayedStoppedSessionFrame", test_mailbox_rejects_delayed_stopped_session_frame},
        TestCase{"Mailbox.SessionIdExhaustion", test_mailbox_session_id_exhaustion},
        TestCase{"Mailbox.MalformedFrame", test_mailbox_rejects_malformed_rgba},
        TestCase{"Mailbox.FrameStorageCapacity", test_mailbox_enforces_frame_storage_capacity},
        TestCase{"Mailbox.ConcurrentProducerConsumer", test_mailbox_concurrent_producer_consumer},
        TestCase{"Freshness.KnownPeriodBoundary", test_freshness_known_period_threshold},
        TestCase{"Freshness.UnknownPeriodNoFirstFrame", test_freshness_unknown_period_and_no_first_frame},
        TestCase{"Freshness.MonotonicReceipt", test_freshness_rejects_regressing_receipt_and_clock}
    };

    std::size_t failures = 0;
    for (const auto& test : tests) {
        try {
            test.run();
            std::cout << "PASS " << test.name << '\n';
        } catch (const TestFailure& failure) {
            ++failures;
            std::cerr << "FAIL " << test.name << ": " << failure.what() << '\n';
        }
    }

    std::cout << (tests.size() - failures) << '/' << tests.size() << " tests passed\n";
    return failures == 0 ? 0 : 1;
}
