// TC-110: the complete backend with the real Source Reader and the real Windows MJPEG decoder.
// The only replaced call is the one that would open a camera: it opens a generated AVI instead.

#include "media_foundation_api.hpp"
#include "backend_test_support.hpp"

#include <mfapi.h>
#include <mferror.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

using namespace backend_test;
using Microsoft::WRL::ComPtr;
using Bytes = std::vector<std::uint8_t>;

constexpr int kFrames = 60;

void put32(Bytes& out, std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
        out.push_back(static_cast<std::uint8_t>(value >> shift));
    }
}
void put16(Bytes& out, std::uint16_t value) {
    out.push_back(static_cast<std::uint8_t>(value));
    out.push_back(static_cast<std::uint8_t>(value >> 8));
}
void put_text(Bytes& out, const char* text) { out.insert(out.end(), text, text + 4); }
void append(Bytes& out, const Bytes& data) { out.insert(out.end(), data.begin(), data.end()); }

Bytes chunk(const char* id, const Bytes& data) {
    Bytes out;
    put_text(out, id);
    put32(out, static_cast<std::uint32_t>(data.size()));
    append(out, data);
    if (data.size() % 2 != 0) {
        out.push_back(0);
    }
    return out;
}
Bytes list(const char* id, const Bytes& data, const char* kind = "LIST") {
    Bytes body;
    put_text(body, id);
    append(body, data);
    return chunk(kind, body);
}

// A minimal AVI file that repeats one frame at 30 frames per second.
Bytes make_avi(const char* codec, std::uint16_t bits, const Bytes& frame, int width, int height) {
    const auto size = static_cast<std::uint32_t>(frame.size());
    const auto w = static_cast<std::uint32_t>(width);
    const auto h = static_cast<std::uint32_t>(height);
    Bytes avih;
    for (const std::uint32_t value : {33333U, size * 30U, 0U, 0x10U, static_cast<std::uint32_t>(kFrames),
                                      0U, 1U, size, w, h, 0U, 0U, 0U, 0U}) {
        put32(avih, value);
    }
    Bytes strh;
    put_text(strh, "vids");
    put_text(strh, codec);
    for (const std::uint32_t value : {0U, 0U, 0U, 1U, 30U, 0U, static_cast<std::uint32_t>(kFrames),
                                      size, 0xFFFFFFFFU, 0U}) {
        put32(strh, value);
    }
    for (const int value : {0, 0, width, height}) {
        put16(strh, static_cast<std::uint16_t>(value));
    }
    Bytes strf;
    put32(strf, 40);
    put32(strf, w);
    put32(strf, h);
    put16(strf, 1);
    put16(strf, bits);
    put_text(strf, codec);
    put32(strf, size);
    for (int i = 0; i < 4; ++i) {
        put32(strf, 0);
    }
    Bytes stream = chunk("strh", strh);
    append(stream, chunk("strf", strf));
    Bytes header = chunk("avih", avih);
    append(header, list("strl", stream));
    Bytes movie;
    Bytes index;
    const auto stored = chunk("00dc", frame);
    for (int i = 0; i < kFrames; ++i) {
        put_text(index, "00dc");
        put32(index, 0x10);
        put32(index, static_cast<std::uint32_t>(4 + movie.size()));
        put32(index, size);
        append(movie, stored);
    }
    Bytes body = list("hdrl", header);
    append(body, list("movi", movie));
    append(body, chunk("idx1", index));
    return list("AVI ", body, "RIFF");
}

class TemporaryFile {
public:
    explicit TemporaryFile(const Bytes& data) {
        static std::atomic<int> counter{};
        path_ = std::filesystem::temp_directory_path() /
            ("webcam_file_test_" + std::to_string(GetCurrentProcessId()) + "_" +
             std::to_string(counter++) + ".avi");
        std::ofstream file(path_, std::ios::binary);
        file.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        CHECK(file.good());
    }
    TemporaryFile(const TemporaryFile&) = delete;
    TemporaryFile& operator=(const TemporaryFile&) = delete;
    ~TemporaryFile() {
        std::error_code ignored;
        std::filesystem::remove(path_, ignored);
    }
    [[nodiscard]] std::wstring path() const { return path_.wstring(); }

private:
    std::filesystem::path path_;
};

class FileApi final : public MediaFoundationApi {
public:
    explicit FileApi(std::wstring path) : path_(std::move(path)) {}
    MediaFoundationProcessState& process_state() noexcept override { return state_; }
    HRESULT co_initialize() noexcept override { return CoInitializeEx(nullptr, COINIT_MULTITHREADED); }
    void co_uninitialize() noexcept override { CoUninitialize(); }
    HRESULT mf_startup() noexcept override { return MFStartup(MF_VERSION); }
    HRESULT mf_shutdown() noexcept override { return MFShutdown(); }
    HRESULT enum_device_sources(IMFAttributes*, IMFActivate***, UINT32*) noexcept override {
        return E_NOTIMPL; // FilePlatform supplies the list, so Windows is never asked for devices.
    }
    HRESULT create_device_source(IMFAttributes*, IMFMediaSource** source) noexcept override {
        ComPtr<IMFSourceResolver> resolver;
        HRESULT hr = MFCreateSourceResolver(resolver.GetAddressOf());
        MF_OBJECT_TYPE type{};
        ComPtr<IUnknown> object;
        if (SUCCEEDED(hr)) {
            hr = resolver->CreateObjectFromURL(
                path_.c_str(), MF_RESOLUTION_MEDIASOURCE, nullptr, &type, object.GetAddressOf());
        }
        return SUCCEEDED(hr) ? object.CopyTo(source) : hr;
    }
    HRESULT create_source_reader(
        IMFMediaSource* source, IMFAttributes* attributes, IMFSourceReader** reader) noexcept override {
        return MFCreateSourceReaderFromMediaSource(source, attributes, reader);
    }
    HRESULT pin_module() noexcept override { return S_OK; }

private:
    std::wstring path_;
    MediaFoundationProcessState state_;
};

// The real adapter session, except that it stops asking for samples after a few reads. A file is
// read faster than real time, so otherwise it could end before the test looks at a frame.
class LimitedReadSession final : public NativeCaptureSession {
public:
    explicit LimitedReadSession(std::unique_ptr<NativeCaptureSession> real) : real_(std::move(real)) {}
    NativeStatus initialize(std::shared_ptr<CaptureCallbacks> callbacks,
        const std::function<bool()>& stop_requested) override {
        return real_->initialize(std::move(callbacks), stop_requested);
    }
    std::uint32_t video_stream_index() const noexcept override { return real_->video_stream_index(); }
    std::optional<MonotonicClock::duration> nominal_frame_period() const noexcept override {
        return real_->nominal_frame_period();
    }
    std::optional<CaptureFormat> format() const override { return real_->format(); }
    std::int32_t read_sample() noexcept override {
        // A held read stays pending, as with a silent camera, until the real flush completes.
        return reads_++ < kFrames / 6 ? real_->read_sample() : S_OK;
    }
    std::int32_t flush() noexcept override { return real_->flush(); }
    NativeStatus revalidate_current_media_type() override { return real_->revalidate_current_media_type(); }
    bool reader_was_created() const noexcept override { return real_->reader_was_created(); }
    void release_reader_and_callback_references() noexcept override {
        real_->release_reader_and_callback_references();
    }
    bool source_was_created() const noexcept override { return real_->source_was_created(); }
    NativeStatus shutdown_source_once() noexcept override { return real_->shutdown_source_once(); }
    NativeStatus finish_media_foundation() noexcept override { return real_->finish_media_foundation(); }
    bool owner_must_remain_alive() const noexcept override { return real_->owner_must_remain_alive(); }

private:
    std::unique_ptr<NativeCaptureSession> real_;
    int reads_{};
};

// Platform that skips enumeration and hands the file to the real adapter session.
class FilePlatform final : public BackendPlatform {
public:
    explicit FilePlatform(std::wstring path)
        : adapter_(make_media_foundation_platform(std::make_shared<FileApi>(std::move(path)))) {}
    BackendResult<std::vector<NativeDevice>> enumerate_video_devices() override {
        return {std::vector{NativeDevice{"Generated file", L"generated-file"}}, NativeStatus::success()};
    }
    std::unique_ptr<NativeCaptureSession> create_session(
        const NativeDevice& device, const CaptureOptions& options, NativeStatus& status) override {
        auto session = adapter_->create_session(device, options, status);
        return session ? std::make_unique<LimitedReadSession>(std::move(session)) : nullptr;
    }

private:
    std::shared_ptr<BackendPlatform> adapter_;
};

struct Outcome {
    std::optional<FramePacket> frame;
    CaptureSnapshot running;
    CaptureSnapshot final;
};

Outcome play(const Bytes& avi, const CaptureOptions& options) {
    const TemporaryFile file(avi);
    TestService service(std::make_shared<FilePlatform>(file.path()));
    const auto catalog = enumerate_devices(service);
    const auto started = service.start(catalog.devices.front().token, options);
    CHECK(started);
    Outcome outcome;
    wait_until([&]() {
        outcome.running = service.snapshot();
        outcome.frame = service.take_latest();
        return outcome.frame || outcome.running.state == CaptureState::error;
    }, "The generated file produced neither a frame nor an error.");
    static_cast<void>(service.stop(*started.value));
    wait_until([&]() {
        outcome.final = service.snapshot();
        return outcome.final.cleanup_confirmed;
    }, "The file session did not clean up.");
    service.destroy();
    return outcome;
}

void check_pixels(const RgbaFrame& frame, std::array<int, 3> expected, int tolerance) {
    for (std::size_t i = 0; i < frame.pixels.size(); i += 4) {
        for (std::size_t channel = 0; channel < 3; ++channel) {
            const int value = std::to_integer<int>(frame.pixels[i + channel]);
            if (std::abs(value - expected[channel]) > tolerance) {
                throw TestFailure("pixel " + std::to_string(i / 4) + " channel " +
                    std::to_string(channel) + " is " + std::to_string(value) + ", expected " +
                    std::to_string(expected[channel]));
            }
        }
    }
}

Bytes solid(bool nv12, int width, int height) {
    Bytes frame;
    const auto pixels = static_cast<std::size_t>(width * height);
    if (nv12) {
        frame.assign(pixels, 93);
        for (std::size_t i = 0; i < pixels / 4; ++i) {
            frame.push_back(93);
            frame.push_back(204);
        }
    } else {
        for (std::size_t i = 0; i < pixels / 2; ++i) {
            for (const auto value : std::array<std::uint8_t, 4>{93, 93, 93, 204}) {
                frame.push_back(value);
            }
        }
    }
    return frame;
}

void run_raw(bool nv12) {
    CaptureOptions options;
    options.assume_progressive = true; // Raw file samples do not say whether they are interlaced.
    for (const auto& [width, height] : {std::pair{64, 48}, std::pair{640, 480}, std::pair{642, 362}}) {
        const auto outcome = play(
            make_avi(nv12 ? "NV12" : "YUY2", nv12 ? 12 : 16, solid(nv12, width, height), width, height),
            options);
        if (!outcome.frame) {
            throw TestFailure("No frame: " + outcome.running.message);
        }
        CHECK_EQ(outcome.frame->frame.width, width);
        CHECK_EQ(outcome.frame->frame.height, height);
        check_pixels(outcome.frame->frame, {211, 42, 19}, 0); // BT.601 limited, from the design
        CHECK(outcome.running.format.has_value());
        CHECK(outcome.running.format->delivered == (nv12 ? CameraFormat::nv12 : CameraFormat::yuy2));
        CHECK(outcome.final.state == CaptureState::idle);
    }
}

void test_yuy2() { run_raw(false); }
void test_nv12() { run_raw(true); }

Bytes encode_jpeg(int width, int height, std::array<BYTE, 3> rgb) {
    ComPtr<IWICImagingFactory> factory;
    CHECK(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(factory.GetAddressOf()))));
    ComPtr<IStream> stream;
    CHECK(SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, stream.GetAddressOf())));
    ComPtr<IWICBitmapEncoder> encoder;
    CHECK(SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, encoder.GetAddressOf())));
    CHECK(SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)));
    ComPtr<IWICBitmapFrameEncode> frame;
    CHECK(SUCCEEDED(encoder->CreateNewFrame(frame.GetAddressOf(), nullptr)));
    CHECK(SUCCEEDED(frame->Initialize(nullptr)));
    CHECK(SUCCEEDED(frame->SetSize(static_cast<UINT>(width), static_cast<UINT>(height))));
    WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
    CHECK(SUCCEEDED(frame->SetPixelFormat(&format)));
    CHECK(IsEqualGUID(format, GUID_WICPixelFormat24bppBGR));
    const auto stride = static_cast<UINT>(width * 3 + (4 - width * 3 % 4) % 4);
    Bytes pixels(static_cast<std::size_t>(stride) * static_cast<std::size_t>(height));
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            auto* const p = pixels.data() + static_cast<std::size_t>(y) * stride + x * 3;
            p[0] = rgb[2];
            p[1] = rgb[1];
            p[2] = rgb[0];
        }
    }
    CHECK(SUCCEEDED(frame->WritePixels(
        static_cast<UINT>(height), stride, static_cast<UINT>(pixels.size()), pixels.data())));
    CHECK(SUCCEEDED(frame->Commit()));
    CHECK(SUCCEEDED(encoder->Commit()));
    HGLOBAL memory{};
    CHECK(SUCCEEDED(GetHGlobalFromStream(stream.Get(), &memory)));
    STATSTG info{};
    CHECK(SUCCEEDED(stream->Stat(&info, STATFLAG_NONAME)));
    const auto* const data = static_cast<const std::uint8_t*>(GlobalLock(memory));
    Bytes result(data, data + info.cbSize.QuadPart);
    GlobalUnlock(memory);
    return result;
}

void test_mjpeg() {
    CHECK(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)));
    for (const auto& [width, height] : {std::pair{640, 480}, std::pair{1920, 1080}}) {
        const auto jpeg = encode_jpeg(width, height, {200, 50, 30});
        // Default options: the decoder states that its samples are progressive.
        const auto outcome = play(make_avi("MJPG", 24, jpeg, width, height), {});
        if (!outcome.frame) {
            throw TestFailure("No frame: " + outcome.running.message);
        }
        CHECK_EQ(outcome.frame->frame.width, width);
        CHECK_EQ(outcome.frame->frame.height, height);
        check_pixels(outcome.frame->frame, {200, 50, 30}, 3); // JPEG itself is not exact
        const auto& format = outcome.running.format;
        CHECK(format.has_value());
        CHECK(format->mode.format == CameraFormat::mjpeg);
        CHECK(format->delivered == CameraFormat::yuy2);
        CHECK(format->color->range.value == YuvRange::full);
        CHECK(outcome.final.state == CaptureState::idle);
    }
    CoUninitialize();
}

void test_ambiguous_scan() {
    const auto outcome = play(make_avi("YUY2", 16, solid(false, 64, 48), 64, 48), {});
    CHECK(!outcome.frame);
    CHECK(outcome.final.state == CaptureState::error);
    CHECK(outcome.final.message.find("assume progressive") != std::string::npos);
}

} // namespace

int main(int argc, char** argv) {
    const std::array tests{
        TestCase{"FILE.Yuy2", test_yuy2},
        TestCase{"FILE.Nv12", test_nv12},
        TestCase{"FILE.Mjpeg", test_mjpeg},
        TestCase{"FILE.AmbiguousScan", test_ambiguous_scan}
    };
    return run_tests(tests, argc, argv);
}
