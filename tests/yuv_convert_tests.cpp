// Offline tests for YUV conversion. Expected values come from exact integer fractions built only
// from Kr, Kb, the range and geometric chroma positions, never from the production coefficients.

#include "webcam_interface/capture_mode.hpp"
#include "webcam_interface/yuv_convert.hpp"
#include "yuv_math.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <new>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <crtdbg.h>
#endif

namespace {
std::atomic<std::size_t> g_allocations{};
// Allocations of at least this many bytes fail. MSVC's Debug vector makes a small bookkeeping
// allocation inside noexcept constructors, so failing every size would only test that library.
std::atomic<std::size_t> g_fail_from_size{SIZE_MAX};
} // namespace

void* operator new(std::size_t size) {
    ++g_allocations;
    if (size >= g_fail_from_size) {
        throw std::bad_alloc{};
    }
    if (void* const memory = std::malloc(size == 0 ? 1 : size)) {
        return memory;
    }
    throw std::bad_alloc{};
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }

namespace {

using namespace webcam_interface;

void check(bool condition, const char* text, int line) {
    if (!condition) {
        throw std::runtime_error("line " + std::to_string(line) + ": " + text);
    }
}
#define CHECK(expression) check(static_cast<bool>(expression), #expression, __LINE__)
#define CHECK_ERROR(actual, expected) check((actual) == (expected), #actual " is " #expected, __LINE__)

constexpr std::array kMatrices{YuvMatrix::bt601, YuvMatrix::bt709};
constexpr std::array kRanges{YuvRange::limited, YuvRange::full};
constexpr std::array kSitings{ChromaSiting::cosited, ChromaSiting::centred};

using Bytes = std::vector<std::byte>;

Bytes hex(const char* text) {
    Bytes result;
    std::istringstream input(text);
    unsigned value{};
    while (input >> std::hex >> value) {
        result.push_back(static_cast<std::byte>(value));
    }
    return result;
}

ColorSpec spec(YuvMatrix matrix, YuvRange range, ChromaSiting horizontal = ChromaSiting::cosited,
               ChromaSiting vertical = ChromaSiting::centred) {
    ColorSpec result;
    result.matrix.value = matrix;
    result.range.value = range;
    result.horizontal_siting.value = horizontal;
    result.vertical_siting.value = vertical;
    return result;
}

Bytes convert(const YuvLayout& layout, const ColorSpec& color, ChromaMode mode) {
    const auto result = convert_yuv_to_rgba8(layout, color, mode);
    if (!result) {
        throw std::runtime_error("conversion failed: " + std::string(to_string(result.error)));
    }
    CHECK(validate_rgba_frame(*result.value) == CoreError::none);
    return result.value->pixels;
}

YuvLayout packed(YuvFormat format, const Bytes& data, int width, int height) {
    const auto result = make_packed_yuv_layout(format, data.data(), data.size(), width, height);
    CHECK_ERROR(result.error, YuvError::none);
    return result.value;
}

// ---- Independent oracle ----

std::int64_t floor_divide(std::int64_t n, std::int64_t d) {
    return n >= 0 ? n / d : -((-n + d - 1) / d);
}

struct Oracle {
    std::int64_t kr, kb, kg, luma_offset, luma_scale, chroma_scale;
    Oracle(YuvMatrix matrix, YuvRange range)
        : kr(matrix == YuvMatrix::bt601 ? 2990 : 2126),
          kb(matrix == YuvMatrix::bt601 ? 1140 : 722),
          kg(10000 - kr - kb),
          luma_offset(range == YuvRange::limited ? 16 : 0),
          luma_scale(range == YuvRange::limited ? 219 : 255),
          chroma_scale(range == YuvRange::limited ? 224 : 255) {}

    static int finish(std::int64_t numerator, std::int64_t denominator) {
        const auto value = floor_divide(2 * numerator + denominator, 2 * denominator);
        return static_cast<int>(std::clamp<std::int64_t>(value, 0, 255));
    }
    int primary(int y, int chroma, std::int64_t weight) const {
        const auto n = 255 * ((y - luma_offset) * chroma_scale * 10000 +
                              2 * (10000 - weight) * (chroma - 128) * luma_scale);
        return finish(n, luma_scale * chroma_scale * 10000);
    }
    int red(int y, int cr) const { return primary(y, cr, kr); }
    int blue(int y, int cb) const { return primary(y, cb, kb); }
    int green(int y, int cb, int cr) const {
        const auto n = 255 * ((y - luma_offset) * chroma_scale * 10000 * kg -
                              (2 * kr * (10000 - kr) * (cr - 128) +
                               2 * kb * (10000 - kb) * (cb - 128)) * luma_scale);
        return finish(n, luma_scale * chroma_scale * 10000 * kg);
    }
};

// Weighted average from geometric sample positions, measured in quarter chroma steps.
struct Weights {
    std::int64_t low, low_weight, high, high_weight;
};
Weights geometric(int position, int count, ChromaSiting siting) {
    const int quarters = 2 * position - (siting == ChromaSiting::centred ? 1 : 0);
    const auto low = floor_divide(quarters, 4);
    const auto fraction = quarters - 4 * low;
    const auto edge = [count](std::int64_t i) { return std::clamp<std::int64_t>(i, 0, count - 1); };
    return {edge(low), 4 - fraction, edge(low + 1), fraction};
}

// ---- Tests ----

void tc94_grey_levels() {
    for (const auto matrix : kMatrices) {
        for (const auto range : kRanges) {
            const auto k = yuv_math::coefficients(matrix, range);
            const std::array<std::array<int, 2>, 3> cases = range == YuvRange::limited
                ? std::array<std::array<int, 2>, 3>{{{16, 0}, {126, 128}, {235, 255}}}
                : std::array<std::array<int, 2>, 3>{{{0, 0}, {128, 128}, {255, 255}}};
            for (const auto& item : cases) {
                for (const auto channel : yuv_math::to_rgb(k, item[0], 128, 128)) {
                    CHECK(channel == item[1]);
                }
            }
            for (int y = 0; range == YuvRange::full && y < 256; ++y) {
                CHECK(yuv_math::to_rgb(k, y, 128, 128)[1] == y);
            }
        }
    }
}

void tc95_exhaustive_matrix() {
    // R/G/B values that differ by one from exact, recorded by a separate program during design.
    constexpr std::array<std::array<std::int64_t, 3>, 4> recorded{{
        {192, 67965, 169}, {0, 21999, 34}, {192, 70273, 160}, {0, 49654, 0}}};
    std::size_t pair{};
    for (const auto matrix : kMatrices) {
        for (const auto range : kRanges) {
            const Oracle oracle(matrix, range);
            const auto k = yuv_math::coefficients(matrix, range);
            int worst{};
            std::array<std::int64_t, 3> mismatches{};
            for (int y = 0; y < 256; ++y) {
                for (int c = 0; c < 256; ++c) {
                    const int red = std::abs(yuv_math::to_rgb(k, y, 128, c)[0] - oracle.red(y, c));
                    const int blue = std::abs(yuv_math::to_rgb(k, y, c, 128)[2] - oracle.blue(y, c));
                    worst = std::max({worst, red, blue});
                    mismatches[0] += red != 0;
                    mismatches[2] += blue != 0;
                    for (int cr = 0; cr < 256; ++cr) {
                        const int green = std::abs(
                            yuv_math::to_rgb(k, y, c, cr)[1] - oracle.green(y, c, cr));
                        worst = std::max(worst, green);
                        mismatches[1] += green != 0;
                    }
                }
            }
            std::cout << "  matrix " << static_cast<int>(matrix) << " range "
                      << static_cast<int>(range) << ": worst " << worst << ", R/G/B mismatches "
                      << mismatches[0] << '/' << mismatches[1] << '/' << mismatches[2] << '\n';
            CHECK(worst <= 1);
            CHECK(mismatches == recorded.at(pair++));
        }
    }
}

const char* const kYuy2 = "51 5A 91 F0 29 F0 6E 6E";

Bytes nv12_vector() {
    Bytes data;
    for (const int luma : {100, 110, 120, 130}) {
        data.insert(data.end(), 4, static_cast<std::byte>(luma));
    }
    for (const int c : {100, 160, 140, 120, 180, 80, 60, 200}) {
        data.push_back(static_cast<std::byte>(c));
    }
    return data;
}

void tc96_yuy2_vectors() {
    const auto data = hex(kYuy2);
    const auto layout = packed(YuvFormat::yuy2, data, 4, 1);
    const auto limited = spec(YuvMatrix::bt601, YuvRange::limited);
    CHECK(convert(layout, limited, ChromaMode::replicate) ==
          hex("FE 00 00 FF FF 4A 4A FF 00 00 FF FF 51 50 FF FF"));
    CHECK(convert(layout, limited, ChromaMode::linear) ==
          hex("FE 00 00 FF E1 62 E1 FF 00 00 FF FF 51 50 FF FF"));
    CHECK(convert(layout, spec(YuvMatrix::bt601, YuvRange::full, ChromaSiting::centred),
                  ChromaMode::linear) == hex("EE 0E 0E FF FF 58 91 FF 3E 04 AE FF 55 54 FF FF"));
}

void tc97_nv12_vectors() {
    const auto data = nv12_vector();
    const auto layout = packed(YuvFormat::nv12, data, 4, 4);
    const auto limited = spec(YuvMatrix::bt709, YuvRange::limited);
    CHECK(convert(layout, limited, ChromaMode::replicate) == hex(
        "9B 57 27 FF 9B 57 27 FF 53 64 7B FF 53 64 7B FF "
        "A7 62 32 FF A7 62 32 FF 5F 6F 87 FF 5F 6F 87 FF "
        "23 88 E7 FF 23 88 E7 FF FA 61 00 FF FA 61 00 FF "
        "2F 93 F3 FF 2F 93 F3 FF FF 6D 00 FF FF 6D 00 FF"));
    CHECK(convert(layout, limited, ChromaMode::linear) == hex(
        "9B 57 27 FF 77 5D 51 FF 53 64 7B FF 53 64 7B FF "
        "83 69 5D FF 83 69 5D FF 83 69 5D FF 83 69 5D FF "
        "47 81 BD FF 8F 74 68 FF D6 68 14 FF D6 68 14 FF "
        "2F 93 F3 FF 9A 80 74 FF FF 6D 00 FF FF 6D 00 FF"));
    CHECK(convert(layout, spec(YuvMatrix::bt601, YuvRange::full, ChromaSiting::centred),
                  ChromaMode::linear) == hex(
        "91 57 32 FF 83 5A 44 FF 67 62 68 FF 59 66 79 FF "
        "7F 68 60 FF 7F 68 60 FF 7F 68 60 FF 7F 68 60 FF "
        "51 81 B1 FF 6D 7A 8D FF A5 6B 46 FF C1 63 23 FF "
        "3F 92 DE FF 69 87 A9 FF BD 71 3F FF E7 66 0A FF"));
}

void tc98_swapped_order_is_detected() {
    const auto color = spec(YuvMatrix::bt601, YuvRange::limited);
    const auto original = hex(kYuy2);
    const auto expected = convert(packed(YuvFormat::yuy2, original, 4, 1), color, ChromaMode::replicate);
    auto chroma = original;
    std::swap(chroma[1], chroma[3]);
    std::swap(chroma[5], chroma[7]);
    CHECK(convert(packed(YuvFormat::yuy2, chroma, 4, 1), color, ChromaMode::replicate) != expected);
    auto uyvy = original;
    for (std::size_t i = 0; i < uyvy.size(); i += 2) {
        std::swap(uyvy[i], uyvy[i + 1]);
    }
    CHECK(convert(packed(YuvFormat::yuy2, uyvy, 4, 1), color, ChromaMode::replicate) != expected);
    const auto nv12 = nv12_vector();
    auto nv21 = nv12;
    for (std::size_t i = 16; i < nv21.size(); i += 2) {
        std::swap(nv21[i], nv21[i + 1]);
    }
    CHECK(convert(packed(YuvFormat::nv12, nv12, 4, 4), color, ChromaMode::replicate) !=
          convert(packed(YuvFormat::nv12, nv21, 4, 4), color, ChromaMode::replicate));
}

// Copies packed rows into a larger surface filled with a marker value.
Bytes pad_rows(const Bytes& source, std::size_t offset, std::size_t row, std::size_t rows,
               std::size_t pitch, std::byte marker) {
    Bytes result(pitch * rows, marker);
    for (std::size_t y = 0; y < rows; ++y) {
        std::copy_n(source.begin() + static_cast<std::ptrdiff_t>(offset + y * row), row,
                    result.begin() + static_cast<std::ptrdiff_t>(y * pitch));
    }
    return result;
}

void tc99_padding_is_ignored() {
    const auto tight = nv12_vector();
    const auto color = spec(YuvMatrix::bt709, YuvRange::limited, ChromaSiting::centred);
    for (const auto mode : {ChromaMode::replicate, ChromaMode::linear}) {
        const auto expected = convert(packed(YuvFormat::nv12, tight, 4, 4), color, mode);
        for (const auto marker : {std::byte{0x00}, std::byte{0xFF}}) {
            const auto luma = pad_rows(tight, 0, 4, 4, 7, marker);
            const auto chroma = pad_rows(tight, 16, 4, 2, 9, marker);
            const YuvLayout layout{YuvFormat::nv12, 4, 4, {luma.data(), luma.size(), 0, 7},
                                   {chroma.data(), chroma.size(), 0, 9}, 0};
            CHECK(convert(layout, color, mode) == expected);
        }
    }
    auto rows = hex(kYuy2);
    const auto second = hex("10 80 EB 80 7E 20 30 E0");
    rows.insert(rows.end(), second.begin(), second.end());
    const auto wide = pad_rows(rows, 0, 8, 2, 13, std::byte{0xEE});
    const YuvLayout layout{YuvFormat::yuy2, 4, 2, {wide.data(), wide.size(), 0, 13}, {}, 0};
    CHECK(convert(layout, color, ChromaMode::linear) ==
          convert(packed(YuvFormat::yuy2, rows, 4, 2), color, ChromaMode::linear));
}

void expect_rejected(const YuvLayout& layout, YuvError expected, int line) {
    const auto color = spec(YuvMatrix::bt601, YuvRange::limited);
    const auto before = g_allocations.load();
    const auto result = convert_yuv_to_rgba8(layout, color, ChromaMode::replicate);
    const auto after = g_allocations.load();
    if (result || result.error != expected || before != after) {
        throw std::runtime_error("line " + std::to_string(line) + ": got " +
            std::string(to_string(result.error)) + ", expected " + std::string(to_string(expected)));
    }
}
#define EXPECT_REJECTED(layout, error) expect_rejected((layout), (error), __LINE__)

void tc100_invalid_layouts() {
    const Bytes data(64);
    const auto* const p = data.data();
    // Smallest valid spans: the last row needs no padding.
    const YuvLayout yuy2{YuvFormat::yuy2, 4, 2, {p, 18, 0, 10}, {}, 0};
    const YuvLayout nv12{YuvFormat::nv12, 4, 4, {p, 22, 0, 6}, {p + 32, 10, 0, 6}, 0};
    CHECK_ERROR(validate_yuv_layout(yuy2), YuvError::none);
    CHECK_ERROR(validate_yuv_layout(nv12), YuvError::none);
    const auto reject = [](YuvLayout layout, auto change, YuvError error) {
        change(layout);
        expect_rejected(layout, error, __LINE__);
    };
    using L = YuvLayout&;
    constexpr auto int64_max = std::numeric_limits<std::int64_t>::max();
    constexpr auto int64_min = std::numeric_limits<std::int64_t>::min();
    reject(yuy2, [](L l) { l.luma_or_packed.accessible_length = 17; }, YuvError::row_out_of_bounds);
    reject(yuy2, [](L l) { l.luma_or_packed.first_row_offset = 1; }, YuvError::row_out_of_bounds);
    reject(nv12, [](L l) { l.luma_or_packed.accessible_length = 21; }, YuvError::row_out_of_bounds);
    reject(nv12, [](L l) { l.chroma.accessible_length = 9; }, YuvError::row_out_of_bounds);
    reject(yuy2, [](L l) { l.width = 3; }, YuvError::odd_dimensions);
    reject(nv12, [](L l) { l.width = 3; }, YuvError::odd_dimensions);
    reject(nv12, [](L l) { l.height = 3; }, YuvError::odd_dimensions);
    reject(yuy2, [](L l) { l.width = 0; }, YuvError::invalid_dimensions);
    reject(yuy2, [](L l) { l.height = -2; }, YuvError::invalid_dimensions);
    reject(yuy2, [](L l) { l.width = kMaxDimension + 2; }, YuvError::dimension_limit_exceeded);
    reject(yuy2, [](L l) { l.width = 16384; l.height = 1026; }, YuvError::output_frame_too_large);
    reject(yuy2, [](L l) { l.luma_or_packed.pitch = 7; }, YuvError::pitch_too_small);
    reject(nv12, [](L l) { l.chroma.pitch = 3; }, YuvError::pitch_too_small);
    reject(yuy2, [](L l) { l.luma_or_packed.pitch = 0; }, YuvError::pitch_not_positive);
    reject(nv12, [](L l) { l.chroma.pitch = -6; }, YuvError::pitch_not_positive);
    reject(yuy2, [](L l) { l.luma_or_packed.pitch = int64_min; }, YuvError::pitch_not_positive);
    reject(nv12, [](L l) { l.luma_or_packed.pitch = int64_max; }, YuvError::arithmetic_overflow);
    reject(yuy2, [](L l) { l.luma_or_packed.first_row_offset = std::numeric_limits<std::size_t>::max(); },
           YuvError::arithmetic_overflow);
    reject(yuy2, [](L l) { l.luma_or_packed.accessible_base = nullptr; }, YuvError::null_buffer);
    reject(nv12, [](L l) { l.chroma.accessible_base = nullptr; }, YuvError::null_buffer);
    reject(yuy2, [](L l) { l.format = static_cast<YuvFormat>(9); }, YuvError::invalid_format);
    reject(yuy2, [](L l) {
        l.luma_or_packed.accessible_base =
            reinterpret_cast<const std::byte*>(std::numeric_limits<std::uintptr_t>::max() - 4U);
    }, YuvError::address_range_overflow);

    // The largest allowed output passes validation; nothing is read here.
    const YuvLayout largest{YuvFormat::yuy2, 16384, 1024, {p, 32U * 1024U * 1024U, 0, 32768}, {}, 0};
    CHECK_ERROR(validate_yuv_layout(largest), YuvError::none);

    g_fail_from_size = 32; // The 4x2 RGBA output
    const auto failed = convert_yuv_to_rgba8(
        yuy2, spec(YuvMatrix::bt601, YuvRange::limited), ChromaMode::replicate);
    g_fail_from_size = SIZE_MAX;
    CHECK(!failed);
    CHECK_ERROR(failed.error, YuvError::allocation_failed);
}

void tc101_nv12_position_needs_geometry() {
    // W=2, H=2, pitch 8. One luma padding row puts chroma at 24, not at pitch * height = 16.
    Bytes surface(26, std::byte{0xEE});
    const auto tight = hex("64 64 64 64 64 A0");
    std::copy_n(tight.begin(), 2, surface.begin());
    std::copy_n(tight.begin() + 2, 2, surface.begin() + 8);
    std::copy_n(tight.begin() + 4, 2, surface.begin() + 24);
    const auto color = spec(YuvMatrix::bt601, YuvRange::limited);
    const auto expected = convert(packed(YuvFormat::nv12, tight, 2, 2), color, ChromaMode::replicate);

    YuvLayout known{YuvFormat::nv12, 2, 2, {surface.data(), 26, 0, 8}, {surface.data(), 26, 24, 8}, 0};
    CHECK(convert(known, color, ChromaMode::replicate) == expected);
    known.chroma.first_row_offset = 16; // The old inferred position reads the padding.
    CHECK(convert(known, color, ChromaMode::replicate) != expected);

    // The length-based route refuses every length except the exact packed size.
    for (std::size_t length = 0; length <= 40; ++length) {
        const Bytes data(41);
        const auto result = make_packed_yuv_layout(YuvFormat::nv12, data.data(), length, 2, 2);
        CHECK_ERROR(result.error, length == 6 ? YuvError::none : YuvError::packed_length_mismatch);
    }
}

// Memory whose readable part touches an inaccessible page at one end.
class GuardedBuffer {
public:
    GuardedBuffer(std::size_t size, bool guard_after) {
#ifdef _WIN32
        constexpr std::size_t page = 4096;
        const std::size_t used = (size + page - 1) / page * page;
        block_ = static_cast<std::byte*>(
            VirtualAlloc(nullptr, used + 2 * page, MEM_RESERVE, PAGE_NOACCESS));
        CHECK(block_ != nullptr);
        CHECK(VirtualAlloc(block_ + page, used, MEM_COMMIT, PAGE_READWRITE) != nullptr);
        data_ = block_ + page + (guard_after ? used - size : 0);
#else
        static_cast<void>(guard_after);
        storage_.resize(size);
        data_ = storage_.data();
#endif
    }
    GuardedBuffer(const GuardedBuffer&) = delete;
    GuardedBuffer& operator=(const GuardedBuffer&) = delete;
    ~GuardedBuffer() {
#ifdef _WIN32
        VirtualFree(block_, 0, MEM_RELEASE);
#endif
    }
    std::byte* data() const { return data_; }

private:
#ifdef _WIN32
    std::byte* block_{};
#else
    Bytes storage_;
#endif
    std::byte* data_{};
};

// Full-frame comparison against the oracle for every siting, mode and size.
void tc102_guarded_edges_and_oracle() {
    std::mt19937 random(12345);
    for (int width = 2; width <= 66; width += 2) {
        for (const int height : {1, 2, 4, 6}) {
            for (const auto format : {YuvFormat::yuy2, YuvFormat::nv12}) {
                const bool nv12 = format == YuvFormat::nv12;
                if (nv12 && height % 2 != 0) {
                    continue;
                }
                const auto size = static_cast<std::size_t>(width * height * (nv12 ? 3 : 4) / 2);
                for (const bool guard_after : {false, true}) {
                    const GuardedBuffer memory(size, guard_after);
                    std::generate_n(memory.data(), size,
                                    [&] { return static_cast<std::byte>(random() & 0xFFU); });
                    const auto made =
                        make_packed_yuv_layout(format, memory.data(), size, width, height);
                    CHECK(made);
                    const auto sample = [&](int plane, std::int64_t row, std::int64_t column) {
                        const auto offset = nv12
                            ? (plane == 0 ? row * width + column
                                          : width * height + row * width + 2 * column + plane - 1)
                            : row * width * 2 + (plane == 0 ? 2 * column : 4 * column + 2 * plane - 1);
                        return std::to_integer<int>(memory.data()[offset]);
                    };
                    for (int variant = 0; variant < 3; ++variant) {
                        const bool linear = variant != 0;
                        const auto siting = kSitings[variant == 2 ? 1U : 0U];
                        const auto matrix = kMatrices[random() % 2U];
                        const auto range = kRanges[random() % 2U];
                        const auto pixels = convert(made.value, spec(matrix, range, siting),
                            linear ? ChromaMode::linear : ChromaMode::replicate);
                        const Oracle oracle(matrix, range);
                        for (int y = 0; y < height; ++y) {
                            for (int x = 0; x < width; ++x) {
                                Weights h{x / 2, 4, x / 2, 0};
                                Weights v{nv12 ? y / 2 : y, 4, nv12 ? y / 2 : y, 0};
                                if (linear) {
                                    h = geometric(x, width / 2, siting);
                                    if (nv12) {
                                        v = geometric(y, height / 2, ChromaSiting::centred);
                                    }
                                }
                                std::array<int, 3> c{};
                                for (int plane = 1; plane <= 2; ++plane) {
                                    const auto total =
                                        v.low_weight * (h.low_weight * sample(plane, v.low, h.low) +
                                                        h.high_weight * sample(plane, v.low, h.high)) +
                                        v.high_weight * (h.low_weight * sample(plane, v.high, h.low) +
                                                         h.high_weight * sample(plane, v.high, h.high));
                                    c[static_cast<std::size_t>(plane)] =
                                        static_cast<int>(floor_divide(total + 8, 16));
                                }
                                const int luma = sample(0, y, x);
                                const std::array<int, 3> expected{
                                    oracle.red(luma, c[2]), oracle.green(luma, c[1], c[2]),
                                    oracle.blue(luma, c[1])};
                                for (std::size_t channel = 0; channel < 3; ++channel) {
                                    const auto actual = std::to_integer<int>(pixels[
                                        static_cast<std::size_t>(y * width + x) * 4U + channel]);
                                    CHECK(std::abs(actual - expected[channel]) <= 1);
                                }
                            }
                        }
                    }
                }
            }
        }
    }
}

template <typename T>
bool is(const ColorValue<T>& actual, T value, ValueOrigin origin) {
    return actual.value == value && actual.origin == origin;
}

void tc103_metadata_policy() {
    using enum ValueOrigin;
    for (const auto format : {YuvFormat::yuy2, YuvFormat::nv12}) {
        ColorMetadata camera;
        camera.format = format;
        auto result = resolve_color_spec(camera);
        CHECK(result);
        CHECK(is(result.value.matrix, YuvMatrix::bt601, assumed));
        CHECK(is(result.value.range, YuvRange::limited, assumed));
        CHECK(is(result.value.horizontal_siting, ChromaSiting::cosited, assumed));
        CHECK(result.value.source == YuvSource::camera);

        ColorMetadata mjpeg = camera;
        mjpeg.source = YuvSource::mjpeg_decoder;
        result = resolve_color_spec(mjpeg);
        CHECK(is(result.value.matrix, YuvMatrix::bt601, assumed));
        CHECK(is(result.value.range, YuvRange::full, assumed));
        CHECK(is(result.value.horizontal_siting, ChromaSiting::centred, assumed));
        CHECK(result.value.source == YuvSource::mjpeg_decoder);

        ColorMetadata declared = camera;
        declared.matrix = DeclaredMatrix::bt709;
        declared.range = DeclaredRange::full;
        result = resolve_color_spec(declared);
        CHECK(is(result.value.matrix, YuvMatrix::bt709, ValueOrigin::declared));
        CHECK(is(result.value.range, YuvRange::full, ValueOrigin::declared));
        declared.matrix = DeclaredMatrix::bt601;
        declared.range = DeclaredRange::limited;
        result = resolve_color_spec(declared, {MatrixOverride::bt709, RangeOverride::full, {}, {}});
        CHECK(is(result.value.matrix, YuvMatrix::bt709, user_override));
        CHECK(is(result.value.range, YuvRange::full, user_override));
        result = resolve_color_spec(declared);
        CHECK(is(result.value.matrix, YuvMatrix::bt601, ValueOrigin::declared));
        CHECK(is(result.value.range, YuvRange::limited, ValueOrigin::declared));

        ColorMetadata bad = camera;
        bad.matrix = DeclaredMatrix::unsupported;
        CHECK_ERROR(resolve_color_spec(bad).error, YuvError::unsupported_matrix);
        CHECK_ERROR(resolve_color_spec(bad, {MatrixOverride::bt601, {}, {}, {}}).error,
                    YuvError::unsupported_matrix);
        bad = camera;
        bad.range = DeclaredRange::unsupported;
        CHECK_ERROR(resolve_color_spec(bad).error, YuvError::unsupported_range);
        bad = camera;
        bad.horizontal_siting = DeclaredSiting::unsupported;
        CHECK_ERROR(resolve_color_spec(bad).error, YuvError::unsupported_siting);
    }
}

void tc112_interpolation_alone() {
    for (const auto siting : kSitings) {
        for (const int count : {1, 2, 3, 8}) {
            for (int position = 0; position < count * 2; ++position) {
                const auto actual = yuv_math::axis_sample(position, count, siting);
                const auto expected = geometric(position, count, siting);
                // Compare the total weight each chroma sample receives.
                for (int i = 0; i < count; ++i) {
                    const auto a = (actual.near_index == i ? 4 - actual.far_weight : 0) +
                                   (actual.far_index == i ? actual.far_weight : 0);
                    const auto e = (expected.low == i ? expected.low_weight : 0) +
                                   (expected.high == i ? expected.high_weight : 0);
                    CHECK(a == e);
                }
            }
        }
    }
    constexpr std::array values{0, 1, 2, 3, 7, 127, 128, 254, 255};
    for (const int h : {0, 1, 2}) {
        for (const int v : {0, 1}) {
            for (const int a : values) for (const int b : values)
                for (const int c : values) for (const int d : values) {
                    const int total = (4 - v) * ((4 - h) * a + h * b) + v * ((4 - h) * c + h * d);
                    const int result = yuv_math::interpolate(a, b, c, d, h, v);
                    // Nearest with ties upward: -8 < 16 * result - total <= 8.
                    const int error = 16 * result - total;
                    CHECK(error > -8 && error <= 8);
                }
        }
    }
}

void tc113_independent_siting() {
    using enum ValueOrigin;
    ColorMetadata metadata;
    metadata.format = YuvFormat::nv12;
    metadata.horizontal_siting = DeclaredSiting::centred;
    auto result = resolve_color_spec(metadata);
    CHECK(is(result.value.horizontal_siting, ChromaSiting::centred, declared));
    CHECK(is(result.value.vertical_siting, ChromaSiting::centred, assumed));

    metadata.horizontal_siting = DeclaredSiting::absent;
    metadata.vertical_siting = DeclaredSiting::cosited;
    result = resolve_color_spec(metadata);
    CHECK(is(result.value.horizontal_siting, ChromaSiting::cosited, assumed));
    CHECK(is(result.value.vertical_siting, ChromaSiting::cosited, declared));

    const auto data = nv12_vector();
    const auto layout = packed(YuvFormat::nv12, data, 4, 4);
    CHECK_ERROR(convert_yuv_to_rgba8(layout, result.value, ChromaMode::linear).error,
                YuvError::unsupported_siting);
    CHECK(convert_yuv_to_rgba8(layout, result.value, ChromaMode::replicate));

    result = resolve_color_spec(metadata, {{}, {}, {}, SitingOverride::centred});
    CHECK(is(result.value.horizontal_siting, ChromaSiting::cosited, assumed));
    CHECK(is(result.value.vertical_siting, ChromaSiting::centred, user_override));
    CHECK(convert_yuv_to_rgba8(layout, result.value, ChromaMode::linear));
    result = resolve_color_spec(metadata, {{}, {}, SitingOverride::centred, {}});
    CHECK(is(result.value.horizontal_siting, ChromaSiting::centred, user_override));
    CHECK(is(result.value.vertical_siting, ChromaSiting::cosited, declared));

    metadata.vertical_siting = DeclaredSiting::unsupported;
    CHECK_ERROR(resolve_color_spec(metadata).error, YuvError::unsupported_siting);
    metadata.format = YuvFormat::yuy2;
    result = resolve_color_spec(metadata);
    CHECK(result);
    CHECK(result.value.vertical_siting.value == ChromaSiting::not_applicable);
}

void tc114_total_input_limit() {
    // Validation only: these lengths are declared, never read.
    const Bytes data(64);
    const auto* const p = data.data();
    constexpr std::size_t limit = kMaxAccessibleInputBytes;
    constexpr std::size_t half = limit / 2U;
    YuvLayout layout{YuvFormat::nv12, 4, 4, {p, half, 0, 4}, {p + 32, half, 0, 4}, 0};
    CHECK_ERROR(validate_yuv_layout(layout), YuvError::none);
    ++layout.chroma.accessible_length;
    EXPECT_REJECTED(layout, YuvError::input_too_large);
    layout.chroma.accessible_length = half - 100U;
    layout.other_input_bytes = 100U;
    CHECK_ERROR(validate_yuv_layout(layout), YuvError::none);
    ++layout.other_input_bytes;
    EXPECT_REJECTED(layout, YuvError::input_too_large);
    layout.other_input_bytes = std::numeric_limits<std::size_t>::max();
    EXPECT_REJECTED(layout, YuvError::input_too_large);
    layout.other_input_bytes = 0;
    layout.chroma.accessible_length = std::numeric_limits<std::size_t>::max();
    EXPECT_REJECTED(layout, YuvError::input_too_large);
    // One allocation holding both planes counts once.
    layout.luma_or_packed = {p, limit, 0, 4};
    layout.chroma = {p, limit, 16, 4};
    CHECK_ERROR(validate_yuv_layout(layout), YuvError::none);
    layout.other_input_bytes = 1;
    EXPECT_REJECTED(layout, YuvError::input_too_large);
}

void tc115_plane_overlap() {
    const Bytes data(64);
    const auto* const p = data.data();
    // Luma rows of 4 bytes at pitch 6 use bytes 16 to 37.
    const auto with_chroma = [p](std::size_t offset, std::int64_t pitch) {
        return YuvLayout{YuvFormat::nv12, 4, 4, {p, 64, 16, 6}, {p, 64, offset, pitch}, 0};
    };
    CHECK_ERROR(validate_yuv_layout(with_chroma(50, 6)), YuvError::none);
    CHECK_ERROR(validate_yuv_layout(with_chroma(38, 6)), YuvError::none);  // Touching after
    CHECK_ERROR(validate_yuv_layout(with_chroma(8, 4)), YuvError::none);   // Touching before
    EXPECT_REJECTED(with_chroma(37, 6), YuvError::planes_overlap);
    EXPECT_REJECTED(with_chroma(9, 4), YuvError::planes_overlap);
    // Chroma rows of 2 bytes sit wholly inside luma row padding.
    const YuvLayout padding{YuvFormat::nv12, 2, 4, {p, 64, 0, 8}, {p, 64, 4, 8}, 0};
    EXPECT_REJECTED(padding, YuvError::planes_overlap);
    // Same memory described through different base pointers.
    const YuvLayout bases{YuvFormat::nv12, 4, 4, {p, 32, 0, 4}, {p + 15, 32, 0, 4}, 0};
    EXPECT_REJECTED(bases, YuvError::planes_overlap);
}

void tc104_mode_order() {
    using enum CameraFormat;
    constexpr std::uint32_t top = std::numeric_limits<std::uint32_t>::max();
    // Listed in the expected order; the native index is the expected position.
    std::vector<CaptureMode> expected{
        {640, 480, 60, 2, yuy2, 0}, {640, 480, 30, 1, yuy2, 1}, {640, 480, 30000, 1001, yuy2, 2},
        {640, 480, 30, 1, mjpeg, 3}, {640, 480, 25, 1, nv12, 4}, {640, 480, 60, 1, yuy2, 5},
        {640, 480, 15, 1, yuy2, 6}, {640, 480, 120, 1, rgb32, 7}, {640, 480, top, 1, rgb32, 8},
        {640, 480, 0, 1, rgb32, 9}, {640, 480, 30, 0, rgb32, 10}, {800, 600, 30, 1, yuy2, 11},
        {1024, 576, 30, 1, yuy2, 12}, {1280, 960, 30, 1, yuy2, 13}, {1920, 640, 30, 1, yuy2, 14},
        {640, 360, 30, 1, yuy2, 15}, {320, 240, 1, top, yuy2, 16}};
    std::mt19937 random(7);
    for (int round = 0; round < 500; ++round) {
        auto modes = expected;
        std::shuffle(modes.begin(), modes.end(), random);
        std::sort(modes.begin(), modes.end(), capture_mode_before);
        for (std::size_t i = 0; i < modes.size(); ++i) {
            CHECK(modes[i].native_index == i);
        }
    }
    for (const auto& mode : expected) {
        CHECK(!capture_mode_before(mode, mode));
    }
    CHECK(rate_group(expected[7]) == RateGroup::very_high);
    CHECK(rate_group(expected[9]) == RateGroup::unknown);
    CHECK(*rounded_rate(expected[2]) == 30U);
}

void tc107_scan_classes() {
    using enum TypeScan;
    CHECK(classify_scan(TypeScan::progressive, std::nullopt) == ScanType::progressive);
    CHECK(classify_scan(TypeScan::progressive, true) == ScanType::interlaced);
    CHECK(classify_scan(unknown, false) == ScanType::progressive);
    CHECK(classify_scan(unknown, true) == ScanType::interlaced);
    CHECK(classify_scan(unknown, std::nullopt) == ScanType::ambiguous);
    CHECK(classify_scan(TypeScan::interlaced, false) == ScanType::interlaced);
}

struct TestCase {
    const char* name;
    void (*run)();
};

} // namespace

int main(int argc, char** argv) {
#ifdef _MSC_VER
    // A crash must fail the test at once instead of waiting behind a dialog box.
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_DEBUG);
    _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_DEBUG);
#endif
    const std::array tests{
        TestCase{"YUV.TC94.GreyLevels", tc94_grey_levels},
        TestCase{"YUV.TC95.ExhaustiveMatrix", tc95_exhaustive_matrix},
        TestCase{"YUV.TC96.Yuy2Vectors", tc96_yuy2_vectors},
        TestCase{"YUV.TC97.Nv12Vectors", tc97_nv12_vectors},
        TestCase{"YUV.TC98.SwappedOrder", tc98_swapped_order_is_detected},
        TestCase{"YUV.TC99.Padding", tc99_padding_is_ignored},
        TestCase{"YUV.TC100.InvalidLayouts", tc100_invalid_layouts},
        TestCase{"YUV.TC101.Nv12Geometry", tc101_nv12_position_needs_geometry},
        TestCase{"YUV.TC102.GuardedEdges", tc102_guarded_edges_and_oracle},
        TestCase{"YUV.TC103.MetadataPolicy", tc103_metadata_policy},
        TestCase{"YUV.TC112.Interpolation", tc112_interpolation_alone},
        TestCase{"YUV.TC113.IndependentSiting", tc113_independent_siting},
        TestCase{"YUV.TC114.TotalInputLimit", tc114_total_input_limit},
        TestCase{"YUV.TC115.PlaneOverlap", tc115_plane_overlap},
        TestCase{"YUV.TC104.ModeOrder", tc104_mode_order},
        TestCase{"YUV.TC107.ScanClasses", tc107_scan_classes}
    };
    if (argc >= 2 && std::string_view{argv[1]} == "--check-registered") {
        bool matches = static_cast<std::size_t>(argc - 2) == tests.size();
        for (const auto& test : tests) {
            matches = matches && std::any_of(argv + 2, argv + argc, [&test](const char* name) {
                return std::string_view{name} == test.name;
            });
        }
        return matches ? EXIT_SUCCESS : EXIT_FAILURE;
    }
    std::size_t executed{};
    std::size_t passed{};
    for (const auto& test : tests) {
        if (argc >= 2 && std::string_view{argv[1]} != test.name) {
            continue;
        }
        ++executed;
        std::cout << "[RUN ] " << test.name << std::endl;
        try {
            test.run();
            ++passed;
            std::cout << "[PASS] " << test.name << '\n';
        } catch (const std::exception& exception) {
            std::cout << "[FAIL] " << test.name << ": " << exception.what() << '\n';
        }
    }
    std::cout << passed << '/' << executed << " test groups passed.\n";
    return executed != 0 && passed == executed ? EXIT_SUCCESS : EXIT_FAILURE;
}
