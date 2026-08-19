// capture_analyzer.cpp
//
// Capture-side analyzer for end-to-end latency.
//
// It opens the GC553G2/GC573 bridge (640x640 ROI), copies each frame back to
// CPU, decodes the binary Unix-microsecond timecode displayed by
// source_clock.exe, and compares it against the capture_qpc converted to UTC
// on this machine.
//
// For cross-machine use, run NTP sync first (see sync_ntp.ps1). For local
// loopback testing, both sides share the same clock automatically.
//
// Build:
//   cl /nologo /utf-8 /EHsc /O2 /MT capture_analyzer.cpp
//
// Run:
//   capture_analyzer.exe --device-name "Live Gamer" --fps 240 --crop-size 640x640 --seconds 5

#include "e2e_sync.h"  // winsock2.h must come before windows.h
#include <windows.h>
#include <dshow.h>
#include <dvdmedia.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <iostream>
#include <numeric>
#include <string>
#include <vector>

#include "latency_codec.h"
#include "firewall_guard.h"
#include "e2e_sync.h"

#pragma comment(lib, "strmiids.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")

using Microsoft::WRL::ComPtr;

namespace {

typedef void* (__stdcall* CreateFn)(const wchar_t*, int, int, int, int, int);
typedef int (__stdcall* LaunchFn)(void*, void*, int, int, void*, std::uint64_t*, std::uint64_t*);
typedef std::uint64_t (__stdcall* ReceivedFn)(void*);
typedef int (__stdcall* WaitFn)(void*, std::uint32_t);
typedef std::uint32_t (__stdcall* RegisteredFn)(void*);
typedef const char* (__stdcall* LastErrorFn)();
typedef void (__stdcall* DestroyFn)(void*);

typedef int (__cdecl* CudaMallocFn)(void**, size_t);
typedef int (__cdecl* CudaFreeFn)(void*);
typedef int (__cdecl* CudaMemcpyFn)(void*, const void*, size_t, int);
typedef int (__cdecl* CudaStreamSynchronizeFn)(void*);

std::wstring module_dir() {
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring full(path);
    auto pos = full.find_last_of(L"\\/");
    if (pos != std::wstring::npos) full.resize(pos);
    return full;
}

std::wstring default_dll_path() {
    const std::wstring dir = module_dir();
    const std::wstring candidates[] = {
        dir + L"\\..\\..\\bin\\gc573_cuda_bridge.dll",
        dir + L"\\..\\bin\\gc573_cuda_bridge.dll",
        L"bin\\gc573_cuda_bridge.dll",
        L"gc573_cuda_bridge.dll",
    };
    for (const auto& c : candidates) {
        if (GetFileAttributesW(c.c_str()) != INVALID_FILE_ATTRIBUTES) return c;
    }
    return candidates[0];
}

bool parse_size(const std::wstring& s, int& w, int& h) {
    auto x = s.find(L'x');
    if (x == std::wstring::npos) return false;
    w = _wtoi(s.substr(0, x).c_str());
    h = _wtoi(s.substr(x + 1).c_str());
    return w > 0 && h > 0;
}

std::string last_error_text(LastErrorFn fn) {
    const char* s = fn ? fn() : nullptr;
    return s ? std::string(s) : std::string("(null)");
}

// ---------------------------------------------------------------------------
// DirectShow 设备枚举（集成 dshow_enum 功能，启动时可选择采集设备）
// ---------------------------------------------------------------------------
struct VideoDevice {
    std::wstring name;
    ComPtr<IMoniker> moniker;
};

std::vector<VideoDevice> enumerate_video_devices() {
    std::vector<VideoDevice> devices;
    ComPtr<ICreateDevEnum> dev_enum;
    HRESULT hr = CoCreateInstance(CLSID_SystemDeviceEnum, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&dev_enum));
    if (FAILED(hr)) return devices;

    ComPtr<IEnumMoniker> enum_moniker;
    hr = dev_enum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory, &enum_moniker, 0);
    if (FAILED(hr) || !enum_moniker) return devices;

    ComPtr<IMoniker> moniker;
    while (enum_moniker->Next(1, &moniker, nullptr) == S_OK) {
        std::wstring name = L"(unknown)";
        ComPtr<IPropertyBag> bag;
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

std::wstring subtype_name(const GUID& guid) {
    if (guid == MEDIASUBTYPE_NV12) return L"NV12";
    if (guid == MEDIASUBTYPE_YUY2) return L"YUY2";
    if (guid == MEDIASUBTYPE_RGB24) return L"RGB24";
    if (guid == MEDIASUBTYPE_MJPG) return L"MJPG";
    if (guid == MEDIASUBTYPE_P010) return L"P010";
    wchar_t buffer[64]{};
    StringFromGUID2(guid, buffer, 64);
    return buffer;
}

bool media_type_shape(const AM_MEDIA_TYPE* mt, long& w, long& h, REFERENCE_TIME& frame_time) {
    if (!mt || !mt->pbFormat) return false;
    if (mt->formattype == FORMAT_VideoInfo && mt->cbFormat >= sizeof(VIDEOINFOHEADER)) {
        const auto* v = reinterpret_cast<const VIDEOINFOHEADER*>(mt->pbFormat);
        w = v->bmiHeader.biWidth;
        h = labs(v->bmiHeader.biHeight);
        frame_time = v->AvgTimePerFrame;
        return true;
    }
    if (mt->formattype == FORMAT_VideoInfo2 && mt->cbFormat >= sizeof(VIDEOINFOHEADER2)) {
        const auto* v = reinterpret_cast<const VIDEOINFOHEADER2*>(mt->pbFormat);
        w = v->bmiHeader.biWidth;
        h = labs(v->bmiHeader.biHeight);
        frame_time = v->AvgTimePerFrame;
        return true;
    }
    return false;
}

double fps_from_frame_time(REFERENCE_TIME t) {
    return t ? 10000000.0 / static_cast<double>(t) : 0.0;
}

void free_media_type(AM_MEDIA_TYPE& mt) {
    if (mt.cbFormat && mt.pbFormat) {
        CoTaskMemFree(mt.pbFormat);
        mt.pbFormat = nullptr;
        mt.cbFormat = 0;
    }
    if (mt.pUnk) {
        mt.pUnk->Release();
        mt.pUnk = nullptr;
    }
}

void print_device_capabilities(const VideoDevice& device) {
    ComPtr<IBaseFilter> filter;
    if (FAILED(device.moniker->BindToObject(nullptr, nullptr, IID_PPV_ARGS(&filter)))) return;

    ComPtr<ICaptureGraphBuilder2> builder;
    if (FAILED(CoCreateInstance(CLSID_CaptureGraphBuilder2, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&builder)))) return;

    ComPtr<IAMStreamConfig> config;
    HRESULT hr = builder->FindInterface(&PIN_CATEGORY_CAPTURE, &MEDIATYPE_Video,
                                        filter.Get(), IID_PPV_ARGS(&config));
    if (FAILED(hr) || !config) {
        config.Reset();
        hr = builder->FindInterface(&PIN_CATEGORY_PREVIEW, &MEDIATYPE_Video,
                                    filter.Get(), IID_PPV_ARGS(&config));
    }
    if (!config) {
        std::printf("    （未能读取格式能力）\n");
        return;
    }

    int count = 0, size = 0;
    if (FAILED(config->GetNumberOfCapabilities(&count, &size)) || count <= 0) {
        std::printf("    （没有可用的格式能力）\n");
        return;
    }

    std::vector<BYTE> caps(static_cast<size_t>(size));
    int nv12_count = 0;
    for (int i = 0; i < count; ++i) {
        AM_MEDIA_TYPE* mt = nullptr;
        if (FAILED(config->GetStreamCaps(i, &mt, caps.data())) || !mt) continue;

        const bool is_nv12 = mt->subtype == MEDIASUBTYPE_NV12;
        if (is_nv12) ++nv12_count;

        long w = 0, h = 0;
        REFERENCE_TIME ft = 0;
        if (media_type_shape(mt, w, h, ft)) {
            if (is_nv12) {
                std::wprintf(L"    NV12  %ldx%ld  %.6g fps\n", w, h, fps_from_frame_time(ft));
            }
        }
        free_media_type(*mt);
        CoTaskMemFree(mt);
    }
    if (nv12_count == 0) {
        std::printf("    （注意：该设备没有发现 NV12 格式，当前采集桥无法使用）\n");
    }
}

void print_stats_us(const char* name, const std::vector<double>& values_us) {
    if (values_us.empty()) {
        std::printf("  %-24s n/a\n", name);
        return;
    }
    std::vector<double> sorted = values_us;
    std::sort(sorted.begin(), sorted.end());
    double sum = 0;
    for (double v : sorted) sum += v;
    const double min = sorted.front();
    const double max = sorted.back();
    const double median = sorted[sorted.size() / 2];
    const double p95 = sorted[static_cast<size_t>(sorted.size() * 0.95)];
    const double mean = sum / sorted.size();
    std::printf("  %-24s n=%6zu  min=%8.1f  median=%8.1f  p95=%8.1f  max=%8.1f  mean=%8.1f us\n",
                name, sorted.size(), min, median, p95, max, mean);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);

    std::wstring device_name = L"Live Gamer";
    std::wstring source_size = L"1920x1080";
    std::wstring crop_size = L"640x640";
    int fps = 240;
    double seconds = 5.0;
    bool mapped = false;
    double clock_offset_us = 0.0;
    bool manual_offset_set = false;
    bool no_pause = false;
    bool device_explicit = false;
    std::wstring dll_path;

    for (int i = 1; i < argc; ++i) {
        std::wstring arg = argv[i];
        auto next = [&]() -> std::wstring {
            if (i + 1 < argc) return argv[++i];
            return L"";
        };
        if (arg == L"--device-name") {
            device_name = next();
            device_explicit = true;
        } else if (arg == L"--source-size") source_size = next();
        else if (arg == L"--crop-size") crop_size = next();
        else if (arg == L"--fps") fps = _wtoi(next().c_str());
        else if (arg == L"--seconds") seconds = _wtof(next().c_str());
        else if (arg == L"--dll") dll_path = next();
        else if (arg == L"--mapped") mapped = true;
        else if (arg == L"--clock-offset-us") {
            clock_offset_us = _wtof(next().c_str());
            manual_offset_set = true;
        } else if (arg == L"--no-pause") {
            no_pause = true;
        } else {
            std::fwprintf(stderr, L"Unknown option: %ls\n", arg.c_str());
            return 2;
        }
    }

    // 启动时选择采集设备（集成 dshow_enum 功能）。
    bool com_initialized = false;
    {
        const HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        com_initialized = SUCCEEDED(com_hr) || com_hr == RPC_E_CHANGED_MODE;
    }

    if (!device_explicit) {
        const std::vector<VideoDevice> devices = enumerate_video_devices();
        if (devices.empty()) {
            std::printf("未找到 DirectShow 视频设备，继续使用默认设备名: %ls\n", device_name.c_str());
        } else {
            std::printf("检测到 %zu 个视频采集设备:\n\n", devices.size());
            for (size_t i = 0; i < devices.size(); ++i) {
                std::wprintf(L"  [%zu] %ls\n", i, devices[i].name.c_str());
            }
            std::printf("\n请输入设备编号（直接回车=0）: ");
            std::fflush(stdout);
            std::string input;
            size_t picked_index = 0;
            if (std::getline(std::cin, input) && !input.empty()) {
                int picked = std::atoi(input.c_str());
                if (picked < 0) picked = 0;
                if (picked >= static_cast<int>(devices.size())) {
                    picked = static_cast<int>(devices.size()) - 1;
                }
                picked_index = static_cast<size_t>(picked);
            }
            device_name = devices[picked_index].name;
            std::wprintf(L"\n已选择设备: %ls\n", device_name.c_str());
            print_device_capabilities(devices[picked_index]);
        }
    } else {
        std::wprintf(L"使用指定设备: %ls\n", device_name.c_str());
    }

    int src_w = 0, src_h = 0, crop_w = 0, crop_h = 0;
    if (!parse_size(source_size, src_w, src_h) || !parse_size(crop_size, crop_w, crop_h)) {
        std::fwprintf(stderr, L"Invalid size format, use WxH.\n");
        return 2;
    }

    HMODULE cudart = LoadLibraryW(L"cudart64_12.dll");
    if (!cudart) cudart = LoadLibraryW(L"cudart64_13.dll");
    if (!cudart) {
        const char* cuda_path = std::getenv("CUDA_PATH");
        if (cuda_path) {
            std::wstring full = std::wstring(cuda_path, cuda_path + strlen(cuda_path)) + L"\\bin\\cudart64_12.dll";
            cudart = LoadLibraryW(full.c_str());
        }
    }
    if (!cudart) {
        std::fprintf(stderr, "加载 CUDA 运行库失败（cudart64_12.dll / cudart64_13.dll）\n");
        return 1;
    }
    auto cudaMalloc = reinterpret_cast<CudaMallocFn>(GetProcAddress(cudart, "cudaMalloc"));
    auto cudaFree = reinterpret_cast<CudaFreeFn>(GetProcAddress(cudart, "cudaFree"));
    auto cudaMemcpy = reinterpret_cast<CudaMemcpyFn>(GetProcAddress(cudart, "cudaMemcpy"));
    auto cudaStreamSynchronize = reinterpret_cast<CudaStreamSynchronizeFn>(GetProcAddress(cudart, "cudaStreamSynchronize"));
    if (!cudaMalloc || !cudaFree || !cudaMemcpy || !cudaStreamSynchronize) {
        std::fprintf(stderr, "CUDA 运行库缺少必要的函数导出\n");
        return 1;
    }

    if (dll_path.empty()) dll_path = default_dll_path();
    HMODULE bridge = LoadLibraryW(dll_path.c_str());
    if (!bridge) {
        std::fwprintf(stderr, L"Failed to load bridge DLL: %ls\n", dll_path.c_str());
        return 1;
    }

    auto create = reinterpret_cast<CreateFn>(GetProcAddress(bridge, "aim_gc573_cuda_create"));
    auto launch = reinterpret_cast<LaunchFn>(GetProcAddress(bridge, "aim_gc573_cuda_launch_latest"));
    auto received = reinterpret_cast<ReceivedFn>(GetProcAddress(bridge, "aim_gc573_cuda_received"));
    auto wait = reinterpret_cast<WaitFn>(GetProcAddress(bridge, "aim_gc573_cuda_wait_latest"));
    auto registered = reinterpret_cast<RegisteredFn>(GetProcAddress(bridge, "aim_gc573_cuda_registered_buffers"));
    auto last_error = reinterpret_cast<LastErrorFn>(GetProcAddress(bridge, "aim_gc573_cuda_last_error"));
    auto destroy = reinterpret_cast<DestroyFn>(GetProcAddress(bridge, "aim_gc573_cuda_destroy"));

    if (!create || !launch || !received || !wait || !registered || !last_error || !destroy) {
        std::fprintf(stderr, "采集桥 DLL 导出函数不完整\n");
        return 1;
    }

    // 自动对时：监听源端上报的时钟偏移。
    e2e_sync::SyncServer sync_server;
    std::string sync_error;
    if (!sync_server.start(&sync_error)) {
        std::fprintf(stderr, "[对时] 服务器启动失败: %s\n", sync_error.c_str());
        if (!manual_offset_set) {
            std::printf("[对时] 将使用时钟偏移 0，除非提供 --clock-offset-us\n");
        }
    } else {
        std::printf("[对时] 正在监听 UDP 端口 %u，等待源端上报...\n",
                    static_cast<unsigned int>(e2e_sync::kPort));
    }

    void* handle = create(device_name.c_str(), src_w, src_h, fps, crop_w, crop_h);
    if (!handle) {
        std::fprintf(stderr, "采集桥创建失败: %s\n", last_error_text(last_error).c_str());
        return 1;
    }

    const size_t tensor_bytes = static_cast<size_t>(crop_w) * crop_h * 3 * 4;
    void* device_ptr = nullptr;
    if (cudaMalloc(&device_ptr, tensor_bytes) != 0) {
        std::fprintf(stderr, "CUDA 显存分配失败\n");
        destroy(handle);
        return 1;
    }
    std::vector<float> host(static_cast<size_t>(crop_w) * crop_h * 3);

    // QPC -> UTC calibration (same machine only; for cross-machine use NTP).
    LARGE_INTEGER qpc_freq{}, qpc_base{};
    FILETIME ft_base{};
    QueryPerformanceFrequency(&qpc_freq);
    QueryPerformanceCounter(&qpc_base);
    GetSystemTimePreciseAsFileTime(&ft_base);
    ULARGE_INTEGER ft_base_u{};
    ft_base_u.LowPart = ft_base.dwLowDateTime;
    ft_base_u.HighPart = ft_base.dwHighDateTime;

    auto qpc_to_unix_us = [&](std::uint64_t qpc) -> double {
        const double delta_ticks = static_cast<double>(qpc) - static_cast<double>(qpc_base.QuadPart);
        const double seconds = delta_ticks / static_cast<double>(qpc_freq.QuadPart);
        const double ft_now = static_cast<double>(ft_base_u.QuadPart) + seconds * 10000000.0;
        return (ft_now - static_cast<double>(latency_codec::kEpochFileTime)) / 10.0;
    };

    std::printf("capture=%dx%d@%d crop=%dx%d mode=%s (e2e analyzer)\n",
                src_w, src_h, fps, crop_w, crop_h, mapped ? "mapped-direct" : "roi-copy");

    std::vector<double> delays_us;
    std::uint64_t launched = 0;
    std::uint64_t decoded = 0;
    std::uint64_t decode_fail = 0;
    bool failed = false;
    bool firewall_prompted = false;

    auto start = std::chrono::steady_clock::now();
    auto last_report = start;

    while (true) {
        double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        if (elapsed >= seconds) break;

        // 3 秒后仍未收到对时上报，检查并请求防火墙放行 UDP 45678。
        if (!firewall_prompted && !manual_offset_set && !sync_server.has_report() && elapsed > 3.0) {
            firewall_guard::ensure_rules(true, false);
            firewall_prompted = true;
        }

        int w = wait(handle, 1000);
        if (w < 0) {
            std::fprintf(stderr, "等待新帧失败: %s\n", last_error_text(last_error).c_str());
            failed = true;
            break;
        }
        if (w == 0) continue;

        std::uint64_t seq = 0, capture_qpc = 0;
        int r = launch(handle, device_ptr, 0, mapped ? 1 : 0, nullptr, &seq, &capture_qpc);
        if (r < 0) {
            std::fprintf(stderr, "帧转换失败: %s\n", last_error_text(last_error).c_str());
            failed = true;
            break;
        }
        if (r != 0) continue;

        ++launched;
        if (cudaMemcpy(host.data(), device_ptr, tensor_bytes, 2) != 0) {
            std::fprintf(stderr, "CUDA 回读失败\n");
            failed = true;
            break;
        }
        cudaStreamSynchronize(nullptr);

        std::uint64_t source_us = 0;
        if (latency_codec::decode(host.data(), crop_w, crop_h, &source_us)) {
            ++decoded;
            // Only collect latency samples once a clock offset is available,
            // otherwise early frames (offset=0) would pollute the statistics.
            if (manual_offset_set || sync_server.has_report()) {
                const double capture_us = qpc_to_unix_us(capture_qpc);
                const double active_offset =
                    manual_offset_set ? clock_offset_us : sync_server.offset_us();
                delays_us.push_back(capture_us - static_cast<double>(source_us) - active_offset);
            }
        } else {
            ++decode_fail;
        }

        auto now = std::chrono::steady_clock::now();
        if (std::chrono::duration<double>(now - last_report).count() >= 1.0) {
            const double el = std::chrono::duration<double>(now - start).count();
            std::printf("已运行=%.1fs 采集=%llu 解码=%llu 失败=%llu 回调=%llu 对时=%s 偏移=%.1f us\n",
                        el,
                        static_cast<unsigned long long>(launched),
                        static_cast<unsigned long long>(decoded),
                        static_cast<unsigned long long>(decode_fail),
                        static_cast<unsigned long long>(received(handle)),
                        manual_offset_set ? "手动" : (sync_server.has_report() ? "自动" : "等待中"),
                        manual_offset_set ? clock_offset_us : sync_server.offset_us());
            last_report = now;
        }
    }

    const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::printf("测试结束: 采集=%llu 解码=%llu 失败=%llu 回调=%llu%s\n\n",
                static_cast<unsigned long long>(launched),
                static_cast<unsigned long long>(decoded),
                static_cast<unsigned long long>(decode_fail),
                static_cast<unsigned long long>(received(handle)),
                failed ? " (出错)" : "");

    const double final_offset = manual_offset_set ? clock_offset_us : sync_server.offset_us();
    std::printf("端到端延迟（源端时间码 -> 采集端 QPC，时钟偏移=%.1f us）:\n",
                final_offset);
    print_stats_us("端到端延迟", delays_us);

    double median_ms = 0.0;
    if (!delays_us.empty()) {
        std::vector<double> sorted_delays = delays_us;
        std::sort(sorted_delays.begin(), sorted_delays.end());
        median_ms = sorted_delays[sorted_delays.size() / 2] / 1000.0;
        std::printf("\n中位延迟 = %.3f ms\n", median_ms);
    }

    // 双击运行时结果也写入报告文件。
    {
        std::wstring dir = module_dir();
        std::wstring report_path = dir + L"\\latency_result.txt";
        FILE* report = nullptr;
        if (_wfopen_s(&report, report_path.c_str(), L"wt") == 0 && report) {
            std::fprintf(report, "端到端延迟测试结果\n");
            std::fprintf(report, "capture=%dx%d@%d crop=%dx%d mode=%s\n",
                         src_w, src_h, fps, crop_w, crop_h, mapped ? "mapped-direct" : "roi-copy");
            std::fprintf(report, "clock_offset_us=%.1f sync=%s\n", final_offset,
                         manual_offset_set ? "manual" : (sync_server.has_report() ? "auto" : "none"));
            std::fprintf(report, "launched=%llu decoded=%llu fail=%llu\n",
                         static_cast<unsigned long long>(launched),
                         static_cast<unsigned long long>(decoded),
                         static_cast<unsigned long long>(decode_fail));
            std::fprintf(report, "median_ms=%.3f\n", median_ms);
            if (!delays_us.empty()) {
                std::vector<double> sorted = delays_us;
                std::sort(sorted.begin(), sorted.end());
                std::fprintf(report, "min_ms=%.3f p95_ms=%.3f max_ms=%.3f mean_ms=%.3f\n",
                             sorted.front() / 1000.0,
                             sorted[static_cast<size_t>(sorted.size() * 0.95)] / 1000.0,
                             sorted.back() / 1000.0,
                             (std::accumulate(sorted.begin(), sorted.end(), 0.0) / sorted.size()) / 1000.0);
            }
            std::fclose(report);
            std::printf("\n报告已保存到: %ls\n", report_path.c_str());
        }
    }

    destroy(handle);
    cudaFree(device_ptr);
    FreeLibrary(bridge);
    FreeLibrary(cudart);
    sync_server.stop();

    if (com_initialized) CoUninitialize();

    if (!no_pause) {
        std::printf("\n按回车键退出...");
        std::fflush(stdout);
        getchar();
    }

    return failed ? 1 : 0;
}
