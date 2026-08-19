// latency_test.cpp
//
// Measure GC553G2/GC573 bridge software latency:
//   capture_qpc (DirectShow callback) -> launch_latest -> GPU ready.
//
// It records:
//   frame_age        = before launch  - capture_qpc
//   cb_to_launch     = after launch   - capture_qpc
//   cb_to_gpu_ready  = after sync     - capture_qpc
//   launch_to_gpu    = after sync     - after launch
//
// Build:
//   cl /nologo /utf-8 /EHsc /O2 /MT latency_test.cpp
//
// Run:
//   latency_test.exe --device-name "Live Gamer" --fps 240 --crop-size 640x640 --seconds 5

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <string>
#include <vector>
#include <chrono>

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
        dir + L"\\..\\bin\\gc573_cuda_bridge.dll",
        dir + L"\\bin\\gc573_cuda_bridge.dll",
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

double qpc_to_ms(std::uint64_t ticks, double freq) {
    return static_cast<double>(ticks) * 1000.0 / freq;
}

void print_stats(const char* name, const std::vector<double>& values) {
    if (values.empty()) {
        std::printf("  %-24s n/a\n", name);
        return;
    }
    std::vector<double> sorted = values;
    std::sort(sorted.begin(), sorted.end());
    double sum = 0;
    for (double v : sorted) sum += v;
    double min = sorted.front();
    double max = sorted.back();
    double median = sorted[sorted.size() / 2];
    double p95 = sorted[static_cast<size_t>(sorted.size() * 0.95)];
    double mean = sum / sorted.size();
    std::printf("  %-24s n=%6zu  min=%7.3f  median=%7.3f  p95=%7.3f  max=%7.3f  mean=%7.3f ms\n",
                name, sorted.size(), min, median, p95, max, mean);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    std::wstring device_name = L"Live Gamer";
    std::wstring source_size = L"1920x1080";
    std::wstring crop_size = L"640x640";
    int fps = 240;
    double seconds = 5.0;
    bool mapped = false;
    std::wstring dll_path;

    for (int i = 1; i < argc; ++i) {
        std::wstring arg = argv[i];
        auto next = [&]() -> std::wstring {
            if (i + 1 < argc) return argv[++i];
            return L"";
        };
        if (arg == L"--device-name") device_name = next();
        else if (arg == L"--source-size") source_size = next();
        else if (arg == L"--crop-size") crop_size = next();
        else if (arg == L"--fps") fps = _wtoi(next().c_str());
        else if (arg == L"--seconds") seconds = _wtof(next().c_str());
        else if (arg == L"--dll") dll_path = next();
        else if (arg == L"--mapped") mapped = true;
        else {
            std::fwprintf(stderr, L"Unknown option: %ls\n", arg.c_str());
            return 2;
        }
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
        std::fprintf(stderr, "Failed to load cudart64_12.dll / cudart64_13.dll\n");
        return 1;
    }
    auto cudaMalloc = reinterpret_cast<CudaMallocFn>(GetProcAddress(cudart, "cudaMalloc"));
    auto cudaFree = reinterpret_cast<CudaFreeFn>(GetProcAddress(cudart, "cudaFree"));
    auto cudaStreamSynchronize = reinterpret_cast<CudaStreamSynchronizeFn>(GetProcAddress(cudart, "cudaStreamSynchronize"));
    if (!cudaMalloc || !cudaFree || !cudaStreamSynchronize) {
        std::fprintf(stderr, "cudaMalloc/cudaFree/cudaStreamSynchronize not found in cudart\n");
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
        std::fprintf(stderr, "Bridge DLL exports are incomplete\n");
        return 1;
    }

    void* handle = create(device_name.c_str(), src_w, src_h, fps, crop_w, crop_h);
    if (!handle) {
        std::fprintf(stderr, "aim_gc573_cuda_create failed: %s\n", last_error_text(last_error).c_str());
        return 1;
    }

    size_t tensor_bytes = static_cast<size_t>(crop_w) * crop_h * 3 * 4;
    void* device_ptr = nullptr;
    if (cudaMalloc(&device_ptr, tensor_bytes) != 0) {
        std::fprintf(stderr, "cudaMalloc failed\n");
        destroy(handle);
        return 1;
    }

    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    const double qpc_freq = static_cast<double>(freq.QuadPart);

    std::printf("capture=%dx%d@%d crop=%dx%d mode=%s (latency test)\n",
                src_w, src_h, fps, crop_w, crop_h, mapped ? "mapped-direct" : "roi-copy");

    std::vector<double> frame_age_ms;
    std::vector<double> cb_to_launch_ms;
    std::vector<double> cb_to_gpu_ms;
    std::vector<double> launch_to_gpu_ms;

    auto start = std::chrono::steady_clock::now();
    std::uint64_t launched = 0;
    bool failed = false;

    while (true) {
        double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        if (elapsed >= seconds) break;

        int w = wait(handle, 1000);
        if (w < 0) {
            std::fprintf(stderr, "wait_latest failed: %s\n", last_error_text(last_error).c_str());
            failed = true;
            break;
        }
        if (w == 0) continue;

        LARGE_INTEGER before_launch{}, after_launch{}, after_sync{};
        QueryPerformanceCounter(&before_launch);

        std::uint64_t seq = 0, capture_qpc = 0;
        int r = launch(handle, device_ptr, 0, mapped ? 1 : 0, nullptr, &seq, &capture_qpc);
        if (r < 0) {
            std::fprintf(stderr, "launch_latest failed: %s\n", last_error_text(last_error).c_str());
            failed = true;
            break;
        }
        QueryPerformanceCounter(&after_launch);

        cudaStreamSynchronize(nullptr);
        QueryPerformanceCounter(&after_sync);

        if (r == 0) {
            ++launched;
            const std::uint64_t before_ticks = static_cast<std::uint64_t>(before_launch.QuadPart);
            const std::uint64_t after_launch_ticks = static_cast<std::uint64_t>(after_launch.QuadPart);
            const std::uint64_t after_sync_ticks = static_cast<std::uint64_t>(after_sync.QuadPart);

            frame_age_ms.push_back(qpc_to_ms(before_ticks - capture_qpc, qpc_freq));
            cb_to_launch_ms.push_back(qpc_to_ms(after_launch_ticks - capture_qpc, qpc_freq));
            cb_to_gpu_ms.push_back(qpc_to_ms(after_sync_ticks - capture_qpc, qpc_freq));
            launch_to_gpu_ms.push_back(qpc_to_ms(after_sync_ticks - after_launch_ticks, qpc_freq));
        }
    }

    double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    std::printf("done: launched=%llu fps=%.1f callbacks=%llu registered=%u%s\n\n",
                static_cast<unsigned long long>(launched),
                launched / elapsed,
                static_cast<unsigned long long>(received(handle)),
                static_cast<unsigned int>(registered(handle)),
                failed ? " (failed)" : "");

    std::printf("Latency summary (ms):\n");
    print_stats("frame_age", frame_age_ms);
    print_stats("callback->launch", cb_to_launch_ms);
    print_stats("callback->gpu_ready", cb_to_gpu_ms);
    print_stats("launch->gpu_ready", launch_to_gpu_ms);

    destroy(handle);
    cudaFree(device_ptr);
    FreeLibrary(bridge);
    FreeLibrary(cudart);

    return failed ? 1 : 0;
}
