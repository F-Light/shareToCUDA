#pragma once

// ============================================================================
// aim_dshow_sink.hpp
//
// Reusable DirectShow capture infrastructure (header-only).
//
// Extracted from the AIM project (HMDI_captrue/native_capture/
// obs_dshow_frame_pipe.cpp); keeps only what is needed to build a
// "capture card -> custom sink" DirectShow graph:
//   - video device enumeration and name matching
//   - IAMStreamConfig format selection (sets AvgTimePerFrame explicitly;
//     required for the GC573, whose default media type is usually 60fps)
//   - a custom IMemInputPin sink (SampleReceiver abstraction)
//
// No named-pipe / stdout protocol code is included, so this header can be
// included directly from a .cu or .cpp translation unit.
// See README.md and gc573_cuda_bridge.cu for usage.
// ============================================================================

#include <windows.h>
#include <dshow.h>
#include <dvdmedia.h>
#include <wrl/client.h>

#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#pragma comment(lib, "strmiids.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")

using Microsoft::WRL::ComPtr;

// Capture session parameters. Defaults match AVerMedia GC573 + center 320x320.
struct Args {
    std::wstring name_contains = L"AVerMedia";  // device-name substring (case-insensitive)
    long width = 2560;
    long height = 1440;
    long fps = 60;
    long crop_width = 320;
    long crop_height = 320;
    GUID subtype = MEDIASUBTYPE_NV12;  // GC573 official formats: NV12 / YUY2 / RGB24 / P010
};

// Throws on failure (this header is designed to be included by library code).
static void check(HRESULT hr, const char* what) {
    if (FAILED(hr)) {
        char message[256]{};
        std::snprintf(message, sizeof(message), "%s failed (HRESULT 0x%08lx)", what,
                      static_cast<unsigned long>(hr));
        throw std::runtime_error(message);
    }
}

static void free_media_type(AM_MEDIA_TYPE& mt) {
    if (mt.cbFormat && mt.pbFormat) {
        CoTaskMemFree(mt.pbFormat);
        mt.cbFormat = 0;
        mt.pbFormat = nullptr;
    }
    if (mt.pUnk) {
        mt.pUnk->Release();
        mt.pUnk = nullptr;
    }
}

static std::wstring guid_name(const GUID& guid) {
    if (guid == MEDIASUBTYPE_NV12) return L"NV12";
    if (guid == MEDIASUBTYPE_YUY2) return L"YUY2";
    if (guid == MEDIASUBTYPE_RGB24) return L"RGB24";
    if (guid == MEDIASUBTYPE_RGB32) return L"RGB32";
    if (guid == MEDIASUBTYPE_P010) return L"P010";
    wchar_t buffer[64]{};
    StringFromGUID2(guid, buffer, 64);
    return buffer;
}

static double fps_from_frame_interval(REFERENCE_TIME frame_time) {
    return frame_time ? 10000000.0 / static_cast<double>(frame_time) : 0.0;
}

static REFERENCE_TIME frame_interval_from_fps(long fps) {
    return static_cast<REFERENCE_TIME>(10000000.0 / static_cast<double>(fps) + 0.5);
}

static bool get_format_shape(const AM_MEDIA_TYPE* mt, long& width, long& height,
                             REFERENCE_TIME& frame_time) {
    if (!mt || !mt->pbFormat) return false;
    if (mt->formattype == FORMAT_VideoInfo && mt->cbFormat >= sizeof(VIDEOINFOHEADER)) {
        auto* vih = reinterpret_cast<VIDEOINFOHEADER*>(mt->pbFormat);
        width = vih->bmiHeader.biWidth;
        height = labs(vih->bmiHeader.biHeight);
        frame_time = vih->AvgTimePerFrame;
        return true;
    }
    if (mt->formattype == FORMAT_VideoInfo2 && mt->cbFormat >= sizeof(VIDEOINFOHEADER2)) {
        auto* vih = reinterpret_cast<VIDEOINFOHEADER2*>(mt->pbFormat);
        width = vih->bmiHeader.biWidth;
        height = labs(vih->bmiHeader.biHeight);
        frame_time = vih->AvgTimePerFrame;
        return true;
    }
    return false;
}

static bool type_matches(const AM_MEDIA_TYPE* mt, const VIDEO_STREAM_CONFIG_CAPS* caps,
                         const Args& args) {
    if (!mt || mt->majortype != MEDIATYPE_Video || mt->subtype != args.subtype) return false;
    long width = 0;
    long height = 0;
    REFERENCE_TIME frame_time = 0;
    if (!get_format_shape(mt, width, height, frame_time)) return false;
    double default_fps = fps_from_frame_interval(frame_time);
    double min_fps = caps ? fps_from_frame_interval(caps->MaxFrameInterval) : default_fps;
    double max_fps = caps ? fps_from_frame_interval(caps->MinFrameInterval) : default_fps;
    return width == args.width && height == args.height && args.fps >= min_fps - 1.0 &&
           args.fps <= max_fps + 1.0;
}

static void set_media_type_fps(AM_MEDIA_TYPE* mt, long fps) {
    if (!mt || !mt->pbFormat) return;
    REFERENCE_TIME interval = frame_interval_from_fps(fps);
    if (mt->formattype == FORMAT_VideoInfo && mt->cbFormat >= sizeof(VIDEOINFOHEADER)) {
        reinterpret_cast<VIDEOINFOHEADER*>(mt->pbFormat)->AvgTimePerFrame = interval;
    } else if (mt->formattype == FORMAT_VideoInfo2 && mt->cbFormat >= sizeof(VIDEOINFOHEADER2)) {
        reinterpret_cast<VIDEOINFOHEADER2*>(mt->pbFormat)->AvgTimePerFrame = interval;
    }
}

// Scans IAMStreamConfig capabilities for a width x height @ fps + subtype match.
// The GC573's default media type is usually 60fps, so AvgTimePerFrame must be
// set explicitly via set_media_type_fps.
static AM_MEDIA_TYPE* select_format(IAMStreamConfig* config, const Args& args) {
    int count = 0;
    int size = 0;
    check(config->GetNumberOfCapabilities(&count, &size), "GetNumberOfCapabilities");
    std::vector<BYTE> caps(static_cast<size_t>(size));
    for (int i = 0; i < count; ++i) {
        AM_MEDIA_TYPE* mt = nullptr;
        HRESULT hr = config->GetStreamCaps(i, &mt, caps.data());
        if (FAILED(hr) || !mt) continue;
        auto* video_caps = reinterpret_cast<VIDEO_STREAM_CONFIG_CAPS*>(caps.data());
        if (type_matches(mt, video_caps, args)) {
            set_media_type_fps(mt, args.fps);
            return mt;
        }
        free_media_type(*mt);
        CoTaskMemFree(mt);
    }
    return nullptr;
}

struct Device {
    std::wstring name;
    ComPtr<IMoniker> moniker;
};

static std::vector<Device> enumerate_devices() {
    ComPtr<ICreateDevEnum> dev_enum;
    check(CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER,
                           IID_PPV_ARGS(&dev_enum)),
          "CoCreateInstance SystemDeviceEnum");
    ComPtr<IEnumMoniker> enum_moniker;
    check(dev_enum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &enum_moniker, 0),
          "CreateClassEnumerator video");

    std::vector<Device> devices;
    ComPtr<IMoniker> moniker;
    while (enum_moniker->Next(1, &moniker, nullptr) == S_OK) {
        ComPtr<IPropertyBag> bag;
        std::wstring name = L"(unknown)";
        if (SUCCEEDED(moniker->BindToStorage(nullptr, nullptr, IID_PPV_ARGS(&bag)))) {
            VARIANT value;
            VariantInit(&value);
            if (SUCCEEDED(bag->Read(L"FriendlyName", &value, nullptr)) && value.vt == VT_BSTR) {
                name = value.bstrVal;
            }
            VariantClear(&value);
        }
        devices.push_back({name, moniker});
        moniker.Reset();
    }
    return devices;
}

static bool name_contains_ci(const std::wstring& name, const std::wstring& query) {
    std::wstring lower_name = name;
    std::wstring lower_query = query;
    for (auto& ch : lower_name) ch = static_cast<wchar_t>(towlower(ch));
    for (auto& ch : lower_query) ch = static_cast<wchar_t>(towlower(ch));
    return lower_name.find(lower_query) != std::wstring::npos;
}

static ComPtr<IBaseFilter> bind_device_filter(const Args& args) {
    auto devices = enumerate_devices();
    for (const auto& device : devices) {
        if (!name_contains_ci(device.name, args.name_contains)) continue;
        ComPtr<IBaseFilter> filter;
        check(device.moniker->BindToObject(nullptr, nullptr, IID_PPV_ARGS(&filter)),
              "BindToObject capture filter");
        std::wcerr << L"Selected device: " << device.name << L"\n";
        return filter;
    }
    if (name_contains_ci(args.name_contains, L"AVerMedia")) {
        for (const auto& device : devices) {
            if (!name_contains_ci(device.name, L"AVerMedia")) continue;
            ComPtr<IBaseFilter> filter;
            check(device.moniker->BindToObject(nullptr, nullptr, IID_PPV_ARGS(&filter)),
                  "BindToObject capture filter");
            std::wcerr << L"Selected device by AVerMedia fallback: " << device.name << L"\n";
            return filter;
        }
    }
    char name_utf8[256]{};
    WideCharToMultiByte(CP_UTF8, 0, args.name_contains.c_str(), -1, name_utf8,
                        static_cast<int>(sizeof(name_utf8)), nullptr, nullptr);
    throw std::runtime_error(std::string("No matching DirectShow video device for name: ") +
                             name_utf8);
}

// Sample receiver abstraction: the DirectShow callback hands IMediaSample
// instances to the implementing class.
class SampleReceiver {
public:
    virtual ~SampleReceiver() = default;
    virtual HRESULT Receive(IMediaSample* sample) = 0;
};

class CaptureSinkFilter;

// Custom input pin: implements IMemInputPin and forwards samples to a
// SampleReceiver. No downstream allocator is provided; the GC573 uses its own
// read-only buffer pool (visible through NotifyAllocator).
class CaptureSinkPin final : public IPin, public IMemInputPin {
public:
    CaptureSinkPin(CaptureSinkFilter* filter, SampleReceiver* writer, const GUID& major,
                   const GUID& subtype)
        : filter_(filter), writer_(writer), expected_major_(major), expected_subtype_(subtype) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IPin) {
            *ppv = static_cast<IPin*>(this);
        } else if (riid == IID_IMemInputPin) {
            *ppv = static_cast<IMemInputPin*>(this);
        } else {
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs_); }

    ULONG STDMETHODCALLTYPE Release() override {
        ULONG value = InterlockedDecrement(&refs_);
        if (!value) delete this;
        return value;
    }

    HRESULT STDMETHODCALLTYPE Connect(IPin*, const AM_MEDIA_TYPE*) override { return E_NOTIMPL; }

    HRESULT STDMETHODCALLTYPE ReceiveConnection(IPin* connector, const AM_MEDIA_TYPE* mt) override {
        if (!connector || !mt) return E_POINTER;
        if (connected_) return VFW_E_ALREADY_CONNECTED;
        if (QueryAccept(mt) != S_OK) return VFW_E_TYPE_NOT_ACCEPTED;
        connected_ = connector;
        connected_->AddRef();
        copy_media_type(mt);
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Disconnect() override {
        if (!connected_) return S_FALSE;
        connected_->Release();
        connected_ = nullptr;
        clear_media_type();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE ConnectedTo(IPin** pin) override {
        if (!pin) return E_POINTER;
        if (!connected_) return VFW_E_NOT_CONNECTED;
        *pin = connected_;
        connected_->AddRef();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE ConnectionMediaType(AM_MEDIA_TYPE* mt) override {
        if (!mt) return E_POINTER;
        if (!connected_) return VFW_E_NOT_CONNECTED;
        std::memset(mt, 0, sizeof(*mt));
        mt->majortype = media_type_.majortype;
        mt->subtype = media_type_.subtype;
        mt->formattype = media_type_.formattype;
        mt->bFixedSizeSamples = media_type_.bFixedSizeSamples;
        mt->bTemporalCompression = media_type_.bTemporalCompression;
        mt->lSampleSize = media_type_.lSampleSize;
        mt->cbFormat = media_type_.cbFormat;
        if (media_type_.cbFormat && media_type_.pbFormat) {
            mt->pbFormat = static_cast<BYTE*>(CoTaskMemAlloc(media_type_.cbFormat));
            if (!mt->pbFormat) return E_OUTOFMEMORY;
            std::memcpy(mt->pbFormat, media_type_.pbFormat, media_type_.cbFormat);
        }
        if (media_type_.pUnk) {
            mt->pUnk = media_type_.pUnk;
            mt->pUnk->AddRef();
        }
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE QueryPinInfo(PIN_INFO* info) override;

    HRESULT STDMETHODCALLTYPE QueryDirection(PIN_DIRECTION* dir) override {
        if (!dir) return E_POINTER;
        *dir = PINDIR_INPUT;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE QueryId(LPWSTR* id) override {
        if (!id) return E_POINTER;
        const wchar_t name[] = L"OBSStyleCaptureSink";
        *id = static_cast<LPWSTR>(CoTaskMemAlloc(sizeof(name)));
        if (!*id) return E_OUTOFMEMORY;
        std::memcpy(*id, name, sizeof(name));
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE QueryAccept(const AM_MEDIA_TYPE* mt) override {
        if (!mt) return E_POINTER;
        if (mt->majortype != expected_major_ || mt->subtype != expected_subtype_) return S_FALSE;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE EnumMediaTypes(IEnumMediaTypes**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE QueryInternalConnections(IPin**, ULONG*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE EndOfStream() override { return S_OK; }
    HRESULT STDMETHODCALLTYPE BeginFlush() override {
        flushing_ = true;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE EndFlush() override {
        flushing_ = false;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE NewSegment(REFERENCE_TIME, REFERENCE_TIME, double) override {
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetAllocator(IMemAllocator** allocator) override {
        if (!allocator) return E_POINTER;
        *allocator = nullptr;
        return VFW_E_NO_ALLOCATOR;
    }

    HRESULT STDMETHODCALLTYPE NotifyAllocator(IMemAllocator* allocator, BOOL read_only) override {
        if (!allocator) return E_POINTER;
        notified_allocator_ = allocator;
        allocator_read_only_ = read_only != FALSE;
        std::wcerr << L"ALLOCATOR NotifyAllocator read_only="
                   << (allocator_read_only_ ? L"yes" : L"no");
        ALLOCATOR_PROPERTIES properties{};
        HRESULT properties_result = allocator->GetProperties(&properties);
        if (SUCCEEDED(properties_result)) {
            std::wcerr << L" buffers=" << properties.cBuffers << L" bytes=" << properties.cbBuffer
                       << L" align=" << properties.cbAlign << L" prefix=" << properties.cbPrefix;
        } else {
            std::wcerr << L" properties_hr=0x" << std::hex << properties_result << std::dec;
        }
        std::wcerr << L"\n";
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE GetAllocatorRequirements(ALLOCATOR_PROPERTIES*) override {
        return E_NOTIMPL;
    }

    HRESULT STDMETHODCALLTYPE Receive(IMediaSample* sample) override {
        if (flushing_) return S_FALSE;
        return writer_ ? writer_->Receive(sample) : S_OK;
    }

    HRESULT STDMETHODCALLTYPE ReceiveMultiple(IMediaSample** samples, long count,
                                              long* processed) override {
        if (flushing_) return S_FALSE;
        long done = 0;
        for (long i = 0; i < count; ++i) {
            if (samples[i]) {
                Receive(samples[i]);
                ++done;
            }
        }
        if (processed) *processed = done;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE ReceiveCanBlock() override { return S_FALSE; }

private:
    void clear_media_type() {
        if (media_type_.cbFormat && media_type_.pbFormat) {
            CoTaskMemFree(media_type_.pbFormat);
        }
        if (media_type_.pUnk) {
            media_type_.pUnk->Release();
        }
        std::memset(&media_type_, 0, sizeof(media_type_));
    }

    void copy_media_type(const AM_MEDIA_TYPE* mt) {
        clear_media_type();
        media_type_ = *mt;
        media_type_.pbFormat = nullptr;
        media_type_.pUnk = nullptr;
        if (mt->cbFormat && mt->pbFormat) {
            media_type_.pbFormat = static_cast<BYTE*>(CoTaskMemAlloc(mt->cbFormat));
            if (media_type_.pbFormat) std::memcpy(media_type_.pbFormat, mt->pbFormat, mt->cbFormat);
        }
        if (mt->pUnk) {
            media_type_.pUnk = mt->pUnk;
            media_type_.pUnk->AddRef();
        }
    }

    volatile LONG refs_ = 1;
    CaptureSinkFilter* filter_ = nullptr;
    SampleReceiver* writer_ = nullptr;
    GUID expected_major_{};
    GUID expected_subtype_{};
    IPin* connected_ = nullptr;
    AM_MEDIA_TYPE media_type_{};
    volatile bool flushing_ = false;
    ComPtr<IMemAllocator> notified_allocator_;
    bool allocator_read_only_ = false;
};

class CaptureEnumPins final : public IEnumPins {
public:
    explicit CaptureEnumPins(CaptureSinkPin* pin) : pin_(pin) {
        if (pin_) pin_->AddRef();
    }

    ~CaptureEnumPins() {
        if (pin_) pin_->Release();
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IEnumPins) {
            *ppv = static_cast<IEnumPins*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs_); }

    ULONG STDMETHODCALLTYPE Release() override {
        ULONG value = InterlockedDecrement(&refs_);
        if (!value) delete this;
        return value;
    }

    HRESULT STDMETHODCALLTYPE Next(ULONG count, IPin** pins, ULONG* fetched) override {
        if (!pins) return E_POINTER;
        ULONG out = 0;
        if (count > 0 && index_ == 0 && pin_) {
            pins[0] = pin_;
            pins[0]->AddRef();
            index_ = 1;
            out = 1;
        }
        if (fetched) *fetched = out;
        return out == count ? S_OK : S_FALSE;
    }

    HRESULT STDMETHODCALLTYPE Skip(ULONG count) override {
        index_ += count;
        return index_ <= 1 ? S_OK : S_FALSE;
    }

    HRESULT STDMETHODCALLTYPE Reset() override {
        index_ = 0;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Clone(IEnumPins** out) override {
        if (!out) return E_POINTER;
        *out = new CaptureEnumPins(pin_);
        if (!*out) return E_OUTOFMEMORY;
        return S_OK;
    }

private:
    volatile LONG refs_ = 1;
    CaptureSinkPin* pin_ = nullptr;
    ULONG index_ = 0;
};

class CaptureSinkFilter final : public IBaseFilter, public IAMFilterMiscFlags {
public:
    CaptureSinkFilter(SampleReceiver* writer, const GUID& major, const GUID& subtype)
        : pin_(new CaptureSinkPin(this, writer, major, subtype)) {}

    ~CaptureSinkFilter() {
        if (pin_) pin_->Release();
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == IID_IUnknown || riid == IID_IPersist || riid == IID_IMediaFilter ||
            riid == IID_IBaseFilter) {
            *ppv = static_cast<IBaseFilter*>(this);
        } else if (riid == IID_IAMFilterMiscFlags) {
            *ppv = static_cast<IAMFilterMiscFlags*>(this);
        } else {
            *ppv = nullptr;
            return E_NOINTERFACE;
        }
        AddRef();
        return S_OK;
    }

    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs_); }

    ULONG STDMETHODCALLTYPE Release() override {
        ULONG value = InterlockedDecrement(&refs_);
        if (!value) delete this;
        return value;
    }

    HRESULT STDMETHODCALLTYPE GetClassID(CLSID*) override { return E_NOTIMPL; }

    HRESULT STDMETHODCALLTYPE GetState(DWORD, FILTER_STATE* state) override {
        if (!state) return E_POINTER;
        *state = state_;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE SetSyncSource(IReferenceClock*) override { return S_OK; }

    HRESULT STDMETHODCALLTYPE GetSyncSource(IReferenceClock** clock) override {
        if (!clock) return E_POINTER;
        *clock = nullptr;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE Stop() override {
        state_ = State_Stopped;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Pause() override {
        state_ = State_Paused;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Run(REFERENCE_TIME) override {
        state_ = State_Running;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE EnumPins(IEnumPins** out) override {
        if (!out) return E_POINTER;
        *out = new CaptureEnumPins(pin_);
        if (!*out) return E_OUTOFMEMORY;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE FindPin(LPCWSTR id, IPin** out) override {
        if (!out) return E_POINTER;
        if (!id || wcscmp(id, L"OBSStyleCaptureSink") != 0) {
            *out = nullptr;
            return VFW_E_NOT_FOUND;
        }
        *out = pin_;
        pin_->AddRef();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE QueryFilterInfo(FILTER_INFO* info) override {
        if (!info) return E_POINTER;
        const wchar_t name[] = L"OBS Style Capture Sink";
        std::memset(info, 0, sizeof(*info));
        std::memcpy(info->achName, name, sizeof(name));
        info->pGraph = graph_;
        if (graph_) graph_->AddRef();
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE JoinFilterGraph(IFilterGraph* graph, LPCWSTR) override {
        graph_ = graph;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE QueryVendorInfo(LPWSTR*) override { return E_NOTIMPL; }
    ULONG STDMETHODCALLTYPE GetMiscFlags() override { return AM_FILTER_MISC_FLAGS_IS_RENDERER; }

private:
    volatile LONG refs_ = 1;
    FILTER_STATE state_ = State_Stopped;
    IFilterGraph* graph_ = nullptr;
    CaptureSinkPin* pin_ = nullptr;
};

HRESULT STDMETHODCALLTYPE CaptureSinkPin::QueryPinInfo(PIN_INFO* info) {
    if (!info) return E_POINTER;
    const wchar_t name[] = L"OBS Style Capture Pin";
    std::memset(info, 0, sizeof(*info));
    std::memcpy(info->achName, name, sizeof(name));
    info->dir = PINDIR_INPUT;
    info->pFilter = reinterpret_cast<IBaseFilter*>(filter_);
    if (info->pFilter) info->pFilter->AddRef();
    return S_OK;
}
