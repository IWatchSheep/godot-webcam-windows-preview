#include "media_foundation_api.hpp"
#include "media_foundation_format.hpp"
#include "webcam_interface/yuv_convert.hpp"

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mfreadwrite.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace webcam_interface::windows {
namespace {

using Microsoft::WRL::ComPtr;

std::once_flag g_module_pin_once;
HMODULE g_pinned_module{};
HRESULT g_module_pin_result{E_FAIL};
int g_module_anchor{};

[[nodiscard]] std::string hresult_text(HRESULT hr) {
    char buffer[11]{};
    const auto value = static_cast<std::uint32_t>(hr);
    buffer[0] = '0';
    buffer[1] = 'x';
    const auto converted = std::to_chars(buffer + 2, buffer + sizeof(buffer) - 1, value, 16);
    if (converted.ec != std::errc{}) {
        return "Media Foundation operation failed.";
    }
    return std::string(buffer, converted.ptr);
}

[[nodiscard]] NativeStatus native_failure(HRESULT hr, const char* operation) {
    return NativeStatus::failure(
        static_cast<std::int32_t>(hr),
        std::string(operation) + " failed (" + hresult_text(hr) + ").");
}

// Used on noexcept cleanup paths: the status always survives, even if its text cannot be stored.
[[nodiscard]] NativeStatus cleanup_failure(HRESULT hr, const char* operation) noexcept {
    NativeStatus status;
    status.succeeded = false;
    status.cleanup_confirmed = false;
    status.native_code = static_cast<std::int32_t>(hr);
    try {
        status.message = std::string(operation) + " failed (" + hresult_text(hr) +
            "); cleanup is unconfirmed.";
    } catch (...) {
        status.message.clear();
    }
    return status;
}

[[nodiscard]] HRESULT pin_module_for_process_lifetime() noexcept {
    std::call_once(g_module_pin_once, []() {
        if (!GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                reinterpret_cast<LPCWSTR>(&g_module_anchor),
                &g_pinned_module)) {
            g_module_pin_result = HRESULT_FROM_WIN32(GetLastError());
            return;
        }
        g_module_pin_result = S_OK;
    });
    return g_module_pin_result;
}

[[nodiscard]] std::string wide_to_utf8(const wchar_t* text, UINT length) {
    if (text == nullptr || length == 0) {
        return {};
    }
    const int needed = WideCharToMultiByte(
        CP_UTF8,
        WC_ERR_INVALID_CHARS,
        text,
        static_cast<int>(length),
        nullptr,
        0,
        nullptr,
        nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string output(static_cast<std::size_t>(needed), '\0');
    const int written = WideCharToMultiByte(
        CP_UTF8,
        WC_ERR_INVALID_CHARS,
        text,
        static_cast<int>(length),
        output.data(),
        needed,
        nullptr,
        nullptr);
    if (written != needed) {
        return {};
    }
    return output;
}

[[nodiscard]] std::optional<MonotonicClock::duration> frame_period(const CaptureMode& mode) noexcept {
    if (mode.rate_numerator == 0 || mode.rate_denominator == 0) {
        return std::nullopt;
    }
    // At most 10^7 * 2^32, so this cannot overflow.
    const auto ticks = (std::uint64_t{10'000'000U} * mode.rate_denominator) / mode.rate_numerator;
    if (ticks == 0) {
        return std::nullopt;
    }
    const auto hundred_ns = std::chrono::duration<std::int64_t, std::ratio<1, 10'000'000>>{
        static_cast<std::int64_t>(ticks)};
    return std::chrono::duration_cast<MonotonicClock::duration>(hundred_ns);
}

[[nodiscard]] std::string describe(const CaptureMode& mode) {
    return std::to_string(mode.width) + "x" + std::to_string(mode.height) + " " +
        std::string(to_string(mode.format));
}

// Waits for an earlier capture that is still closing its camera. The wait is limited because a
// failed cleanup can hold the gate forever. Runs on worker threads only.
[[nodiscard]] std::unique_lock<std::timed_mutex> wait_for_gate(
    MediaFoundationProcessState& process, const std::function<bool()>& stop_requested) {
    constexpr std::chrono::milliseconds step{20};
    const auto deadline = MonotonicClock::now() + process.gate_wait;
    std::unique_lock lock(process.gate, std::defer_lock);
    while (!lock.try_lock_for(step) && !stop_requested() && MonotonicClock::now() < deadline) {
    }
    return lock;
}

struct NativeSessionState {
    std::mutex gate;
    ComPtr<IMFMediaBuffer> locked_buffer_retained;
    bool unlock_failed{};
    // Replaced as one unit, so a frame is never read with a mixture of old and new values.
    std::shared_ptr<const FrameFormat> format;
};

class SourceReaderCallback final : public IMFSourceReaderCallback {
public:
    SourceReaderCallback(
        std::shared_ptr<CaptureCallbacks> callbacks,
        std::shared_ptr<NativeSessionState> state)
        : callbacks_(std::move(callbacks)), state_(std::move(state)) {
        callbacks_->register_callback_object();
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        if (object == nullptr) {
            return E_POINTER;
        }
        *object = nullptr;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMFSourceReaderCallback)) {
            *object = static_cast<IMFSourceReaderCallback*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override {
        return references_.fetch_add(1, std::memory_order_relaxed) + 1U;
    }

    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG remaining = references_.fetch_sub(1, std::memory_order_acq_rel) - 1U;
        if (remaining == 0) {
            // Signal only after the object is gone, so the owner cannot continue early.
            const auto callbacks = std::move(callbacks_);
            delete this;
            callbacks->callback_object_final_release();
        }
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE OnReadSample(
        HRESULT status,
        DWORD stream_index,
        DWORD flags,
        LONGLONG timestamp,
        IMFSample* borrowed_sample) override {
        static_cast<void>(timestamp);
        const auto received_at = MonotonicClock::now();
        ReadNotification notification;
        notification.status = static_cast<std::int32_t>(status);
        notification.stream_index = stream_index;
        notification.flags = flags;
        notification.received_at = received_at;
        auto invocation = callbacks_->begin_read(
            notification.status, stream_index, flags, borrowed_sample != nullptr, received_at);
        if (invocation.may_process_sample()) {
            try {
                auto converted = convert_sample(borrowed_sample);
                if (converted.frame) {
                    notification.frame = std::move(converted.frame);
                } else {
                    notification.status = static_cast<std::int32_t>(
                        FAILED(converted.error) ? converted.error : E_FAIL);
                    notification.message = std::move(converted.message);
                }
            } catch (const std::bad_alloc&) {
                notification.frame.reset();
                notification.status = static_cast<std::int32_t>(E_OUTOFMEMORY);
            } catch (...) {
                notification.frame.reset();
                notification.status = static_cast<std::int32_t>(E_FAIL);
            }
        }
        invocation.complete_read(std::move(notification));
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnFlush(DWORD stream_index) override {
        auto invocation = callbacks_->begin_flush();
        invocation.complete_flush(stream_index);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE OnEvent(DWORD stream_index, IMFMediaEvent* borrowed_event) override {
        static_cast<void>(stream_index);
        auto invocation = callbacks_->begin_event();
        HRESULT status = E_POINTER;
        if (borrowed_event != nullptr) {
            const HRESULT status_result = borrowed_event->GetStatus(&status);
            if (FAILED(status_result)) {
                status = status_result;
            }
        }
        invocation.complete_event(static_cast<std::int32_t>(status), {});
        return S_OK;
    }

private:
    struct ConvertedSample {
        std::optional<RgbaFrame> frame;
        HRESULT error{S_OK};
        std::string message;
    };

    [[nodiscard]] ConvertedSample convert_sample(IMFSample* sample) {
        std::shared_ptr<const FrameFormat> format;
        {
            std::lock_guard lock(state_->gate);
            format = state_->format;
        }
        if (!format) {
            return {std::nullopt, MF_E_INVALIDMEDIATYPE, "A sample arrived before its format was known."};
        }
        std::optional<bool> interlaced;
        UINT32 attribute{};
        if (SUCCEEDED(sample->GetUINT32(MFSampleExtension_Interlaced, &attribute))) {
            interlaced = attribute != FALSE;
        }
        const auto scan = classify_scan(format->scan, interlaced);
        // Some webcams wrongly flag progressive frames as interlaced, so the user may overrule the
        // sample flag. A format that itself declares interlaced video is still refused.
        if (scan == ScanType::interlaced &&
            (format->scan == TypeScan::interlaced || !format->assume_progressive)) {
            return {std::nullopt, MF_E_INVALIDMEDIATYPE,
                "The camera marks its video as interlaced, which is not supported. "
                "If the camera is really progressive, allow \"assume progressive\" to use it."};
        }
        if (scan == ScanType::ambiguous && !format->assume_progressive) {
            return {std::nullopt, MF_E_INVALIDMEDIATYPE,
                "The camera does not say whether its video is interlaced. "
                "Allow \"assume progressive\" to use it."};
        }

        DWORD buffer_count{};
        HRESULT hr = sample->GetBufferCount(&buffer_count);
        if (FAILED(hr)) {
            return {std::nullopt, hr, "Unable to inspect sample buffer count."};
        }
        if (buffer_count == 0 || buffer_count > 128U) {
            return {std::nullopt, MF_E_INVALIDMEDIATYPE, "Sample has an unsupported buffer count."};
        }

        std::vector<BufferLengths> lengths;
        lengths.reserve(buffer_count);
        for (DWORD index = 0; index < buffer_count; ++index) {
            ComPtr<IMFMediaBuffer> input;
            hr = sample->GetBufferByIndex(index, input.GetAddressOf());
            if (FAILED(hr) || !input) {
                return {std::nullopt, FAILED(hr) ? hr : E_POINTER, "Unable to acquire a sample buffer."};
            }
            DWORD current{};
            DWORD maximum{};
            hr = input->GetCurrentLength(&current);
            if (FAILED(hr)) {
                return {std::nullopt, hr, "Unable to read sample buffer length."};
            }
            hr = input->GetMaxLength(&maximum);
            if (FAILED(hr)) {
                return {std::nullopt, hr, "Unable to read sample buffer capacity."};
            }
            lengths.push_back(BufferLengths{current, maximum});
        }
        const auto preflight = preflight_sample_buffers(lengths);
        if (!preflight) {
            return {std::nullopt, MF_E_BUFFERTOOSMALL, preflight.status.message};
        }

        ComPtr<IMFMediaBuffer> contiguous;
        hr = sample->ConvertToContiguousBuffer(contiguous.GetAddressOf());
        if (FAILED(hr) || !contiguous) {
            return {std::nullopt, FAILED(hr) ? hr : E_POINTER, "Unable to create a contiguous sample buffer."};
        }
        // Joining several buffers makes a copy, which counts toward the frame's input limit.
        const auto held_elsewhere = buffer_count > 1U
            ? static_cast<std::size_t>(preflight.value->maximum_total)
            : std::size_t{0};

        ComPtr<IMF2DBuffer2> surface;
        hr = contiguous.As(&surface);
        if (SUCCEEDED(hr) && surface) {
            return format->delivered == CameraFormat::nv12
                ? convert_nv12_surface(*format, contiguous.Get(), surface.Get(), held_elsewhere)
                : convert_surface(*format, contiguous.Get(), surface.Get(), held_elsewhere);
        }
        if (hr != E_NOINTERFACE) {
            return {std::nullopt, hr, "Unable to query the bounded 2-D sample interface."};
        }
        return convert_linear(*format, contiguous.Get(), held_elsewhere);
    }

    [[nodiscard]] static ConvertedSample yuv_result(YuvFrameResult converted) {
        if (!converted) {
            return {std::nullopt,
                converted.error == YuvError::allocation_failed ? E_OUTOFMEMORY : MF_E_INVALIDMEDIATYPE,
                "Frame layout was rejected: " + std::string(to_string(converted.error)) + "."};
        }
        return {std::move(converted.value), S_OK, {}};
    }

    [[nodiscard]] ConvertedSample convert_surface(
        const FrameFormat& format,
        IMFMediaBuffer* owner,
        IMF2DBuffer2* surface,
        std::size_t held_elsewhere) {
        BYTE* scanline_zero{};
        LONG pitch{};
        BYTE* surface_base{};
        DWORD surface_length{};
        const HRESULT lock_result = surface->Lock2DSize(
            MF2DBuffer_LockFlags_Read,
            &scanline_zero,
            &pitch,
            &surface_base,
            &surface_length);
        if (FAILED(lock_result)) {
            return {std::nullopt, lock_result, "Lock2DSize failed."};
        }
        const auto unlock = [surface]() noexcept { return surface->Unlock2D(); };

        // Offset of the first row, or nothing if the reported bounds are inconsistent.
        const auto base_address = reinterpret_cast<std::uintptr_t>(surface_base);
        const auto scanline_address = reinterpret_cast<std::uintptr_t>(scanline_zero);
        std::optional<std::size_t> offset;
        if (surface_base != nullptr && scanline_zero != nullptr &&
            surface_length <= std::numeric_limits<std::uintptr_t>::max() - base_address &&
            scanline_address >= base_address && scanline_address - base_address <= surface_length) {
            offset = static_cast<std::size_t>(scanline_address - base_address);
        }
        return convert_and_unlock(format, owner, held_elsewhere,
            offset ? reinterpret_cast<const std::byte*>(surface_base) : nullptr,
            surface_length, offset.value_or(0U), pitch, unlock);
    }

    // NV12 on a 2-D surface: Lock2DSize does not say where chroma starts, so the buffer itself
    // makes a packed copy whose layout is documented.
    [[nodiscard]] ConvertedSample convert_nv12_surface(
        const FrameFormat& format,
        IMFMediaBuffer* owner,
        IMF2DBuffer2* surface,
        std::size_t held_elsewhere) {
        DWORD length{};
        HRESULT hr = surface->GetContiguousLength(&length);
        if (FAILED(hr)) {
            return {std::nullopt, hr, "Unable to read the packed NV12 length."};
        }
        DWORD held{};
        hr = owner->GetMaxLength(&held);
        if (FAILED(hr)) {
            return {std::nullopt, hr, "Unable to read the NV12 surface capacity."};
        }
        const auto pixels = static_cast<std::size_t>(format.width) *
            static_cast<std::size_t>(format.height);
        if (length != pixels + pixels / 2U) {
            return {std::nullopt, MF_E_INVALIDMEDIATYPE, "Packed NV12 length does not match the frame size."};
        }
        // Checked before allocating; the converter repeats the check with the real layout.
        const auto total = std::uint64_t{length} + held + held_elsewhere;
        if (total > kMaxAccessibleInputBytes) {
            return {std::nullopt, MF_E_BUFFERTOOSMALL, "Frame input exceeds the 128 MiB limit."};
        }
        std::vector<std::byte> packed(length);
        hr = surface->ContiguousCopyTo(reinterpret_cast<BYTE*>(packed.data()), length);
        if (FAILED(hr)) {
            return {std::nullopt, hr, "Unable to copy the NV12 frame."};
        }
        const auto layout = make_packed_yuv_layout(
            YuvFormat::nv12, packed.data(), packed.size(), format.width, format.height,
            static_cast<std::size_t>(held) + held_elsewhere);
        if (!layout) {
            return yuv_result({std::nullopt, layout.error});
        }
        return yuv_result(convert_yuv_to_rgba8(layout.value, format.color, format.chroma_mode));
    }

    [[nodiscard]] ConvertedSample convert_linear(
        const FrameFormat& format, IMFMediaBuffer* buffer, std::size_t held_elsewhere) {
        const bool rgb32 = format.delivered == CameraFormat::rgb32;
        const bool yuy2 = format.delivered == CameraFormat::yuy2;
        const std::int64_t packed_stride = std::int64_t{format.width} * (rgb32 ? 4 : yuy2 ? 2 : 1);
        const std::int64_t stride = format.stride ? std::int64_t{*format.stride} : packed_stride;
        // YUY2 may have padded rows if the buffer holds them. For NV12 the declared stride does not
        // say where the chroma plane starts, so only packed rows are safe.
        if (!rgb32 && stride != packed_stride) {
            DWORD length{};
            const HRESULT length_result = buffer->GetCurrentLength(&length);
            if (FAILED(length_result)) {
                return {std::nullopt, length_result, "Unable to read sample buffer length."};
            }
            const bool fits = stride > packed_stride &&
                stride * (format.height - 1) + packed_stride <= std::int64_t{length};
            if (!yuy2 || !fits) {
                return {std::nullopt, MF_E_INVALIDMEDIATYPE,
                    "The camera declares " + std::to_string(stride) + " bytes per row, but " +
                    std::to_string(packed_stride) + " were expected for " +
                    std::to_string(format.width) + "x" + std::to_string(format.height) + " " +
                    std::string(to_string(format.delivered)) + " video in a " +
                    std::to_string(length) + "-byte buffer."};
            }
        }

        BYTE* base{};
        DWORD maximum{};
        DWORD current{};
        const HRESULT lock_result = buffer->Lock(&base, &maximum, &current);
        if (FAILED(lock_result)) {
            return {std::nullopt, lock_result, "Linear IMFMediaBuffer::Lock failed."};
        }
        const auto unlock = [buffer]() noexcept { return buffer->Unlock(); };
        const auto* data = current <= maximum ? reinterpret_cast<const std::byte*>(base) : nullptr;

        const auto offset = stride >= 0
            ? std::uint64_t{0}
            : static_cast<std::uint64_t>(-stride) * static_cast<std::uint64_t>(format.height - 1);
        return convert_and_unlock(format, buffer, held_elsewhere, data, current,
            static_cast<std::size_t>(offset), stride, unlock);
    }

    // A null base means the reported layout was inconsistent; conversion then fails cleanly.
    template <typename Unlock>
    [[nodiscard]] ConvertedSample convert_and_unlock(
        const FrameFormat& format,
        IMFMediaBuffer* owner,
        std::size_t held_elsewhere,
        const std::byte* base,
        std::size_t length,
        std::size_t first_row,
        std::int64_t stride,
        Unlock unlock) {
        const auto convert = [&]() -> ConvertedSample {
            if (length > kMaxAccessibleInputBytes - std::min(held_elsewhere, kMaxAccessibleInputBytes)) {
                return {std::nullopt, MF_E_BUFFERTOOSMALL, "Frame input exceeds the 128 MiB limit."};
            }
            if (format.delivered == CameraFormat::rgb32) {
                auto converted = convert_bgrx_to_rgba8(FrameLayout{
                    base, length, static_cast<std::int64_t>(first_row), stride,
                    format.width, format.height});
                if (!converted) {
                    return {std::nullopt, E_INVALIDARG,
                        "Frame layout was rejected: " + std::string(to_string(converted.error)) + "."};
                }
                return {std::move(converted.value), S_OK, {}};
            }
            if (format.delivered == CameraFormat::nv12) {
                const auto layout = make_packed_yuv_layout(
                    YuvFormat::nv12, base, length, format.width, format.height, held_elsewhere);
                return yuv_result(layout
                    ? convert_yuv_to_rgba8(layout.value, format.color, format.chroma_mode)
                    : YuvFrameResult{std::nullopt, layout.error});
            }
            YuvLayout layout;
            layout.format = YuvFormat::yuy2;
            layout.width = format.width;
            layout.height = format.height;
            layout.luma_or_packed = PlaneView{base, length, first_row, stride};
            layout.other_input_bytes = held_elsewhere;
            return yuv_result(convert_yuv_to_rgba8(layout, format.color, format.chroma_mode));
        };

        ConvertedSample result;
        try {
            result = convert();
        } catch (...) {
            result.frame.reset();
            result.error = E_OUTOFMEMORY;
        }
        // Exactly one unlock follows every successful lock, whatever the conversion did.
        const HRESULT unlocked = unlock();
        if (FAILED(unlocked)) {
            {
                std::lock_guard lock(state_->gate);
                state_->locked_buffer_retained = owner;
                state_->unlock_failed = true;
            }
            return {std::nullopt, unlocked, "Buffer unlock failed; the frame was discarded."};
        }
        return result;
    }

    std::atomic<ULONG> references_{1};
    std::shared_ptr<CaptureCallbacks> callbacks_;
    std::shared_ptr<NativeSessionState> state_;

    friend class MediaFoundationSession;
};

class MediaFoundationSession final : public NativeCaptureSession {
public:
    MediaFoundationSession(
        std::shared_ptr<MediaFoundationApi> api,
        std::wstring symbolic_link,
        const CaptureOptions& options)
        : api_(std::move(api)),
          symbolic_link_(std::move(symbolic_link)),
          options_(options),
          callback_state_(std::make_shared<NativeSessionState>()) {}

    ~MediaFoundationSession() override {
        if (source_ && !shutdown_attempted_) {
            static_cast<void>(source_.Detach());
        }
        if (callback_ && owner_must_remain_alive()) {
            static_cast<void>(callback_.Detach());
        }
    }

    NativeStatus initialize(
        std::shared_ptr<CaptureCallbacks> callbacks,
        const std::function<bool()>& stop_requested) override {
        callbacks_ = std::move(callbacks);
        if (stop_requested()) {
            return NativeStatus::failure(E_ABORT, "Capture startup stopped by request.");
        }
        auto& process = api_->process_state();
        mf_lock_ = wait_for_gate(process, stop_requested);
        if (stop_requested()) {
            return NativeStatus::failure(E_ABORT, "Capture startup stopped by request.");
        }
        if (!mf_lock_.owns_lock()) {
            return NativeStatus::failure(
                HRESULT_FROM_WIN32(ERROR_BUSY), "Media Foundation is in use by another capture operation.");
        }
        if (process.unusable.load(std::memory_order_acquire)) {
            return NativeStatus::failure(
                MF_E_PLATFORM_NOT_INITIALIZED, "Media Foundation is unavailable after a prior shutdown failure.");
        }
        HRESULT hr = api_->co_initialize();
        if (FAILED(hr)) {
            return native_failure(hr, "CoInitializeEx");
        }
        com_initialized_ = true;

        if (stop_requested()) {
            return NativeStatus::failure(E_ABORT, "Capture startup stopped by request.");
        }
        hr = api_->mf_startup();
        if (FAILED(hr)) {
            return native_failure(hr, "MFStartup");
        }
        mf_started_ = true;

        ComPtr<IMFAttributes> source_attributes;
        hr = MFCreateAttributes(source_attributes.GetAddressOf(), 2);
        if (FAILED(hr)) {
            return native_failure(hr, "MFCreateAttributes for video source");
        }
        hr = source_attributes->SetGUID(
            MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
            MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
        if (SUCCEEDED(hr)) {
            hr = source_attributes->SetString(
                MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK,
                symbolic_link_.c_str());
        }
        if (FAILED(hr)) {
            return native_failure(hr, "Configure video source attributes");
        }
        hr = api_->create_device_source(source_attributes.Get(), source_.GetAddressOf());
        // Any returned source must be shut down, even if the call also reported failure.
        source_created_ = source_ != nullptr;
        if (FAILED(hr) || !source_) {
            return native_failure(FAILED(hr) ? hr : E_POINTER, "MFCreateDeviceSource");
        }
        if (stop_requested()) {
            return NativeStatus::failure(E_ABORT, "Capture startup stopped after source activation.");
        }

        const HRESULT pin_result = api_->pin_module();
        if (FAILED(pin_result)) {
            return native_failure(pin_result, "Pin native callback module");
        }
        auto* callback_raw = new (std::nothrow) SourceReaderCallback(callbacks_, callback_state_);
        if (callback_raw == nullptr) {
            return NativeStatus::failure(E_OUTOFMEMORY, "Unable to allocate Source Reader callback.");
        }
        callback_.Attach(callback_raw);

        hr = MFCreateAttributes(reader_attributes_.GetAddressOf(), 4);
        if (FAILED(hr)) {
            return native_failure(hr, "MFCreateAttributes for Source Reader");
        }
        hr = reader_attributes_->SetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, callback_.Get());
        if (SUCCEEDED(hr)) {
            hr = reader_attributes_->SetUINT32(
                MF_SOURCE_READER_DISCONNECT_MEDIASOURCE_ON_SHUTDOWN,
                TRUE);
        }
        if (SUCCEEDED(hr)) {
            hr = reader_attributes_->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, FALSE);
        }
        if (SUCCEEDED(hr)) {
            // No hidden colour conversion: pixels are converted by this project only.
            hr = reader_attributes_->SetUINT32(MF_READWRITE_DISABLE_CONVERTERS, TRUE);
        }
        if (FAILED(hr)) {
            return native_failure(hr, "Configure Source Reader attributes");
        }
        if (stop_requested()) {
            return NativeStatus::failure(E_ABORT, "Capture startup stopped before reader creation.");
        }

        IMFSourceReader* raw_reader{};
        hr = api_->create_source_reader(
            source_.Get(),
            reader_attributes_.Get(),
            &raw_reader);
        if (raw_reader != nullptr) {
            reader_.Attach(raw_reader);
            reader_created_ = true;
        }
        reader_attributes_.Reset();
        if (FAILED(hr) || !reader_) {
            return native_failure(FAILED(hr) ? hr : E_POINTER, "MFCreateSourceReaderFromMediaSource");
        }
        if (stop_requested()) {
            return NativeStatus::failure(E_ABORT, "Capture startup stopped after reader creation.");
        }

        hr = reader_->SetStreamSelection(
            static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
        if (FAILED(hr)) {
            return native_failure(hr, "Deselect Source Reader streams");
        }
        hr = reader_->SetStreamSelection(
            static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE);
        if (FAILED(hr)) {
            return native_failure(hr, "Select first video stream");
        }
        const auto stream_status = resolve_video_stream_index();
        if (!stream_status.succeeded) {
            return stream_status;
        }
        if (stop_requested()) {
            return NativeStatus::failure(E_ABORT, "Capture startup stopped during stream selection.");
        }
        return negotiate(stop_requested);
    }

    [[nodiscard]] std::uint32_t video_stream_index() const noexcept override {
        return video_stream_index_;
    }

    [[nodiscard]] std::optional<MonotonicClock::duration>
    nominal_frame_period() const noexcept override {
        return frame_period(mode_);
    }

    [[nodiscard]] std::optional<CaptureFormat> format() const override {
        std::shared_ptr<const FrameFormat> current;
        {
            std::lock_guard lock(callback_state_->gate);
            current = callback_state_->format;
        }
        if (!current) {
            return std::nullopt;
        }
        CaptureFormat result;
        result.mode = mode_;
        result.delivered = current->delivered;
        if (current->delivered != CameraFormat::rgb32) {
            result.color = current->color;
        }
        result.chroma_mode = current->chroma_mode;
        result.declared_scan = current->scan;
        result.assume_progressive = current->assume_progressive;
        return result;
    }

    std::int32_t read_sample() noexcept override {
        if (!reader_) {
            return static_cast<std::int32_t>(E_POINTER);
        }
        const HRESULT hr = reader_->ReadSample(
            video_stream_index_,
            0,
            nullptr,
            nullptr,
            nullptr,
            nullptr);
        return static_cast<std::int32_t>(hr);
    }

    std::int32_t flush() noexcept override {
        if (!reader_) {
            return static_cast<std::int32_t>(E_POINTER);
        }
        return static_cast<std::int32_t>(
            reader_->Flush(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS)));
    }

    NativeStatus revalidate_current_media_type() override {
        if (!reader_) {
            return NativeStatus::failure(E_POINTER, "Source Reader is unavailable for media type revalidation.");
        }
        ComPtr<IMFMediaType> actual;
        const HRESULT hr = reader_->GetCurrentMediaType(video_stream_index_, actual.GetAddressOf());
        if (FAILED(hr) || !actual) {
            return native_failure(FAILED(hr) ? hr : E_POINTER, "GetCurrentMediaType");
        }
        auto described = describe_output(actual.Get(), mode_.format, options_);
        if (!described.value) {
            return NativeStatus::failure(
                MF_E_INVALIDMEDIATYPE, "The changed video format cannot be used: " + described.reason + ".");
        }
        if (static_cast<std::uint32_t>(described.value->width) != mode_.width ||
            static_cast<std::uint32_t>(described.value->height) != mode_.height) {
            return NativeStatus::failure(
                MF_E_INVALIDMEDIATYPE, "The camera changed its frame size while running.");
        }
        const auto changed = read_capture_mode(actual.Get(), mode_.native_index);
        mode_.rate_numerator = changed.rate_numerator;
        mode_.rate_denominator = changed.rate_denominator;
        publish_format(std::move(*described.value));
        return NativeStatus::success();
    }

    [[nodiscard]] bool reader_was_created() const noexcept override {
        return reader_created_;
    }

    void release_reader_and_callback_references() noexcept override {
        reader_.Reset();
        reader_attributes_.Reset();
        callback_.Reset();
    }

    [[nodiscard]] bool source_was_created() const noexcept override {
        return source_created_;
    }

    NativeStatus shutdown_source_once() noexcept override {
        if (!source_created_) {
            return NativeStatus::success();
        }
        if (shutdown_attempted_) {
            return cleanup_failure(E_UNEXPECTED, "Repeated IMFMediaSource::Shutdown request");
        }
        shutdown_attempted_ = true;
        const HRESULT hr = source_->Shutdown();
        // An unplugged camera's source may already have shut itself down; that is the wanted state.
        if (FAILED(hr) && hr != MF_E_SHUTDOWN) {
            return cleanup_failure(hr, "IMFMediaSource::Shutdown");
        }
        source_.Reset();
        source_created_ = false;
        return NativeStatus::success();
    }

    NativeStatus finish_media_foundation() noexcept override {
        {
            std::lock_guard lock(callback_state_->gate);
            if (callback_state_->unlock_failed) {
                return cleanup_failure(E_FAIL, "Buffer unlock");
            }
        }
        HRESULT shutdown_result = S_OK;
        if (mf_started_) {
            shutdown_result = api_->mf_shutdown();
            mf_started_ = false;
            if (FAILED(shutdown_result)) {
                api_->process_state().unusable.store(true, std::memory_order_release);
            }
        }
        if (com_initialized_) {
            api_->co_uninitialize();
            com_initialized_ = false;
        }
        if (mf_lock_.owns_lock()) {
            mf_lock_.unlock();
        }
        if (FAILED(shutdown_result)) {
            return cleanup_failure(shutdown_result, "MFShutdown");
        }
        return NativeStatus::success();
    }

    [[nodiscard]] bool owner_must_remain_alive() const noexcept override {
        std::lock_guard lock(callback_state_->gate);
        return callback_state_->unlock_failed || (source_created_ && shutdown_attempted_);
    }

private:
    struct Candidate {
        CaptureMode mode;
        ComPtr<IMFMediaType> native_type;
    };

    // Explains why no mode worked without letting the text grow with the camera's mode list.
    class Rejections {
    public:
        void add(const CaptureMode& mode, const std::string& reason) {
            if (count_++ < 4U) {
                text_ += (text_.empty() ? "" : "; ") + describe(mode) + ": " + reason;
            }
        }
        [[nodiscard]] std::string text() const {
            if (count_ == 0) {
                return "the camera lists no video modes";
            }
            return count_ > 4U ? text_ + "; and " + std::to_string(count_ - 4U) + " more" : text_;
        }

    private:
        std::size_t count_{};
        std::string text_;
    };

    void publish_format(FrameFormat format) {
        auto shared = std::make_shared<const FrameFormat>(std::move(format));
        std::lock_guard lock(callback_state_->gate);
        callback_state_->format = std::move(shared);
    }

    // Callbacks report the actual stream index, not MF_SOURCE_READER_FIRST_VIDEO_STREAM.
    [[nodiscard]] NativeStatus resolve_video_stream_index() {
        constexpr DWORD stream_limit = 256;
        std::optional<DWORD> selected;
        for (DWORD index = 0; index < stream_limit; ++index) {
            BOOL is_selected = FALSE;
            const HRESULT hr = reader_->GetStreamSelection(index, &is_selected);
            if (hr == MF_E_INVALIDSTREAMNUMBER) {
                break;
            }
            if (FAILED(hr)) {
                return native_failure(hr, "GetStreamSelection");
            }
            if (is_selected == FALSE) {
                continue;
            }
            if (selected) {
                return NativeStatus::failure(
                    MF_E_INVALIDSTREAMNUMBER, "More than one Source Reader stream is selected.");
            }
            selected = index;
        }
        if (!selected) {
            return NativeStatus::failure(
                MF_E_INVALIDSTREAMNUMBER, "No Source Reader video stream is selected.");
        }
        ComPtr<IMFMediaType> type;
        GUID major{};
        HRESULT hr = reader_->GetNativeMediaType(*selected, 0, type.GetAddressOf());
        if (SUCCEEDED(hr) && type) {
            hr = type->GetGUID(MF_MT_MAJOR_TYPE, &major);
        }
        if (FAILED(hr) || !type || !IsEqualGUID(major, MFMediaType_Video)) {
            return NativeStatus::failure(
                FAILED(hr) ? hr : MF_E_INVALIDMEDIATYPE, "The selected stream is not a video stream.");
        }
        video_stream_index_ = *selected;
        return NativeStatus::success();
    }

    [[nodiscard]] NativeStatus negotiate(const std::function<bool()>& stop_requested) {
        constexpr DWORD mode_limit = 4096;
        std::vector<Candidate> candidates;
        Rejections rejections;
        for (DWORD index = 0;; ++index) {
            ComPtr<IMFMediaType> native_type;
            const HRESULT hr = reader_->GetNativeMediaType(
                video_stream_index_, index, native_type.GetAddressOf());
            if (hr == MF_E_NO_MORE_TYPES) {
                break;
            }
            if (FAILED(hr) || !native_type) {
                return native_failure(FAILED(hr) ? hr : E_POINTER, "GetNativeMediaType");
            }
            if (index == mode_limit) {
                return NativeStatus::failure(E_INVALIDARG, "The camera lists too many video modes.");
            }
            const auto mode = read_capture_mode(native_type.Get(), index);
            const auto problem = native_mode_problem(native_type.Get(), mode);
            if (problem.empty()) {
                candidates.push_back(Candidate{mode, std::move(native_type)});
            } else {
                rejections.add(mode, problem);
            }
        }
        std::sort(candidates.begin(), candidates.end(), [](const auto& left, const auto& right) {
            return capture_mode_before(left.mode, right.mode);
        });

        ComPtr<IMFSourceReaderEx> reader_ex;
        const HRESULT query = reader_.As(&reader_ex);
        if (FAILED(query)) {
            return native_failure(query, "Query IMFSourceReaderEx");
        }
        for (const auto& candidate : candidates) {
            // Raw formats are delivered as they are. MJPEG is decoded by Windows.
            const auto outputs = candidate.mode.format == CameraFormat::mjpeg
                ? std::vector{CameraFormat::yuy2, CameraFormat::nv12}
                : std::vector{candidate.mode.format};
            for (const auto output : outputs) {
                if (stop_requested()) {
                    return NativeStatus::failure(E_ABORT, "Capture startup stopped during format negotiation.");
                }
                const auto problem = try_mode(*reader_ex.Get(), candidate, output);
                if (problem.empty()) {
                    return NativeStatus::success();
                }
                rejections.add(candidate.mode, problem);
            }
        }
        return NativeStatus::failure(
            MF_E_INVALIDMEDIATYPE, "No usable camera mode: " + rejections.text() + ".");
    }

    // Returns why the mode failed, or an empty string after the format was published.
    [[nodiscard]] std::string try_mode(
        IMFSourceReaderEx& reader, const Candidate& candidate, CameraFormat output) {
        DWORD change_flags{};
        HRESULT hr = reader.SetNativeMediaType(
            video_stream_index_, candidate.native_type.Get(), &change_flags);
        if (FAILED(hr)) {
            return "selection failed (" + hresult_text(hr) + ")";
        }
        ComPtr<IMFMediaType> requested;
        hr = MFCreateMediaType(requested.GetAddressOf());
        if (SUCCEEDED(hr)) {
            hr = requested->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        }
        if (SUCCEEDED(hr)) {
            hr = requested->SetGUID(MF_MT_SUBTYPE, media_subtype(output));
        }
        if (SUCCEEDED(hr)) {
            hr = reader.SetCurrentMediaType(video_stream_index_, nullptr, requested.Get());
        }
        if (FAILED(hr)) {
            return std::string(to_string(output)) + " output refused (" + hresult_text(hr) + ")";
        }
        ComPtr<IMFMediaType> actual;
        hr = reader.GetCurrentMediaType(video_stream_index_, actual.GetAddressOf());
        if (FAILED(hr) || !actual) {
            return "output format could not be read (" + hresult_text(FAILED(hr) ? hr : E_POINTER) + ")";
        }
        auto described = describe_output(actual.Get(), candidate.mode.format, options_);
        if (!described.value) {
            return described.reason;
        }
        if (described.value->delivered != output ||
            static_cast<std::uint32_t>(described.value->width) != candidate.mode.width ||
            static_cast<std::uint32_t>(described.value->height) != candidate.mode.height) {
            return "delivered format differs from the request";
        }
        mode_ = candidate.mode;
        publish_format(std::move(*described.value));
        return {};
    }

    std::shared_ptr<MediaFoundationApi> api_;
    std::wstring symbolic_link_;
    CaptureOptions options_;
    std::shared_ptr<NativeSessionState> callback_state_;
    std::shared_ptr<CaptureCallbacks> callbacks_;
    ComPtr<IMFMediaSource> source_;
    ComPtr<IMFSourceReader> reader_;
    ComPtr<IMFAttributes> reader_attributes_;
    ComPtr<SourceReaderCallback> callback_;
    std::unique_lock<std::timed_mutex> mf_lock_;
    DWORD video_stream_index_{};
    CaptureMode mode_;
    bool com_initialized_{};
    bool mf_started_{};
    bool source_created_{};
    bool reader_created_{};
    bool shutdown_attempted_{};
};

class SystemMediaFoundationApi final : public MediaFoundationApi {
public:
    [[nodiscard]] MediaFoundationProcessState& process_state() noexcept override {
        static MediaFoundationProcessState state;
        return state;
    }
    HRESULT co_initialize() noexcept override {
        return CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    }
    void co_uninitialize() noexcept override {
        CoUninitialize();
    }
    HRESULT mf_startup() noexcept override {
        return MFStartup(MF_VERSION);
    }
    HRESULT mf_shutdown() noexcept override {
        return MFShutdown();
    }
    HRESULT enum_device_sources(
        IMFAttributes* attributes,
        IMFActivate*** activations,
        UINT32* count) noexcept override {
        return MFEnumDeviceSources(attributes, activations, count);
    }
    HRESULT create_device_source(
        IMFAttributes* attributes,
        IMFMediaSource** source) noexcept override {
        return MFCreateDeviceSource(attributes, source);
    }
    HRESULT create_source_reader(
        IMFMediaSource* source,
        IMFAttributes* attributes,
        IMFSourceReader** reader) noexcept override {
        return MFCreateSourceReaderFromMediaSource(source, attributes, reader);
    }
    HRESULT pin_module() noexcept override {
        return pin_module_for_process_lifetime();
    }
};

struct CoTaskMemDeleter {
    void operator()(void* memory) const noexcept {
        CoTaskMemFree(memory);
    }
};

// Owns the activation array and every activation in it, on success and on every failure path.
struct ActivationArray {
    IMFActivate** items{};
    UINT32 count{};

    ActivationArray() = default;
    ActivationArray(const ActivationArray&) = delete;
    ActivationArray& operator=(const ActivationArray&) = delete;
    ~ActivationArray() {
        for (UINT32 index = 0; items != nullptr && index < count; ++index) {
            if (items[index] != nullptr) {
                items[index]->Release();
            }
        }
        CoTaskMemFree(items);
    }
};

class MediaFoundationPlatform final : public BackendPlatform {
public:
    explicit MediaFoundationPlatform(std::shared_ptr<MediaFoundationApi> api) : api_(std::move(api)) {
        if (!api_) {
            throw std::invalid_argument("Media Foundation platform requires an API implementation.");
        }
    }

    [[nodiscard]] NativeStatus availability() const noexcept override {
        if (!api_->process_state().unusable.load(std::memory_order_acquire)) {
            return NativeStatus::success();
        }
        NativeStatus status{false, true, static_cast<std::int32_t>(MF_E_PLATFORM_NOT_INITIALIZED), {}};
        try {
            status.message = "Cameras are unavailable until the application restarts.";
        } catch (...) {
            status.message.clear();
        }
        return status;
    }

    BackendResult<std::vector<NativeDevice>> enumerate_video_devices() override {
        auto& process = api_->process_state();
        const auto mf_lock = wait_for_gate(process, []() { return false; });
        if (!mf_lock.owns_lock()) {
            return {std::nullopt, NativeStatus::failure(
                HRESULT_FROM_WIN32(ERROR_BUSY), "Media Foundation is in use by another capture operation.")};
        }
        auto available = availability();
        if (!available.succeeded) {
            return {std::nullopt, std::move(available)};
        }
        HRESULT hr = api_->co_initialize();
        if (FAILED(hr)) {
            return {std::nullopt, native_failure(hr, "Catalog CoInitializeEx")};
        }

        // Nothing may escape between here and the balancing shutdown calls.
        BackendResult<std::vector<NativeDevice>> result;
        HRESULT shutdown_hr = S_OK;
        hr = api_->mf_startup();
        if (SUCCEEDED(hr)) {
            try {
                result = read_catalog();
            } catch (...) {
                result.value.reset();
                result.status.succeeded = false;
                result.status.native_code = static_cast<std::int32_t>(E_OUTOFMEMORY);
            }
            shutdown_hr = api_->mf_shutdown();
            if (FAILED(shutdown_hr)) {
                process.unusable.store(true, std::memory_order_release);
            }
        }
        api_->co_uninitialize();

        if (FAILED(hr)) {
            return {std::nullopt, native_failure(hr, "Catalog MFStartup")};
        }
        if (FAILED(shutdown_hr)) {
            return {std::nullopt, cleanup_failure(shutdown_hr, "Catalog MFShutdown")};
        }
        return result;
    }

    [[nodiscard]] std::unique_ptr<NativeCaptureSession> create_session(
        const NativeDevice& device,
        const CaptureOptions& options,
        NativeStatus& status) override {
        try {
            return std::make_unique<MediaFoundationSession>(
                api_, device.symbolic_link, options);
        } catch (const std::bad_alloc&) {
            status = NativeStatus::failure(E_OUTOFMEMORY, "Unable to allocate Media Foundation session.");
            return {};
        }
    }

private:
    [[nodiscard]] BackendResult<std::vector<NativeDevice>> read_catalog() {
        ComPtr<IMFAttributes> attributes;
        HRESULT hr = MFCreateAttributes(attributes.GetAddressOf(), 1);
        if (SUCCEEDED(hr)) {
            hr = attributes->SetGUID(
                MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE,
                MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID);
        }
        ActivationArray activations;
        if (SUCCEEDED(hr)) {
            hr = api_->enum_device_sources(attributes.Get(), &activations.items, &activations.count);
        }
        if (FAILED(hr)) {
            return {std::nullopt, native_failure(hr, "MFEnumDeviceSources")};
        }
        if (activations.count != 0 && activations.items == nullptr) {
            return {std::nullopt, NativeStatus::failure(
                E_POINTER, "Device enumeration returned a null array.")};
        }
        if (activations.count > 256U) {
            return {std::nullopt, NativeStatus::failure(
                E_INVALIDARG, "Device enumeration exceeded the 256-device safety bound.")};
        }

        std::vector<NativeDevice> devices;
        devices.reserve(activations.count);
        for (UINT32 index = 0; index < activations.count; ++index) {
            auto* const activation = activations.items[index];
            if (activation == nullptr) {
                return {std::nullopt, NativeStatus::failure(
                    E_POINTER, "Device enumeration returned a null activation.")};
            }
            WCHAR* raw_name{};
            WCHAR* raw_link{};
            UINT32 name_length{};
            UINT32 link_length{};
            const HRESULT name_hr = activation->GetAllocatedString(
                MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, &raw_name, &name_length);
            const std::unique_ptr<WCHAR, CoTaskMemDeleter> friendly_name(raw_name);
            const HRESULT link_hr = activation->GetAllocatedString(
                MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, &raw_link, &link_length);
            const std::unique_ptr<WCHAR, CoTaskMemDeleter> symbolic_link(raw_link);
            if (FAILED(name_hr) || FAILED(link_hr) || !friendly_name || !symbolic_link ||
                name_length > 1024U || link_length > 4096U) {
                return {std::nullopt, native_failure(
                    FAILED(name_hr) ? name_hr : (FAILED(link_hr) ? link_hr : E_INVALIDARG),
                    "Read video device descriptor")};
            }
            auto name = wide_to_utf8(friendly_name.get(), name_length);
            if (name.empty()) {
                name = "Video capture device";
            }
            devices.push_back(NativeDevice{
                std::move(name), std::wstring(symbolic_link.get(), link_length)});
        }
        return {std::move(devices), NativeStatus::success()};
    }

    std::shared_ptr<MediaFoundationApi> api_;
};

} // namespace

std::shared_ptr<BackendPlatform> make_media_foundation_platform(
    std::shared_ptr<MediaFoundationApi> api) {
    return std::make_shared<MediaFoundationPlatform>(std::move(api));
}

std::shared_ptr<BackendPlatform> make_media_foundation_platform() {
    return make_media_foundation_platform(std::make_shared<SystemMediaFoundationApi>());
}

} // namespace webcam_interface::windows
