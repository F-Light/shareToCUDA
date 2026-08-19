// dshow_enum.cpp
//
// DirectShow 视频采集设备/格式枚举小工具。
//
// 用途：
//   在没有 GC573 的机器上，检查 GC553G2 等采集卡是否：
//     - 被 Windows DirectShow 识别
//     - 暴露 NV12 / YUY2 / MJPG 等格式
//     - 支持目标分辨率/帧率（如 1920x1080@144）
//
// 编译（在 VS Developer PowerShell 中）：
//   cl /EHsc /O2 /MT dshow_enum.cpp
//
// 运行：
//   dshow_enum.exe                 # 枚举全部视频采集设备
//   dshow_enum.exe GC553           # 只详细枚举名字含 GC553 的设备
//
// 不需要 CUDA，不需要采集卡驱动 SDK，只要 Windows SDK 的 DirectShow 头文件。

#include <windows.h>
#include <dshow.h>
#include <dvdmedia.h>
#include <wrl/client.h>

#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

#pragma comment(lib, "strmiids.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")

using Microsoft::WRL::ComPtr;

namespace {

std::wstring guid_name(const GUID& guid) {
    if (guid == MEDIASUBTYPE_NV12) return L"NV12";
    if (guid == MEDIASUBTYPE_YUY2) return L"YUY2";
    if (guid == MEDIASUBTYPE_RGB24) return L"RGB24";
    if (guid == MEDIASUBTYPE_RGB32) return L"RGB32";
    if (guid == MEDIASUBTYPE_P010) return L"P010";
    if (guid == MEDIASUBTYPE_MJPG) return L"MJPG";
    if (guid == MEDIASUBTYPE_UYVY) return L"UYVY";
    if (guid == MEDIASUBTYPE_YV12) return L"YV12";
    if (guid == MEDIASUBTYPE_IYUV) return L"IYUV";
    if (guid == MEDIASUBTYPE_ARGB32) return L"ARGB32";
    wchar_t buffer[64]{};
    StringFromGUID2(guid, buffer, 64);
    return buffer;
}

double fps_from_frame_interval(REFERENCE_TIME t) {
    return t ? 10000000.0 / static_cast<double>(t) : 0.0;
}

bool get_format_shape(const AM_MEDIA_TYPE* mt, long& width, long& height,
                      REFERENCE_TIME& frame_time) {
    if (!mt || !mt->pbFormat) return false;
    if (mt->formattype == FORMAT_VideoInfo && mt->cbFormat >= sizeof(VIDEOINFOHEADER)) {
        const auto* vih = reinterpret_cast<const VIDEOINFOHEADER*>(mt->pbFormat);
        width = vih->bmiHeader.biWidth;
        height = labs(vih->bmiHeader.biHeight);
        frame_time = vih->AvgTimePerFrame;
        return true;
    }
    if (mt->formattype == FORMAT_VideoInfo2 && mt->cbFormat >= sizeof(VIDEOINFOHEADER2)) {
        const auto* vih = reinterpret_cast<const VIDEOINFOHEADER2*>(mt->pbFormat);
        width = vih->bmiHeader.biWidth;
        height = labs(vih->bmiHeader.biHeight);
        frame_time = vih->AvgTimePerFrame;
        return true;
    }
    return false;
}

void free_media_type(AM_MEDIA_TYPE& mt) {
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

std::wstring lower(const std::wstring& s) {
    std::wstring out = s;
    for (auto& ch : out) ch = static_cast<wchar_t>(towlower(ch));
    return out;
}

void print_media_type(const AM_MEDIA_TYPE* mt) {
    if (!mt) {
        std::wprintf(L"    (null media type)\n");
        return;
    }
    long w = 0, h = 0;
    REFERENCE_TIME ft = 0;
    bool has_shape = get_format_shape(mt, w, h, ft);
    std::wstring major = (mt->majortype == MEDIATYPE_Video) ? L"Video" : L"?";
    std::wprintf(L"    major=%ls subtype=%ls", major.c_str(), guid_name(mt->subtype).c_str());
    if (has_shape) {
        std::wprintf(L" %ldx%ld fps=%.6g", w, h, fps_from_frame_interval(ft));
    }
    if (mt->formattype == FORMAT_VideoInfo) std::wprintf(L" fmt=VideoInfo");
    else if (mt->formattype == FORMAT_VideoInfo2) std::wprintf(L" fmt=VideoInfo2");
    std::wprintf(L" sample=%lu\n", mt->lSampleSize);
}

void print_stream_config(IAMStreamConfig* config, const wchar_t* pin_name,
                         const std::wstring& subtype_filter) {
    if (!config) return;
    std::wprintf(L"  [%ls]\n", pin_name);

    AM_MEDIA_TYPE* current = nullptr;
    HRESULT hr = config->GetFormat(&current);
    if (SUCCEEDED(hr) && current) {
        std::wprintf(L"    Current format:\n");
        print_media_type(current);
        free_media_type(*current);
        CoTaskMemFree(current);
    } else {
        std::wprintf(L"    GetFormat failed: 0x%08lx\n", static_cast<unsigned long>(hr));
    }

    int count = 0, size = 0;
    hr = config->GetNumberOfCapabilities(&count, &size);
    if (FAILED(hr) || count <= 0) {
        std::wprintf(L"    GetNumberOfCapabilities failed: 0x%08lx\n",
                     static_cast<unsigned long>(hr));
        return;
    }
    std::wprintf(L"    Capabilities: %d", count);
    if (!subtype_filter.empty()) {
        std::wprintf(L" (filtered by subtype \"%ls\")", subtype_filter.c_str());
    }
    std::wprintf(L"\n");

    std::vector<BYTE> caps(static_cast<size_t>(size));
    int printed = 0;
    for (int i = 0; i < count; ++i) {
        AM_MEDIA_TYPE* mt = nullptr;
        hr = config->GetStreamCaps(i, &mt, caps.data());
        if (FAILED(hr) || !mt) {
            std::wprintf(L"    [%d] GetStreamCaps failed: 0x%08lx\n", i,
                         static_cast<unsigned long>(hr));
            continue;
        }

        if (!subtype_filter.empty()) {
            std::wstring sub = lower(guid_name(mt->subtype));
            if (sub.find(lower(subtype_filter)) == std::wstring::npos) {
                free_media_type(*mt);
                CoTaskMemFree(mt);
                continue;
            }
        }

        std::wprintf(L"    [%d] ", i);
        print_media_type(mt);
        ++printed;

        if (size >= static_cast<int>(sizeof(VIDEO_STREAM_CONFIG_CAPS))) {
            const auto* vc = reinterpret_cast<const VIDEO_STREAM_CONFIG_CAPS*>(caps.data());
            double min_fps = fps_from_frame_interval(vc->MaxFrameInterval);
            double max_fps = fps_from_frame_interval(vc->MinFrameInterval);
            std::wprintf(L"        fps_range=%.6g..%.6g size_range=%ldx%ld..%ldx%ld\n",
                         min_fps, max_fps,
                         vc->MinOutputSize.cx, vc->MinOutputSize.cy,
                         vc->MaxOutputSize.cx, vc->MaxOutputSize.cy);
        }
        free_media_type(*mt);
        CoTaskMemFree(mt);
    }
    if (!subtype_filter.empty()) {
        std::wprintf(L"    (matched %d capability/capabilities)\n", printed);
    }
}

void enumerate_all(const std::wstring& filter, const std::wstring& subtype_filter) {
    ComPtr<ICreateDevEnum> dev_enum;
    HRESULT hr = CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&dev_enum));
    if (FAILED(hr)) {
        std::wprintf(L"CoCreateInstance SystemDeviceEnum failed: 0x%08lx\n",
                     static_cast<unsigned long>(hr));
        return;
    }

    ComPtr<IEnumMoniker> enum_moniker;
    hr = dev_enum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &enum_moniker, 0);
    if (FAILED(hr) || !enum_moniker) {
        std::wprintf(L"No video input device enumerator (hr=0x%08lx).\n",
                     static_cast<unsigned long>(hr));
        return;
    }

    std::vector<ComPtr<IMoniker>> monikers;
    ComPtr<IMoniker> moniker;
    while (enum_moniker->Next(1, &moniker, nullptr) == S_OK) {
        monikers.push_back(moniker);
        moniker.Reset();
    }

    std::wprintf(L"Found %zu DirectShow video capture device(s):\n\n", monikers.size());
    for (size_t i = 0; i < monikers.size(); ++i) {
        ComPtr<IPropertyBag> bag;
        std::wstring name = L"(unknown)";
        if (SUCCEEDED(monikers[i]->BindToStorage(nullptr, nullptr, IID_PPV_ARGS(&bag)))) {
            VARIANT value;
            VariantInit(&value);
            if (SUCCEEDED(bag->Read(L"FriendlyName", &value, nullptr)) && value.vt == VT_BSTR) {
                name = value.bstrVal;
            }
            VariantClear(&value);
        }

        std::wprintf(L"[%zu] %ls\n", i, name.c_str());

        // 如果没有过滤条件，或名字匹配，就详细枚举格式。
        bool detail = filter.empty() || lower(name).find(lower(filter)) != std::wstring::npos;
        if (!detail) {
            std::wprintf(L"    (skipped detail; use filter \"%ls\")\n\n", filter.c_str());
            continue;
        }

        ComPtr<IBaseFilter> filter_obj;
        hr = monikers[i]->BindToObject(nullptr, nullptr, IID_PPV_ARGS(&filter_obj));
        if (FAILED(hr)) {
            std::wprintf(L"    BindToObject failed: 0x%08lx\n\n", static_cast<unsigned long>(hr));
            continue;
        }

        ComPtr<ICaptureGraphBuilder2> builder;
        hr = CoCreateInstance(CLSID_CaptureGraphBuilder2, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(&builder));
        if (FAILED(hr)) {
            std::wprintf(L"    Create CaptureGraphBuilder2 failed: 0x%08lx\n\n",
                         static_cast<unsigned long>(hr));
            continue;
        }

        ComPtr<IAMStreamConfig> config;
        hr = builder->FindInterface(&PIN_CATEGORY_CAPTURE, &MEDIATYPE_Video,
                                    filter_obj.Get(), IID_PPV_ARGS(&config));
        if (SUCCEEDED(hr) && config) {
            print_stream_config(config.Get(), L"CAPTURE", subtype_filter);
        } else {
            config.Reset();
            hr = builder->FindInterface(&PIN_CATEGORY_PREVIEW, &MEDIATYPE_Video,
                                        filter_obj.Get(), IID_PPV_ARGS(&config));
            if (SUCCEEDED(hr) && config) {
                print_stream_config(config.Get(), L"PREVIEW", subtype_filter);
            } else {
                std::wprintf(L"    No IAMStreamConfig found (capture/preview).\n");
            }
        }

        std::wprintf(L"\n");
    }
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);

    bool no_pause = false;
    std::wstring filter;
    std::wstring subtype_filter;
    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        if (arg == L"--no-pause") {
            no_pause = true;
        } else if (filter.empty()) {
            filter = arg;
        } else if (subtype_filter.empty()) {
            subtype_filter = arg;
        }
    }

    HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) {
        std::wprintf(L"CoInitializeEx failed: 0x%08lx\n", static_cast<unsigned long>(hr));
        return 1;
    }

    std::wprintf(L"=== DirectShow Video Capture Device Enum ===\n");
    std::wprintf(L"Device filter: %ls\n", filter.empty() ? L"(all)" : filter.c_str());
    std::wprintf(L"Subtype filter: %ls\n\n", subtype_filter.empty() ? L"(all)" : subtype_filter.c_str());

    enumerate_all(filter, subtype_filter);

    CoUninitialize();

    if (!no_pause) {
        std::wprintf(L"\n按回车键退出...\n");
        std::fflush(stdout);
        getchar();
    }
    return 0;
}
