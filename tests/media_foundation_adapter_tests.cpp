// Runs the real Media Foundation adapter against fake COM objects.
// The fake API replaces every call that could enumerate or activate a device.

#include "media_foundation_api.hpp"
#include "media_foundation_format.hpp"
#include "backend_test_support.hpp"
#include "webcam_interface/yuv_convert.hpp"

#include <mfapi.h>
#include <mferror.h>
#include <mfobjects.h>
#include <wrl/client.h>

#include <array>
#include <atomic>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <vector>

namespace {

using namespace backend_test;
using Microsoft::WRL::ComPtr;

constexpr DWORD kVideoStream = 1; // Stream 0 is audio, so request constants cannot match by luck.

struct BufferRecord {
    std::vector<BYTE> bytes;
    bool two_dimensional{};
    LONG pitch{};
    std::ptrdiff_t scanline_offset{};
    DWORD surface_length{};
    DWORD current{};
    DWORD maximum{};
    bool null_base{};
    bool fail_unlock{};
    std::vector<BYTE> packed;          // What ContiguousCopyTo returns
    std::optional<DWORD> packed_length; // Overrides the reported packed length
    bool fail_copy{};
    std::atomic<int> locks{};
    std::atomic<int> unlocks{};
    std::atomic<int> released{};
};

using Attributes = std::map<const GUID*, UINT32>;

struct FakeMode {
    GUID subtype{MFVideoFormat_RGB32};
    UINT32 width{2};
    UINT32 height{2};
    UINT32 numerator{30};
    UINT32 denominator{1};
    Attributes attributes{{&MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive}};
};

ComPtr<IMFMediaType> make_type(const FakeMode& mode) {
    ComPtr<IMFMediaType> type;
    CHECK(SUCCEEDED(MFCreateMediaType(type.GetAddressOf())));
    type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    type->SetGUID(MF_MT_SUBTYPE, mode.subtype);
    MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, mode.width, mode.height);
    if (mode.numerator != 0) {
        MFSetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, mode.numerator, mode.denominator);
    }
    for (const auto& [key, value] : mode.attributes) {
        type->SetUINT32(*key, value);
    }
    return type;
}

struct World {
    MediaFoundationProcessState process;
    std::mutex gate;
    std::set<std::thread::id> native_threads;
    std::vector<std::pair<std::wstring, std::wstring>> devices{{L"Fake A", L"fake-link-a"}};
    std::atomic<int> live_objects{};
    std::atomic<int> co_balance{};
    std::atomic<int> startups{};
    std::atomic<int> shutdowns{};
    std::atomic<int> activations{};
    std::atomic<int> sources{};
    std::atomic<int> source_shutdowns{};
    std::atomic<int> reads{};
    std::atomic<int> flushes{};
    std::atomic<int> deselect_all{};
    std::atomic<int> select_first_video{};
    std::atomic<int> other_selection{};
    std::atomic<int> wrong_read_index{};
    std::atomic<int> pins{};
    std::atomic<bool> attributes_valid{true};
    HRESULT mf_shutdown_result{S_OK};
    HRESULT source_shutdown_result{S_OK};
    HRESULT reader_result{S_OK};
    bool null_reader{};
    std::vector<FakeMode> modes{FakeMode{MFVideoFormat_RGB32, 2, 2, 30, 1,
        {{&MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive}, {&MF_MT_DEFAULT_STRIDE, 8U}}}};
    std::vector<GUID> decoder_outputs{MFVideoFormat_YUY2, MFVideoFormat_NV12};
    Attributes decoder_attributes;
    bool refuse_outputs{};
    std::vector<ComPtr<IMFSample>> samples;
    std::map<std::size_t, DWORD> flags;             // Extra flags for one read
    std::map<std::size_t, Attributes> type_changes; // Applied just before one read completes
    std::vector<std::size_t> selected;              // Native modes in the order they were tried
    std::atomic<int> foreign_types{};

    void set_stride(LONG stride) {
        modes.front().attributes[&MF_MT_DEFAULT_STRIDE] = static_cast<UINT32>(stride);
    }

    void note_thread() {
        std::lock_guard lock(gate);
        native_threads.insert(std::this_thread::get_id());
    }
};

template <typename Interface>
class FakeObject : public Interface {
public:
    explicit FakeObject(std::shared_ptr<World> world) : world_(std::move(world)) {
        ++world_->live_objects;
    }
    virtual ~FakeObject() { --world_->live_objects; }
    FakeObject(const FakeObject&) = delete;
    FakeObject& operator=(const FakeObject&) = delete;

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(Interface)) {
            *object = static_cast<Interface*>(this);
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto remaining = --references_;
        if (remaining == 0) {
            delete this;
        }
        return remaining;
    }

protected:
    std::shared_ptr<World> world_;
    std::atomic<ULONG> references_{1};
};

class FakeBuffer final : public IMFMediaBuffer, public IMF2DBuffer2 {
public:
    explicit FakeBuffer(std::shared_ptr<BufferRecord> record) : record_(std::move(record)) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        *object = nullptr;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMFMediaBuffer)) {
            *object = static_cast<IMFMediaBuffer*>(this);
        } else if (record_->two_dimensional &&
                   (iid == __uuidof(IMF2DBuffer) || iid == __uuidof(IMF2DBuffer2))) {
            *object = static_cast<IMF2DBuffer2*>(this);
        } else {
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto remaining = --references_;
        if (remaining == 0) {
            ++record_->released;
            delete this;
        }
        return remaining;
    }

    HRESULT STDMETHODCALLTYPE Lock(BYTE** base, DWORD* maximum, DWORD* current) override {
        ++record_->locks;
        *base = record_->null_base ? nullptr : record_->bytes.data();
        // Both length outputs are optional, and Media Foundation itself omits them.
        if (maximum != nullptr) {
            *maximum = record_->maximum;
        }
        if (current != nullptr) {
            *current = record_->current;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Unlock() override {
        ++record_->unlocks;
        return record_->fail_unlock ? E_ACCESSDENIED : S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetCurrentLength(DWORD* length) override {
        *length = record_->current;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetCurrentLength(DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetMaxLength(DWORD* length) override {
        *length = record_->maximum;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Lock2D(BYTE**, LONG*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Unlock2D() override { return Unlock(); }
    HRESULT STDMETHODCALLTYPE GetScanline0AndPitch(BYTE**, LONG*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE IsContiguousFormat(BOOL* contiguous) override {
        *contiguous = FALSE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetContiguousLength(DWORD* length) override {
        *length = record_->packed_length.value_or(static_cast<DWORD>(record_->packed.size()));
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ContiguousCopyTo(BYTE* output, DWORD length) override {
        if (record_->fail_copy || length != record_->packed.size()) {
            return E_FAIL;
        }
        std::memcpy(output, record_->packed.data(), length);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE ContiguousCopyFrom(const BYTE*, DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Lock2DSize(
        MF2DBuffer_LockFlags, BYTE** scanline, LONG* pitch, BYTE** start, DWORD* length) override {
        ++record_->locks;
        *start = record_->bytes.data();
        *scanline = record_->bytes.data() + record_->scanline_offset;
        *pitch = record_->pitch;
        *length = record_->surface_length;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Copy2DTo(IMF2DBuffer2*) override { return E_NOTIMPL; }

private:
    virtual ~FakeBuffer() = default;
    std::shared_ptr<BufferRecord> record_;
    std::atomic<ULONG> references_{1};
};

// Forwards every attribute call to a real, device-free attribute store.
class FakeActivate final : public FakeObject<IMFActivate> {
public:
    FakeActivate(std::shared_ptr<World> world, const std::wstring& name, const std::wstring& link)
        : FakeObject(std::move(world)) {
        CHECK(SUCCEEDED(MFCreateAttributes(inner_.GetAddressOf(), 2)));
        inner_->SetString(MF_DEVSOURCE_ATTRIBUTE_FRIENDLY_NAME, name.c_str());
        inner_->SetString(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_SYMBOLIC_LINK, link.c_str());
    }
    HRESULT STDMETHODCALLTYPE ActivateObject(REFIID, void**) override { ++world_->activations; return E_FAIL; }
    HRESULT STDMETHODCALLTYPE ShutdownObject() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE DetachObject() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetItem(REFGUID k, PROPVARIANT* v) override { return inner_->GetItem(k, v); }
    HRESULT STDMETHODCALLTYPE GetItemType(REFGUID k, MF_ATTRIBUTE_TYPE* v) override { return inner_->GetItemType(k, v); }
    HRESULT STDMETHODCALLTYPE CompareItem(REFGUID k, REFPROPVARIANT v, BOOL* r) override { return inner_->CompareItem(k, v, r); }
    HRESULT STDMETHODCALLTYPE Compare(IMFAttributes* o, MF_ATTRIBUTES_MATCH_TYPE t, BOOL* r) override { return inner_->Compare(o, t, r); }
    HRESULT STDMETHODCALLTYPE GetUINT32(REFGUID k, UINT32* v) override { return inner_->GetUINT32(k, v); }
    HRESULT STDMETHODCALLTYPE GetUINT64(REFGUID k, UINT64* v) override { return inner_->GetUINT64(k, v); }
    HRESULT STDMETHODCALLTYPE GetDouble(REFGUID k, double* v) override { return inner_->GetDouble(k, v); }
    HRESULT STDMETHODCALLTYPE GetGUID(REFGUID k, GUID* v) override { return inner_->GetGUID(k, v); }
    HRESULT STDMETHODCALLTYPE GetStringLength(REFGUID k, UINT32* v) override { return inner_->GetStringLength(k, v); }
    HRESULT STDMETHODCALLTYPE GetString(REFGUID k, LPWSTR v, UINT32 s, UINT32* l) override { return inner_->GetString(k, v, s, l); }
    HRESULT STDMETHODCALLTYPE GetAllocatedString(REFGUID k, LPWSTR* v, UINT32* l) override { return inner_->GetAllocatedString(k, v, l); }
    HRESULT STDMETHODCALLTYPE GetBlobSize(REFGUID k, UINT32* v) override { return inner_->GetBlobSize(k, v); }
    HRESULT STDMETHODCALLTYPE GetBlob(REFGUID k, UINT8* v, UINT32 s, UINT32* l) override { return inner_->GetBlob(k, v, s, l); }
    HRESULT STDMETHODCALLTYPE GetAllocatedBlob(REFGUID k, UINT8** v, UINT32* l) override { return inner_->GetAllocatedBlob(k, v, l); }
    HRESULT STDMETHODCALLTYPE GetUnknown(REFGUID k, REFIID i, LPVOID* v) override { return inner_->GetUnknown(k, i, v); }
    HRESULT STDMETHODCALLTYPE SetItem(REFGUID k, REFPROPVARIANT v) override { return inner_->SetItem(k, v); }
    HRESULT STDMETHODCALLTYPE DeleteItem(REFGUID k) override { return inner_->DeleteItem(k); }
    HRESULT STDMETHODCALLTYPE DeleteAllItems() override { return inner_->DeleteAllItems(); }
    HRESULT STDMETHODCALLTYPE SetUINT32(REFGUID k, UINT32 v) override { return inner_->SetUINT32(k, v); }
    HRESULT STDMETHODCALLTYPE SetUINT64(REFGUID k, UINT64 v) override { return inner_->SetUINT64(k, v); }
    HRESULT STDMETHODCALLTYPE SetDouble(REFGUID k, double v) override { return inner_->SetDouble(k, v); }
    HRESULT STDMETHODCALLTYPE SetGUID(REFGUID k, REFGUID v) override { return inner_->SetGUID(k, v); }
    HRESULT STDMETHODCALLTYPE SetString(REFGUID k, LPCWSTR v) override { return inner_->SetString(k, v); }
    HRESULT STDMETHODCALLTYPE SetBlob(REFGUID k, const UINT8* v, UINT32 s) override { return inner_->SetBlob(k, v, s); }
    HRESULT STDMETHODCALLTYPE SetUnknown(REFGUID k, IUnknown* v) override { return inner_->SetUnknown(k, v); }
    HRESULT STDMETHODCALLTYPE LockStore() override { return inner_->LockStore(); }
    HRESULT STDMETHODCALLTYPE UnlockStore() override { return inner_->UnlockStore(); }
    HRESULT STDMETHODCALLTYPE GetCount(UINT32* v) override { return inner_->GetCount(v); }
    HRESULT STDMETHODCALLTYPE GetItemByIndex(UINT32 i, GUID* k, PROPVARIANT* v) override { return inner_->GetItemByIndex(i, k, v); }
    HRESULT STDMETHODCALLTYPE CopyAllItems(IMFAttributes* d) override { return inner_->CopyAllItems(d); }

private:
    ComPtr<IMFAttributes> inner_;
};

class FakeSource final : public FakeObject<IMFMediaSource> {
public:
    using FakeObject::FakeObject;
    HRESULT STDMETHODCALLTYPE GetEvent(DWORD, IMFMediaEvent**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE BeginGetEvent(IMFAsyncCallback*, IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EndGetEvent(IMFAsyncResult*, IMFMediaEvent**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE QueueEvent(MediaEventType, REFGUID, HRESULT, const PROPVARIANT*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetCharacteristics(DWORD*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreatePresentationDescriptor(IMFPresentationDescriptor**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Start(IMFPresentationDescriptor*, const GUID*, const PROPVARIANT*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Stop() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Pause() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Shutdown() override {
        world_->note_thread();
        ++world_->source_shutdowns;
        return world_->source_shutdown_result;
    }
};

class FakeReader final : public FakeObject<IMFSourceReaderEx> {
public:
    FakeReader(std::shared_ptr<World> world, ComPtr<IMFSourceReaderCallback> callback)
        : FakeObject(std::move(world)), callback_(std::move(callback)) {
        for (const auto& mode : world_->modes) {
            native_.push_back(make_type(mode));
        }
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        if (iid == __uuidof(IMFSourceReader)) {
            *object = static_cast<IMFSourceReader*>(this);
            AddRef();
            return S_OK;
        }
        return FakeObject::QueryInterface(iid, object);
    }
    HRESULT STDMETHODCALLTYPE GetStreamSelection(DWORD index, BOOL* selected) override {
        world_->note_thread();
        if (index > kVideoStream) {
            return MF_E_INVALIDSTREAMNUMBER;
        }
        *selected = selected_[index];
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetStreamSelection(DWORD index, BOOL selected) override {
        world_->note_thread();
        if (index == static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS) && !selected) {
            ++world_->deselect_all;
            selected_ = {FALSE, FALSE};
        } else if (index == static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM) && selected) {
            ++world_->select_first_video;
            selected_[kVideoStream] = TRUE;
        } else {
            ++world_->other_selection;
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetNativeMediaType(DWORD index, DWORD type_index, IMFMediaType** type) override {
        world_->note_thread();
        if (index != kVideoStream) {
            return MF_E_INVALIDSTREAMNUMBER;
        }
        return type_index < native_.size()
            ? native_[type_index].CopyTo(type)
            : MF_E_NO_MORE_TYPES;
    }
    HRESULT STDMETHODCALLTYPE GetCurrentMediaType(DWORD index, IMFMediaType** type) override {
        return index == kVideoStream && current_ ? current_.CopyTo(type) : MF_E_INVALIDSTREAMNUMBER;
    }
    HRESULT STDMETHODCALLTYPE SetNativeMediaType(DWORD index, IMFMediaType* type, DWORD* flags) override {
        world_->note_thread();
        *flags = 0;
        for (std::size_t i = 0; index == kVideoStream && i < native_.size(); ++i) {
            if (native_[i].Get() == type) {
                chosen_ = i;
                world_->selected.push_back(i);
                return S_OK;
            }
        }
        ++world_->foreign_types;
        return MF_E_INVALIDMEDIATYPE;
    }
    HRESULT STDMETHODCALLTYPE SetCurrentMediaType(DWORD index, DWORD*, IMFMediaType* type) override {
        world_->note_thread();
        GUID subtype{};
        type->GetGUID(MF_MT_SUBTYPE, &subtype);
        if (index != kVideoStream || !chosen_ || world_->refuse_outputs) {
            return MF_E_INVALIDMEDIATYPE;
        }
        auto mode = world_->modes[*chosen_];
        if (IsEqualGUID(mode.subtype, MFVideoFormat_MJPG)) {
            const auto matches = [&subtype](const GUID& item) { return IsEqualGUID(item, subtype) != 0; };
            if (std::none_of(world_->decoder_outputs.begin(), world_->decoder_outputs.end(), matches)) {
                return MF_E_INVALIDMEDIATYPE;
            }
            mode.subtype = subtype;
            mode.attributes = world_->decoder_attributes;
        } else if (!IsEqualGUID(mode.subtype, subtype)) {
            return MF_E_INVALIDMEDIATYPE;
        }
        current_ = make_type(mode);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SetCurrentPosition(REFGUID, REFPROPVARIANT) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ReadSample(
        DWORD index, DWORD, DWORD* actual, DWORD* flags, LONGLONG* time, IMFSample** sample) override {
        world_->note_thread();
        if (index != kVideoStream || actual || flags || time || sample) {
            ++world_->wrong_read_index;
        }
        const auto read = static_cast<std::size_t>(world_->reads++);
        if (read < world_->samples.size()) {
            if (const auto change = world_->type_changes.find(read); change != world_->type_changes.end()) {
                for (const auto& [key, value] : change->second) {
                    current_->SetUINT32(*key, value);
                }
            }
            const auto extra = world_->flags.find(read);
            const DWORD read_flags = extra == world_->flags.end() ? 0 : extra->second;
            auto* const borrowed = world_->samples[read].Get();
            // Media Foundation callbacks may run on any thread.
            std::thread([this, borrowed, read_flags]() {
                callback_->OnReadSample(S_OK, kVideoStream, read_flags, 0, borrowed);
            }).join();
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Flush(DWORD index) override {
        world_->note_thread();
        ++world_->flushes;
        callback_->OnFlush(index);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetServiceForStream(DWORD, REFGUID, REFIID, LPVOID*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetPresentationAttribute(DWORD, REFGUID, PROPVARIANT*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE AddTransformForStream(DWORD, IUnknown*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE RemoveAllTransformsForStream(DWORD) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GetTransformForStream(DWORD, DWORD, GUID*, IMFTransform**) override { return E_NOTIMPL; }

private:
    ComPtr<IMFSourceReaderCallback> callback_;
    std::vector<ComPtr<IMFMediaType>> native_;
    ComPtr<IMFMediaType> current_;
    std::optional<std::size_t> chosen_;
    std::array<BOOL, 2> selected_{TRUE, TRUE};
};

class FakeApi final : public MediaFoundationApi {
public:
    explicit FakeApi(std::shared_ptr<World> world) : world_(std::move(world)) {}

    MediaFoundationProcessState& process_state() noexcept override { return world_->process; }
    HRESULT co_initialize() noexcept override {
        world_->note_thread();
        ++world_->co_balance;
        return S_FALSE; // Also a success that must be balanced.
    }
    void co_uninitialize() noexcept override { --world_->co_balance; }
    HRESULT mf_startup() noexcept override { ++world_->startups; return S_OK; }
    HRESULT mf_shutdown() noexcept override { ++world_->shutdowns; return world_->mf_shutdown_result; }
    HRESULT enum_device_sources(IMFAttributes* attributes, IMFActivate*** items, UINT32* count) noexcept override {
        GUID type{};
        attributes->GetGUID(MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE, &type);
        if (!IsEqualGUID(type, MF_DEVSOURCE_ATTRIBUTE_SOURCE_TYPE_VIDCAP_GUID)) {
            return E_INVALIDARG;
        }
        const auto size = world_->devices.size();
        auto** array = static_cast<IMFActivate**>(CoTaskMemAlloc(sizeof(IMFActivate*) * (size + 1)));
        for (std::size_t index = 0; index < size; ++index) {
            array[index] = new FakeActivate(world_, world_->devices[index].first, world_->devices[index].second);
        }
        *items = array;
        *count = static_cast<UINT32>(size);
        return S_OK;
    }
    HRESULT create_device_source(IMFAttributes*, IMFMediaSource** source) noexcept override {
        world_->note_thread();
        ++world_->sources;
        *source = new FakeSource(world_);
        return S_OK;
    }
    HRESULT create_source_reader(
        IMFMediaSource*, IMFAttributes* attributes, IMFSourceReader** reader) noexcept override {
        UINT32 disconnect{};
        UINT32 processing{1};
        UINT32 no_converters{};
        ComPtr<IMFSourceReaderCallback> callback;
        attributes->GetUINT32(MF_SOURCE_READER_DISCONNECT_MEDIASOURCE_ON_SHUTDOWN, &disconnect);
        attributes->GetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, &processing);
        attributes->GetUINT32(MF_READWRITE_DISABLE_CONVERTERS, &no_converters);
        attributes->GetUnknown(MF_SOURCE_READER_ASYNC_CALLBACK, IID_PPV_ARGS(callback.GetAddressOf()));
        world_->attributes_valid = disconnect == TRUE && processing == FALSE &&
            no_converters == TRUE && callback;
        *reader = world_->null_reader ? nullptr : new FakeReader(world_, callback);
        return world_->reader_result;
    }
    HRESULT pin_module() noexcept override { ++world_->pins; return S_OK; }

private:
    std::shared_ptr<World> world_;
};

std::vector<std::byte> golden() {
    std::vector<std::byte> result;
    for (const int value : {0x11, 0x22, 0x33, 0xFF, 0x44, 0x55, 0x66, 0xFF,
                            0x77, 0x88, 0x99, 0xFF, 0xAA, 0xBB, 0xCC, 0xFF}) {
        result.push_back(static_cast<std::byte>(value));
    }
    return result;
}

const std::vector<BYTE> kRow0{0x33, 0x22, 0x11, 0xA1, 0x66, 0x55, 0x44, 0xA2};
const std::vector<BYTE> kRow1{0x99, 0x88, 0x77, 0xA3, 0xCC, 0xBB, 0xAA, 0xA4};
const std::vector<BYTE> kPadding(4, 0xEE);

std::vector<BYTE> join(std::initializer_list<std::vector<BYTE>> parts) {
    std::vector<BYTE> result;
    for (const auto& part : parts) {
        result.insert(result.end(), part.begin(), part.end());
    }
    return result;
}

std::shared_ptr<BufferRecord> linear(std::vector<BYTE> bytes) {
    auto record = std::make_shared<BufferRecord>();
    record->current = record->maximum = static_cast<DWORD>(bytes.size());
    record->bytes = std::move(bytes);
    return record;
}

std::shared_ptr<BufferRecord> surface(std::vector<BYTE> bytes, LONG pitch, std::ptrdiff_t scanline) {
    auto record = linear(std::move(bytes));
    record->two_dimensional = true;
    record->pitch = pitch;
    record->scanline_offset = scanline;
    record->surface_length = record->current;
    record->current = 6; // Deliberately small: it must not limit the locked 2-D surface.
    return record;
}

ComPtr<IMFSample> make_sample(std::initializer_list<std::shared_ptr<BufferRecord>> records) {
    ComPtr<IMFSample> sample;
    CHECK(SUCCEEDED(MFCreateSample(sample.GetAddressOf())));
    for (const auto& record : records) {
        ComPtr<IMFMediaBuffer> buffer;
        buffer.Attach(static_cast<IMFMediaBuffer*>(new FakeBuffer(record)));
        CHECK(SUCCEEDED(sample->AddBuffer(buffer.Get())));
    }
    return sample;
}

std::shared_ptr<BackendPlatform> platform_for(const std::shared_ptr<World>& world) {
    return make_media_foundation_platform(std::make_shared<FakeApi>(world));
}

void check_balanced(const World& world) {
    CHECK_EQ(world.live_objects.load(), 0);
    CHECK_EQ(world.co_balance.load(), 0);
    CHECK_EQ(world.startups.load(), world.shutdowns.load());
    CHECK_EQ(world.sources.load(), world.source_shutdowns.load());
    CHECK_EQ(world.activations.load(), 0);
}

// Runs one session until its first frame or a clean Error, then stops it and checks balance.
std::optional<FramePacket> capture_one(
    const std::shared_ptr<World>& world,
    TestService& service,
    const CaptureOptions& options = {},
    std::optional<CaptureFormat>* format = nullptr) {
    const auto catalog = enumerate_devices(service);
    CHECK_EQ(catalog.devices.size(), 1U);
    const auto started = service.start(catalog.devices.front().token, options);
    CHECK(started);
    std::optional<FramePacket> frame;
    wait_until([&]() {
        frame = service.take_latest();
        return frame || service.snapshot().state == CaptureState::error;
    }, "Neither a frame nor a clean Error arrived.");
    if (frame) {
        if (format != nullptr) {
            *format = service.snapshot().format;
        }
        CHECK(service.stop(*started.value).succeeded);
        wait_for_state(service, CaptureState::idle, "Adapter session did not stop cleanly.");
    }
    check_balanced(*world);
    CHECK_EQ(world->foreign_types.load(), 0);
    return frame;
}

void test_enumeration_ownership() {
    auto world = std::make_shared<World>();
    world->devices.clear();
    TestService service(platform_for(world));
    const auto empty = enumerate_devices(service);
    CHECK(empty.state == CatalogState::ready);
    CHECK(empty.devices.empty());
    check_balanced(*world);

    world->devices = {{L"Fake A", L"fake-link-a"}, {L"", L"fake-link-b"}};
    const auto two = enumerate_devices(service);
    CHECK_EQ(two.devices.size(), 2U);
    CHECK(two.devices[0].display_name == "Fake A");
    CHECK(two.devices[1].display_name == "Video capture device");
    check_balanced(*world);
    CHECK_EQ(world->sources.load(), 0);
}

void test_stream_selection_and_actual_index() {
    auto world = std::make_shared<World>();
    world->samples = {make_sample({linear(join({kRow0, kRow1}))})};
    TestService service(platform_for(world));
    const auto frame = capture_one(world, service);
    CHECK(frame.has_value());
    CHECK(frame->frame.pixels == golden());
    CHECK_EQ(world->deselect_all.load(), 1);
    CHECK_EQ(world->select_first_video.load(), 1);
    CHECK_EQ(world->other_selection.load(), 0);
    CHECK_EQ(world->wrong_read_index.load(), 0);
    CHECK_EQ(world->flushes.load(), 1);
    CHECK_EQ(world->pins.load(), 1);
    CHECK(world->attributes_valid.load());
}

void test_unsupported_output_fails_visibly() {
    auto world = std::make_shared<World>();
    world->modes = {FakeMode{MFVideoFormat_I420}};
    TestService service(platform_for(world));
    CHECK(!capture_one(world, service).has_value());
    CHECK_EQ(service.snapshot().native_code, static_cast<std::int32_t>(MF_E_INVALIDMEDIATYPE));
    CHECK(!service.snapshot().message.empty());
    CHECK_EQ(world->reads.load(), 0);
    CHECK(world->attributes_valid.load());
}

void test_borrowed_and_owned_references() {
    auto world = std::make_shared<World>();
    auto record = linear(join({kRow0, kRow1}));
    auto sample = make_sample({record});
    const auto count_references = [&sample]() {
        sample->AddRef();
        return sample->Release();
    };
    world->samples = {sample};
    const auto before = count_references();
    TestService service(platform_for(world));
    CHECK(capture_one(world, service).has_value());
    CHECK_EQ(count_references(), before);
    CHECK_EQ(record->released.load(), 0);
    world->samples.clear();
    sample.Reset();
    CHECK_EQ(record->released.load(), 1);
}

struct LayoutCase {
    const char* name;
    std::shared_ptr<BufferRecord> record;
    LONG stride;
    bool accepted;
};

void test_buffer_layouts() {
    std::vector<LayoutCase> cases;
    cases.push_back({"2-D padded", surface(join({kRow0, kPadding, kRow1}), 12, 0), 8, true});
    cases.push_back({"2-D bottom-up", surface(join({kRow1, kPadding, kRow0}), -12, 12), 8, true});
    auto short_surface = surface(join({kRow0, kPadding, kRow1}), 12, 0);
    short_surface->surface_length = 19;
    cases.push_back({"2-D short", short_surface, 8, false});
    cases.push_back({"2-D scanline outside", surface(join({kRow0, kPadding, kRow1}), 12, 21), 8, false});
    cases.push_back({"linear padded", linear(join({kRow0, kPadding, kRow1})), 12, true});
    cases.push_back({"linear bottom-up", linear(join({kRow1, kRow0})), -8, true});
    auto capacity = linear(join({kRow0, kPadding, kRow1, kPadding}));
    capacity->current = 20;
    cases.push_back({"linear current 20 of 24", capacity, 12, true});
    auto truncated = linear(join({kRow0, kPadding, kRow1, kPadding}));
    truncated->current = 19;
    cases.push_back({"linear current 19 of 24", truncated, 12, false});
    auto inconsistent = linear(join({kRow0, kRow1}));
    inconsistent->maximum = 15;
    cases.push_back({"linear current above maximum", inconsistent, 8, false});
    auto null_base = linear(join({kRow0, kRow1}));
    null_base->null_base = true;
    cases.push_back({"linear null base", null_base, 8, false});

    for (const auto& item : cases) {
        auto world = std::make_shared<World>();
        world->set_stride(item.stride);
        world->samples = {make_sample({item.record})};
        TestService service(platform_for(world));
        const auto frame = capture_one(world, service);
        if (frame.has_value() != item.accepted || (frame && frame->frame.pixels != golden()) ||
            item.record->locks != item.record->unlocks) {
            throw TestFailure(std::string("Unexpected result for layout: ") + item.name);
        }
    }
}

void test_multiple_buffers() {
    auto world = std::make_shared<World>();
    world->samples = {make_sample({linear(kRow0), linear(kRow1)})};
    TestService service(platform_for(world));
    const auto frame = capture_one(world, service);
    CHECK(frame.has_value());
    CHECK(frame->frame.pixels == golden());

    // The declared lengths exceed the limit, so nothing may be locked or copied.
    auto huge = linear(kRow0);
    huge->current = huge->maximum = 128U * 1024U * 1024U;
    auto extra = linear(kRow1);
    auto over_limit = std::make_shared<World>();
    over_limit->samples = {make_sample({huge, extra})};
    TestService rejected(platform_for(over_limit));
    CHECK(!capture_one(over_limit, rejected).has_value());
    CHECK_EQ(huge->locks.load(), 0);
    CHECK_EQ(extra->locks.load(), 0);
}

void test_unlock_failure_is_unconfirmed() {
    for (const bool two_dimensional : {false, true}) {
        auto world = std::make_shared<World>();
        auto record = two_dimensional
            ? surface(join({kRow0, kPadding, kRow1}), 12, 0)
            : linear(join({kRow0, kRow1}));
        record->fail_unlock = true;
        world->samples = {make_sample({record})};
        TestService service(platform_for(world));
        static_cast<void>(start_service(service));
        wait_until([&world]() { return world->source_shutdowns == 1; }, "Source was not shut down.");
        check_unconfirmed(service);
        CHECK(!service.take_latest().has_value());
        CHECK_EQ(service.snapshot().native_code, static_cast<std::int32_t>(E_ACCESSDENIED));
        service.keep_until_process_exit();
        world->samples.clear();
        CHECK_EQ(record->unlocks.load(), 1);
        CHECK_EQ(record->released.load(), 0);
        CHECK_EQ(world->startups.load() - world->shutdowns.load(), 1);
        CHECK_EQ(world->co_balance.load(), 1);
    }
}

void test_reader_creation_failure() {
    for (const bool null_reader : {true, false}) {
        auto world = std::make_shared<World>();
        world->reader_result = E_FAIL;
        world->null_reader = null_reader;
        TestService service(platform_for(world));
        CHECK(!capture_one(world, service).has_value());
        CHECK_EQ(world->source_shutdowns.load(), 1);
        CHECK_EQ(world->flushes.load(), null_reader ? 0 : 1);
    }
}

void test_source_shutdown_failure() {
    auto world = std::make_shared<World>();
    world->source_shutdown_result = E_FAIL;
    TestService service(platform_for(world));
    const auto id = start_service(service);
    wait_until([&world]() { return world->reads != 0; }, "The first read was not issued.");
    CHECK(service.stop(id).succeeded);
    wait_until([&service]() { return service.snapshot().native_code != 0; },
        "Source Shutdown failure was not reported.");
    check_unconfirmed(service);
    CHECK(service.snapshot().message.find("Cleanup step: IMFMediaSource::Shutdown") != std::string::npos);
    service.keep_until_process_exit();
    CHECK_EQ(world->source_shutdowns.load(), 1);
    CHECK_EQ(world->live_objects.load(), 1);
    CHECK_EQ(world->startups.load() - world->shutdowns.load(), 1);

    // The retained owner never lets go, so another service must give up after the limited wait.
    world->process.gate_wait = 100ms;
    TestService other(platform_for(world));
    const auto refused = enumerate_devices(other);
    CHECK(refused.state == CatalogState::failed);
    CHECK(refused.status.message.find("in use") != std::string::npos);
}

// A new scene may list and start cameras while the old scene's camera is still closing.
void test_waits_for_earlier_capture() {
    auto world = std::make_shared<World>();
    world->samples = {make_sample({linear(join({kRow0, kRow1}))})};
    TestService service(platform_for(world));
    const auto hold_gate = [&world](std::atomic<bool>& held) {
        return std::thread([&world, &held]() {
            std::lock_guard lock(world->process.gate);
            held = true;
            std::this_thread::sleep_for(300ms);
        });
    };
    std::atomic<bool> listing{};
    auto first = hold_gate(listing);
    wait_until([&listing]() { return listing.load(); }, "The gate was not taken.");
    CHECK(service.begin_enumeration());
    wait_until([&service]() { return service.catalog().state != CatalogState::in_progress; },
        "Listing did not finish.");
    first.join();
    const auto catalog = service.catalog();
    CHECK(catalog.state == CatalogState::ready);

    std::atomic<bool> starting{};
    auto second = hold_gate(starting);
    wait_until([&starting]() { return starting.load(); }, "The gate was not taken.");
    const auto started = service.start(catalog.devices.front().token);
    CHECK(started);
    wait_until([&service]() { return service.take_latest().has_value(); }, "Start did not wait.");
    second.join();
    CHECK(service.stop(*started.value).succeeded);
    wait_for_state(service, CaptureState::idle, "Session did not stop.");

    // Stop must end the wait early, without an error and without opening the camera.
    const auto sources = world->sources.load();
    std::unique_lock lock(world->process.gate);
    const auto waiting = service.start(catalog.devices.front().token);
    CHECK(waiting);
    std::this_thread::sleep_for(50ms);
    CHECK(service.stop(*waiting.value).succeeded);
    wait_for_state(service, CaptureState::idle, "Stop did not end the wait.");
    CHECK_EQ(world->sources.load(), sources);
}

// An unplugged camera reports ERROR, and its source may already have shut itself down.
void test_unplugged_camera() {
    auto world = std::make_shared<World>();
    const auto sample = make_sample({linear(join({kRow0, kRow1}))});
    world->samples = {sample, sample};
    world->flags[0] = MF_SOURCE_READERF_ERROR;
    world->source_shutdown_result = MF_E_SHUTDOWN;
    TestService service(platform_for(world));
    CHECK(!capture_one(world, service).has_value()); // Also requires a clean Error and balance.
    CHECK(service.snapshot().cleanup_confirmed);
    CHECK_EQ(world->source_shutdowns.load(), 1);
    CHECK_EQ(world->flushes.load(), 0);
    CHECK(capture_one(world, service).has_value()); // A retry works.
}

void test_mf_shutdown_failure() {
    auto world = std::make_shared<World>();
    TestService service(platform_for(world));
    const auto id = start_service(service);
    wait_until([&world]() { return world->reads != 0; }, "The first read was not issued.");
    world->mf_shutdown_result = E_FAIL;
    CHECK(service.stop(id).succeeded);
    wait_until([&service]() { return service.snapshot().native_code != 0; },
        "MFShutdown failure was not reported.");
    check_unconfirmed(service);
    CHECK_EQ(world->co_balance.load(), 0);
    CHECK_EQ(world->startups.load(), world->shutdowns.load());

    auto catalog_world = std::make_shared<World>();
    catalog_world->mf_shutdown_result = E_FAIL;
    TestService catalog_service(platform_for(catalog_world));
    const auto failed = enumerate_devices(catalog_service);
    CHECK(failed.state == CatalogState::failed);
    CHECK(!failed.status.cleanup_confirmed);
    CHECK_EQ(catalog_world->co_balance.load(), 0);
    const auto refused = catalog_service.begin_enumeration();
    CHECK(!refused);
    CHECK(!refused.status.message.empty());
    CHECK_EQ(catalog_world->startups.load(), 1);
}

void test_owner_thread_only() {
    auto world = std::make_shared<World>();
    world->samples = {make_sample({linear(join({kRow0, kRow1}))})};
    TestService service(platform_for(world));
    const auto catalog = enumerate_devices(service);
    {
        std::lock_guard lock(world->gate);
        CHECK_EQ(world->native_threads.size(), 1U);
        CHECK(!world->native_threads.contains(std::this_thread::get_id()));
        world->native_threads.clear();
    }
    const auto started = service.start(catalog.devices.front().token);
    CHECK(started);
    wait_until([&world]() { return world->reads == 2; }, "Second read was not issued.");
    CHECK(service.stop(*started.value).succeeded);
    wait_for_state(service, CaptureState::idle, "Session did not stop.");
    std::lock_guard lock(world->gate);
    CHECK_EQ(world->native_threads.size(), 1U);
    CHECK(!world->native_threads.contains(std::this_thread::get_id()));
}

// ---- YUV formats ----

const std::vector<BYTE> kYuy2Row{0x51, 0x5A, 0x91, 0xF0}; // Two pixels
const std::vector<BYTE> kNv12{100, 100, 100, 100, 100, 160};

std::vector<std::byte> bytes(std::initializer_list<int> values) {
    std::vector<std::byte> result;
    for (const int value : values) {
        result.push_back(static_cast<std::byte>(value));
    }
    return result;
}

FakeMode mode_of(const GUID& subtype, UINT32 width = 2, UINT32 height = 2,
                 UINT32 numerator = 30, UINT32 denominator = 1) {
    return FakeMode{subtype, width, height, numerator, denominator};
}

// Expected pixels come from the separately tested portable converter.
std::vector<std::byte> converted(
    YuvFormat format, const std::vector<BYTE>& data, YuvMatrix matrix, YuvRange range,
    ChromaSiting horizontal = ChromaSiting::cosited) {
    ColorSpec color;
    color.matrix.value = matrix;
    color.range.value = range;
    color.horizontal_siting.value = horizontal;
    color.vertical_siting.value = ChromaSiting::centred;
    const auto layout = make_packed_yuv_layout(
        format, reinterpret_cast<const std::byte*>(data.data()), data.size(), 2, 2);
    CHECK(layout);
    const auto frame = convert_yuv_to_rgba8(layout.value, color, ChromaMode::linear);
    CHECK(frame);
    return frame.value->pixels;
}

void test_yuv_frames() {
    // One fixed vector from the design, so this test does not rely only on the converter.
    const auto yuy2 = join({kYuy2Row, kYuy2Row});
    const auto yuy2_pixels = converted(YuvFormat::yuy2, yuy2, YuvMatrix::bt601, YuvRange::limited);
    const auto red_row = bytes({0xFE, 0x00, 0x00, 0xFF, 0xFF, 0x4A, 0x4A, 0xFF});
    CHECK(std::equal(red_row.begin(), red_row.end(), yuy2_pixels.begin()));
    const auto nv12_pixels = converted(YuvFormat::nv12, kNv12, YuvMatrix::bt601, YuvRange::limited);

    struct Case {
        const char* name;
        GUID subtype;
        std::vector<std::shared_ptr<BufferRecord>> buffers;
        const std::vector<std::byte>* expected;
    };
    auto nv12_surface = surface(std::vector<BYTE>(26, 0xEE), 8, 0);
    nv12_surface->packed = kNv12;
    auto short_nv12 = linear(kNv12);
    short_nv12->current = 5;
    auto long_nv12 = linear(join({kNv12, {0xEE}}));
    auto wrong_length = surface(std::vector<BYTE>(26, 0xEE), 8, 0);
    wrong_length->packed = kNv12;
    wrong_length->packed_length = 26;
    auto failed_copy = surface(std::vector<BYTE>(26, 0xEE), 8, 0);
    failed_copy->packed = kNv12;
    failed_copy->fail_copy = true;
    const std::vector<Case> cases{
        {"YUY2 linear", MFVideoFormat_YUY2, {linear(yuy2)}, &yuy2_pixels},
        {"YUY2 surface", MFVideoFormat_YUY2,
            {surface(join({kYuy2Row, kPadding, kYuy2Row}), 8, 0)}, &yuy2_pixels},
        {"YUY2 two buffers", MFVideoFormat_YUY2, {linear(kYuy2Row), linear(kYuy2Row)}, &yuy2_pixels},
        {"YUY2 short", MFVideoFormat_YUY2, {linear(kYuy2Row)}, nullptr},
        {"YUY2 bottom-up", MFVideoFormat_YUY2,
            {surface(join({kYuy2Row, kPadding, kYuy2Row}), -8, 8)}, nullptr},
        {"NV12 linear", MFVideoFormat_NV12, {linear(kNv12)}, &nv12_pixels},
        {"NV12 linear short", MFVideoFormat_NV12, {short_nv12}, nullptr},
        {"NV12 linear long", MFVideoFormat_NV12, {long_nv12}, nullptr},
        {"NV12 surface with padding row", MFVideoFormat_NV12, {nv12_surface}, &nv12_pixels},
        {"NV12 surface wrong length", MFVideoFormat_NV12, {wrong_length}, nullptr},
        {"NV12 surface failed copy", MFVideoFormat_NV12, {failed_copy}, nullptr}};
    for (const auto& item : cases) {
        auto world = std::make_shared<World>();
        world->modes = {mode_of(item.subtype)};
        ComPtr<IMFSample> sample = make_sample({});
        for (const auto& record : item.buffers) {
            ComPtr<IMFMediaBuffer> buffer;
            buffer.Attach(static_cast<IMFMediaBuffer*>(new FakeBuffer(record)));
            CHECK(SUCCEEDED(sample->AddBuffer(buffer.Get())));
        }
        world->samples = {sample};
        TestService service(platform_for(world));
        std::optional<CaptureFormat> format;
        const auto frame = capture_one(world, service, {}, &format);
        bool ok = frame.has_value() == (item.expected != nullptr);
        ok = ok && (!frame || frame->frame.pixels == *item.expected);
        for (const auto& record : item.buffers) {
            ok = ok && record->locks == record->unlocks;
        }
        if (frame) {
            ok = ok && format && format->color &&
                format->color->matrix.origin == ValueOrigin::assumed;
        }
        if (!ok) {
            throw TestFailure(std::string("Unexpected YUV result: ") + item.name + " " +
                service.snapshot().message);
        }
    }
    CHECK_EQ(nv12_surface->locks.load(), 0);
}

void test_declared_stride() {
    const auto yuy2 = MFVideoFormat_YUY2;
    const auto packed = join({kYuy2Row, kYuy2Row});
    const auto padded = join({kYuy2Row, kPadding, kYuy2Row});
    const auto short_padded = std::vector<BYTE>(padded.begin(), padded.end() - 1);
    const auto yuy2_pixels = converted(YuvFormat::yuy2, packed, YuvMatrix::bt601, YuvRange::limited);
    const auto nv12_pixels = converted(YuvFormat::nv12, kNv12, YuvMatrix::bt601, YuvRange::limited);
    struct Case {
        const char* name;
        GUID subtype;
        LONG stride;
        std::vector<BYTE> data;
        const std::vector<std::byte>* expected;
    };
    for (const auto& item : {
             Case{"YUY2 packed", yuy2, 4, packed, &yuy2_pixels},
             Case{"YUY2 padded", yuy2, 8, padded, &yuy2_pixels},
             Case{"YUY2 padded, last row padded too", yuy2, 8, join({padded, kPadding}), &yuy2_pixels},
             Case{"YUY2 one byte short", yuy2, 8, short_padded, nullptr},
             Case{"YUY2 stride too small", yuy2, 2, packed, nullptr},
             Case{"YUY2 bottom-up", yuy2, -4, packed, nullptr},
             Case{"NV12 packed", MFVideoFormat_NV12, 2, kNv12, &nv12_pixels},
             Case{"NV12 padded", MFVideoFormat_NV12, 4, std::vector<BYTE>(12, 100), nullptr}}) {
        auto world = std::make_shared<World>();
        world->modes = {mode_of(item.subtype)};
        world->set_stride(item.stride);
        const auto record = linear(item.data);
        world->samples = {make_sample({record})};
        TestService service(platform_for(world));
        const auto frame = capture_one(world, service);
        const auto message = service.snapshot().message;
        const bool ok = item.expected != nullptr
            ? frame && frame->frame.pixels == *item.expected
            // The reason must name the declared and the expected row size.
            : !frame && message.find("declares " + std::to_string(item.stride) + " bytes") !=
                    std::string::npos &&
                message.find(IsEqualGUID(item.subtype, yuy2) ? "4 were expected" : "2 were expected") !=
                    std::string::npos;
        if (!ok || record->locks != record->unlocks) {
            throw TestFailure(std::string("Unexpected stride result: ") + item.name + " " + message);
        }
    }
}

void test_mode_order() {
    // Same list as the worked order in the design, in a scrambled native order.
    auto world = std::make_shared<World>();
    const auto yuy2 = MFVideoFormat_YUY2;
    const auto mjpeg = MFVideoFormat_MJPG;
    const auto rgb = MFVideoFormat_RGB32;
    world->modes = {
        mode_of(mjpeg, 1280, 720), mode_of(mjpeg, 640, 480), mode_of(yuy2, 640, 480, 30000, 1001),
        mode_of(rgb, 640, 480, 120), mode_of(yuy2, 640, 480, 60), mode_of(yuy2, 640, 480, 15),
        mode_of(rgb, 640, 480, 0), mode_of(yuy2, 640, 480), mode_of(MFVideoFormat_NV12, 640, 480, 25),
        mode_of(yuy2, 800, 600), mode_of(yuy2, 1024, 576), mode_of(yuy2, 1024, 768),
        mode_of(yuy2, 320, 240), mode_of(yuy2, 640, 360), mode_of(mjpeg, 1920, 1080),
        mode_of(MFVideoFormat_I420, 640, 480)};
    world->refuse_outputs = true;
    TestService service(platform_for(world));
    CHECK(!capture_one(world, service).has_value());
    auto tried = world->selected;
    tried.erase(std::unique(tried.begin(), tried.end()), tried.end()); // MJPEG tries two outputs
    CHECK(tried == (std::vector<std::size_t>{7, 2, 1, 8, 4, 5, 3, 6, 9, 10, 11, 0, 14, 13, 12}));
    const auto message = service.snapshot().message;
    CHECK(message.find("format is not supported") != std::string::npos);
    CHECK(message.size() < 600U);
    CHECK(world->attributes_valid.load());
}

void test_mjpeg_outputs() {
    const auto yuy2 = join({kYuy2Row, kYuy2Row});
    for (const bool has_yuy2 : {true, false}) {
        auto world = std::make_shared<World>();
        world->modes = {mode_of(MFVideoFormat_MJPG)};
        world->decoder_attributes = {{&MF_MT_INTERLACE_MODE, 7U}, {&MF_MT_VIDEO_NOMINAL_RANGE, 1U}};
        if (!has_yuy2) {
            world->decoder_outputs = {MFVideoFormat_NV12};
        }
        auto sample = make_sample({linear(has_yuy2 ? yuy2 : kNv12)});
        sample->SetUINT32(MFSampleExtension_Interlaced, FALSE);
        world->samples = {sample};
        TestService service(platform_for(world));
        std::optional<CaptureFormat> format;
        const auto frame = capture_one(world, service, {}, &format);
        CHECK(frame.has_value());
        CHECK(format->mode.format == CameraFormat::mjpeg);
        CHECK(format->delivered == (has_yuy2 ? CameraFormat::yuy2 : CameraFormat::nv12));
        CHECK(format->color->source == YuvSource::mjpeg_decoder);
        CHECK(format->color->range.value == YuvRange::full);
        CHECK(format->color->range.origin == ValueOrigin::declared);
        CHECK(format->color->matrix.origin == ValueOrigin::assumed);
        CHECK(frame->frame.pixels == converted(
            has_yuy2 ? YuvFormat::yuy2 : YuvFormat::nv12, has_yuy2 ? yuy2 : kNv12,
            YuvMatrix::bt601, YuvRange::full, ChromaSiting::centred));
    }
    auto world = std::make_shared<World>();
    world->modes = {mode_of(MFVideoFormat_MJPG)};
    world->decoder_outputs.clear();
    TestService service(platform_for(world));
    CHECK(!capture_one(world, service).has_value());
    CHECK(service.snapshot().message.find("NV12 output refused") != std::string::npos);
}

void test_type_change_while_running() {
    struct Case {
        GUID subtype;
        std::vector<BYTE> before;
        std::vector<BYTE> after;
        Attributes change;
        std::vector<std::byte> expected;
    };
    const auto yuy2 = join({kYuy2Row, kYuy2Row});
    const std::vector<Case> cases{
        {MFVideoFormat_RGB32, join({kRow0, kRow1}), join({kRow0, kPadding, kRow1}),
            {{&MF_MT_DEFAULT_STRIDE, 12U}}, golden()},
        {MFVideoFormat_YUY2, yuy2, yuy2,
            {{&MF_MT_VIDEO_NOMINAL_RANGE, 1U}, {&MF_MT_YUV_MATRIX, 1U}},
            converted(YuvFormat::yuy2, yuy2, YuvMatrix::bt709, YuvRange::full)}};
    for (const auto& item : cases) {
        auto world = std::make_shared<World>();
        world->modes = {mode_of(item.subtype)};
        if (IsEqualGUID(item.subtype, MFVideoFormat_RGB32)) {
            world->set_stride(8);
        }
        world->samples = {make_sample({linear(item.before)}), make_sample({linear(item.after)}),
                          make_sample({linear(item.after)})};
        world->flags[1] = MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED;
        world->type_changes[1] = item.change;
        TestService service(platform_for(world));
        const auto id = start_service(service);
        wait_until([&world]() { return world->reads == 4; }, "Reads did not continue after the change.");
        const auto frame = service.take_latest();
        CHECK(frame.has_value());
        CHECK_EQ(frame->identity.sequence, 2);
        CHECK(frame->frame.pixels == item.expected);
        const auto format = service.snapshot().format;
        CHECK(format.has_value());
        CHECK(!format->color || format->color->matrix.value == YuvMatrix::bt709);
        CHECK(service.stop(id).succeeded);
        wait_for_state(service, CaptureState::idle, "Session did not stop.");
        check_balanced(*world);
    }
    // A change that cannot be converted stops the session with a reason.
    auto world = std::make_shared<World>();
    world->modes = {mode_of(MFVideoFormat_YUY2)};
    world->samples = {make_sample({linear(yuy2)}), make_sample({linear(yuy2)})};
    world->flags[1] = MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED;
    world->type_changes[1] = {{&MF_MT_YUV_MATRIX, 4U}};
    TestService service(platform_for(world));
    static_cast<void>(start_service(service));
    wait_for_state(service, CaptureState::error, "Unsupported change was accepted.");
    CHECK(service.snapshot().message.find("UnsupportedMatrix") != std::string::npos);
    check_balanced(*world);
}

void test_interlace_policy() {
    const auto yuy2 = join({kYuy2Row, kYuy2Row});
    for (int type = -1; type <= 7; ++type) {
        for (int attribute = -1; attribute <= 1; ++attribute) {
            for (const bool assume : {false, true}) {
                auto world = std::make_shared<World>();
                world->modes = {mode_of(MFVideoFormat_YUY2)};
                world->modes.front().attributes.clear();
                if (type >= 0) {
                    world->modes.front().attributes[&MF_MT_INTERLACE_MODE] = static_cast<UINT32>(type);
                }
                auto sample = make_sample({linear(yuy2)});
                if (attribute >= 0) {
                    sample->SetUINT32(MFSampleExtension_Interlaced, static_cast<UINT32>(attribute));
                }
                world->samples = {sample};
                const bool interlaced = type >= 3 && type <= 6;
                const bool known = attribute == 0 || (type == 2 && attribute != 1);
                CaptureOptions options;
                options.assume_progressive = assume;
                TestService service(platform_for(world));
                const auto frame = capture_one(world, service, options);
                if (frame.has_value() != (!interlaced && (known || assume))) {
                    throw TestFailure("Wrong interlace decision for type " + std::to_string(type) +
                        " attribute " + std::to_string(attribute));
                }
                if (!frame && !interlaced) {
                    CHECK(service.snapshot().message.find("assume progressive") != std::string::npos);
                }
            }
        }
    }
}

void test_metadata_mapping() {
    const auto describe_with = [](Attributes attributes, const GUID& subtype, CaptureOptions options = {}) {
        auto mode = mode_of(subtype);
        mode.attributes.insert(attributes.begin(), attributes.end());
        return describe_output(make_type(mode).Get(), camera_format(subtype), options);
    };
    const auto nv12 = MFVideoFormat_NV12;
    for (UINT32 value = 0; value <= 8; ++value) {
        const auto matrix = describe_with({{&MF_MT_YUV_MATRIX, value}}, nv12);
        CHECK_EQ(matrix.value.has_value(), value <= 2);
        if (matrix.value) {
            CHECK(matrix.value->color.matrix.value == (value == 1 ? YuvMatrix::bt709 : YuvMatrix::bt601));
            CHECK(matrix.value->color.matrix.origin ==
                  (value == 0 ? ValueOrigin::assumed : ValueOrigin::declared));
        }
        const auto range = describe_with({{&MF_MT_VIDEO_NOMINAL_RANGE, value}}, nv12);
        CHECK_EQ(range.value.has_value(), value <= 2);
        if (range.value) {
            CHECK(range.value->color.range.value == (value == 1 ? YuvRange::full : YuvRange::limited));
        }
    }
    struct Siting { UINT32 value; bool ok; ChromaSiting horizontal; ChromaMode mode; };
    using enum ChromaSiting;
    for (const auto& item : {
             Siting{MFVideoChromaSubsampling_MPEG2, true, cosited, ChromaMode::linear},
             Siting{MFVideoChromaSubsampling_MPEG1, true, centred, ChromaMode::linear},
             Siting{MFVideoChromaSubsampling_Cosited, true, cosited, ChromaMode::replicate},
             Siting{MFVideoChromaSubsampling_DV_PAL, false, cosited, ChromaMode::linear},
             Siting{0x100U, false, cosited, ChromaMode::linear}}) {
        const auto result = describe_with({{&MF_MT_VIDEO_CHROMA_SITING, item.value}}, nv12);
        CHECK_EQ(result.value.has_value(), item.ok);
        if (result.value) {
            CHECK(result.value->color.horizontal_siting.value == item.horizontal);
            CHECK(result.value->color.horizontal_siting.origin == ValueOrigin::declared);
            CHECK(result.value->chroma_mode == item.mode);
        }
    }
    CaptureOptions options;
    options.color.matrix = MatrixOverride::bt709;
    options.chroma_mode = ChromaMode::replicate;
    const auto overridden = describe_with({}, nv12, options);
    CHECK(overridden.value->color.matrix.origin == ValueOrigin::user_override);
    CHECK(overridden.value->chroma_mode == ChromaMode::replicate);

    // Only a whole-frame display area is accepted.
    for (const LONG crop : {2L, 1L}) {
        const auto type = make_type(mode_of(MFVideoFormat_YUY2));
        MFVideoArea area{};
        area.Area.cx = 2;
        area.Area.cy = crop;
        type->SetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<const UINT8*>(&area), sizeof(area));
        CHECK_EQ(describe_output(type.Get(), CameraFormat::yuy2, {}).value.has_value(), crop == 2);
        CHECK_EQ(native_mode_problem(type.Get(), read_capture_mode(type.Get(), 0)).empty(), crop == 2);
    }
    CHECK(!native_mode_problem(make_type(mode_of(MFVideoFormat_YUY2, 3, 2)).Get(),
        CaptureMode{3, 2, 30, 1, CameraFormat::yuy2, 0}).empty());
    // RGB32 stride: declared, computed by Windows, or refused.
    CHECK(describe_with({}, MFVideoFormat_RGB32).value->stride.has_value());
    CHECK(!describe_with({{&MF_MT_DEFAULT_STRIDE, 4U}}, MFVideoFormat_RGB32).value);
}

} // namespace

int main(int argc, char** argv) {
    const std::array tests{
        TestCase{"MF.TC64.EnumerationOwnership", test_enumeration_ownership},
        TestCase{"MF.TC65.StreamSelectionAndIndex", test_stream_selection_and_actual_index},
        TestCase{"MF.TC66.UnsupportedOutput", test_unsupported_output_fails_visibly},
        TestCase{"MF.TC69.BorrowedAndOwnedReferences", test_borrowed_and_owned_references},
        TestCase{"MF.TC71.BufferLayouts", test_buffer_layouts},
        TestCase{"MF.TC92.MultipleBuffers", test_multiple_buffers},
        TestCase{"MF.TC93.UnlockFailure", test_unlock_failure_is_unconfirmed},
        TestCase{"MF.TC74.ReaderCreationFailure", test_reader_creation_failure},
        TestCase{"MF.TC74.SourceShutdownFailure", test_source_shutdown_failure},
        TestCase{"MF.TC74.UnpluggedCamera", test_unplugged_camera},
        TestCase{"MF.TC76.MfShutdownFailure", test_mf_shutdown_failure},
        TestCase{"MF.TC76.OwnerThread", test_owner_thread_only},
        TestCase{"MF.TC76.WaitsForEarlierCapture", test_waits_for_earlier_capture},
        TestCase{"MF.TC109.YuvFrames", test_yuv_frames},
        TestCase{"MF.TC100.DeclaredStride", test_declared_stride},
        TestCase{"MF.TC104.ModeOrder", test_mode_order},
        TestCase{"MF.TC105.MjpegOutputs", test_mjpeg_outputs},
        TestCase{"MF.TC106.TypeChange", test_type_change_while_running},
        TestCase{"MF.TC107.InterlacePolicy", test_interlace_policy},
        TestCase{"MF.TC103.MetadataMapping", test_metadata_mapping}
    };
    return run_tests(tests, argc, argv);
}
