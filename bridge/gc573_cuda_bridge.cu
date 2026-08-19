// ============================================================================
// gc573_cuda_bridge.cu
//
// GC573 low-latency capture bridge: the capture card's NV12 source buffers
// are fed directly to CUDA (and can be fed on to TensorRT).
//
// How it works:
//   1. Open the GC573 via DirectShow and explicitly request an NV12 format
//      at width x height @ fps;
//   2. A custom IMemInputPin sink holds only a reference to the latest
//      IMediaSample; the callback never blocks the capture graph
//      (latest-frame semantics);
//   3. The GC573 uses a stable read-only buffer pool (4 buffers on this
//      machine); each source buffer is registered once with
//      cudaHostRegisterMapped to obtain a mappable device pointer;
//   4. Only the center-crop Y/UV ROI (320x320 -> 153,600 bytes) is copied to
//      device memory asynchronously (or, in mapped_direct mode, the kernel
//      reads the mapped memory directly); a fused kernel converts
//      NV12 -> RGB + normalization + NCHW straight into destination
//      (e.g. a TensorRT input binding);
//   5. A cudaEvent guarantees the IMediaSample is only released after the GPU
//      has finished reading it, so the source can safely recycle the buffer.
//
// No full CPU frame is produced and no Python/OpenCV frame staging occurs.
// Measured on this machine: about 143 FPS at 1920x1080@144 and a median of
// about 2.1 ms from callback to YOLO output.
//
// Build with build_gc573_cuda_bridge.ps1 (needs CUDA Toolkit 12.x + MSVC x64).
// Details: README.md
// ============================================================================

#include <cuda_fp16.h>
#include <cuda_runtime.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

#include "aim_dshow_sink.hpp"

namespace {

thread_local std::string g_last_error;

__device__ __forceinline__ float bridge_clamp_byte(float value) {
    return fminf(255.0f, fmaxf(0.0f, value));
}

template <typename Output>
__device__ __forceinline__ void bridge_store(Output* destination, int index, float value);

template <>
__device__ __forceinline__ void bridge_store<float>(float* destination, int index, float value) {
    destination[index] = value;
}

template <>
__device__ __forceinline__ void bridge_store<__half>(__half* destination, int index, float value) {
    destination[index] = __float2half_rn(value);
}

template <typename Output>
__global__ void bridge_nv12_to_rgb_nchw(
    const std::uint8_t* source,
    int width,
    int height,
    Output* destination) {
    const int x = static_cast<int>(blockIdx.x * blockDim.x + threadIdx.x);
    const int y = static_cast<int>(blockIdx.y * blockDim.y + threadIdx.y);
    if (x >= width || y >= height) return;

    const int pixel = y * width + x;
    const int uv_offset = width * height + (y >> 1) * width + (x & ~1);
    const float yy = static_cast<float>(source[pixel]) - 16.0f;
    const float uu = static_cast<float>(source[uv_offset]) - 128.0f;
    const float vv = static_cast<float>(source[uv_offset + 1]) - 128.0f;
    const float base = 1.16438356f * yy;
    const float red = bridge_clamp_byte(base + 1.59602678f * vv) * (1.0f / 255.0f);
    const float green = bridge_clamp_byte(base - 0.39176229f * uu - 0.81296764f * vv) * (1.0f / 255.0f);
    const float blue = bridge_clamp_byte(base + 2.01723214f * uu) * (1.0f / 255.0f);
    const int plane = width * height;
    bridge_store(destination, pixel, red);
    bridge_store(destination, plane + pixel, green);
    bridge_store(destination, plane * 2 + pixel, blue);
}

template <typename Output>
__global__ void bridge_nv12_crop_to_rgb_nchw(
    const std::uint8_t* source,
    int source_width,
    int source_height,
    int crop_x,
    int crop_y,
    int crop_width,
    int crop_height,
    Output* destination) {
    const int x = static_cast<int>(blockIdx.x * blockDim.x + threadIdx.x);
    const int y = static_cast<int>(blockIdx.y * blockDim.y + threadIdx.y);
    if (x >= crop_width || y >= crop_height) return;
    const int source_x = crop_x + x;
    const int source_y = crop_y + y;
    const int pixel = y * crop_width + x;
    const int y_index = source_y * source_width + source_x;
    const int uv_offset = source_width * source_height +
                          (source_y >> 1) * source_width + (source_x & ~1);
    const float yy = static_cast<float>(source[y_index]) - 16.0f;
    const float uu = static_cast<float>(source[uv_offset]) - 128.0f;
    const float vv = static_cast<float>(source[uv_offset + 1]) - 128.0f;
    const float base = 1.16438356f * yy;
    const float red = bridge_clamp_byte(base + 1.59602678f * vv) * (1.0f / 255.0f);
    const float green = bridge_clamp_byte(base - 0.39176229f * uu - 0.81296764f * vv) * (1.0f / 255.0f);
    const float blue = bridge_clamp_byte(base + 2.01723214f * uu) * (1.0f / 255.0f);
    const int plane = crop_width * crop_height;
    bridge_store(destination, pixel, red);
    bridge_store(destination, plane + pixel, green);
    bridge_store(destination, plane * 2 + pixel, blue);
}

static void throw_cuda(cudaError_t error, const char* operation) {
    if (error == cudaSuccess) return;
    throw std::runtime_error(
        std::string(operation) + " failed: " + cudaGetErrorName(error) + ": " + cudaGetErrorString(error));
}

class CudaLatestReceiver final : public SampleReceiver {
public:
    explicit CudaLatestReceiver(const Args& args)
        : source_width_(args.width),
          source_height_(args.height),
          crop_width_(args.crop_width),
          crop_height_(args.crop_height),
          crop_x_((args.width - args.crop_width) / 2),
          crop_y_((args.height - args.crop_height) / 2) {
        if (crop_width_ <= 0 || crop_height_ <= 0 || crop_x_ < 0 || crop_y_ < 0 ||
            (crop_width_ & 1) || (crop_height_ & 1) || (crop_x_ & 1) || (crop_y_ & 1)) {
            throw std::runtime_error("Invalid even NV12 crop dimensions");
        }
        compact_bytes_ = static_cast<size_t>(crop_width_) * crop_height_ * 3 / 2;
        throw_cuda(cudaMalloc(&compact_nv12_, compact_bytes_), "cudaMalloc compact NV12");

        // Reuse a small pool of CUDA events instead of creating/destroying one
        // per frame. This removes a significant per-frame host-side cost.
        constexpr int kEventPoolSize = 64;
        pending_.reserve(kEventPoolSize);
        for (int i = 0; i < kEventPoolSize; ++i) {
            cudaEvent_t event = nullptr;
            throw_cuda(cudaEventCreateWithFlags(&event, cudaEventDisableTiming),
                       "cudaEventCreate pool");
            all_events_.push_back(event);
            free_events_.push_back(event);
        }
    }

    ~CudaLatestReceiver() override {
        cudaDeviceSynchronize();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            latest_.Reset();
        }
        pending_.clear();
        for (cudaEvent_t event : all_events_) {
            cudaEventDestroy(event);
        }
        all_events_.clear();
        free_events_.clear();
        for (const RegisteredBuffer& buffer : registered_) {
            cudaHostUnregister(buffer.pointer);
        }
        if (compact_nv12_) cudaFree(compact_nv12_);
    }

    HRESULT Receive(IMediaSample* sample) override {
        if (!sample) return S_OK;
        ComPtr<IMediaSample> incoming(sample);
        LARGE_INTEGER counter{};
        QueryPerformanceCounter(&counter);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            latest_ = std::move(incoming);
            latest_sequence_ = received_.fetch_add(1, std::memory_order_relaxed) + 1;
            latest_qpc_ = static_cast<uint64_t>(counter.QuadPart);
        }
        frame_ready_.notify_one();
        return S_OK;
    }

    bool wait_latest(uint32_t timeout_ms) {
        std::unique_lock<std::mutex> lock(mutex_);
        return frame_ready_.wait_for(
            lock, std::chrono::milliseconds(timeout_ms), [&]() { return latest_ != nullptr; });
    }

    int launch_latest(
        void* destination,
        bool output_fp16,
        bool mapped_direct,
        cudaStream_t stream,
        uint64_t* sequence,
        uint64_t* capture_qpc) {
        reap_completed();

        ComPtr<IMediaSample> sample;
        uint64_t selected_sequence = 0;
        uint64_t selected_qpc = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!latest_) return 1;
            sample = std::move(latest_);
            selected_sequence = latest_sequence_;
            selected_qpc = latest_qpc_;
        }

        BYTE* source = nullptr;
        if (FAILED(sample->GetPointer(&source)) || !source) {
            throw std::runtime_error("IMediaSample::GetPointer failed");
        }
        const long length = sample->GetActualDataLength();
        const size_t required = static_cast<size_t>(source_width_) * source_height_ * 3 / 2;
        if (length < 0 || static_cast<size_t>(length) < required) {
            throw std::runtime_error("GC573 returned a short NV12 sample");
        }
        const std::uint8_t* mapped_source = ensure_registered(source, static_cast<size_t>(length));

        auto* compact = static_cast<std::uint8_t*>(compact_nv12_);
        const auto* y_source = source + static_cast<size_t>(crop_y_) * source_width_ + crop_x_;
        const auto* uv_source = source + static_cast<size_t>(source_width_) * source_height_ +
                                static_cast<size_t>(crop_y_ / 2) * source_width_ + crop_x_;
        const dim3 block(16, 16);
        const dim3 grid(
            static_cast<unsigned int>((crop_width_ + block.x - 1) / block.x),
            static_cast<unsigned int>((crop_height_ + block.y - 1) / block.y));
        if (mapped_direct && output_fp16) {
            bridge_nv12_crop_to_rgb_nchw<<<grid, block, 0, stream>>>(
                mapped_source, source_width_, source_height_, crop_x_, crop_y_, crop_width_, crop_height_,
                static_cast<__half*>(destination));
        } else if (mapped_direct) {
            bridge_nv12_crop_to_rgb_nchw<<<grid, block, 0, stream>>>(
                mapped_source, source_width_, source_height_, crop_x_, crop_y_, crop_width_, crop_height_,
                static_cast<float*>(destination));
        } else {
            throw_cuda(
                cudaMemcpy2DAsync(
                    compact, crop_width_, y_source, source_width_, crop_width_, crop_height_,
                    cudaMemcpyHostToDevice, stream),
                "cudaMemcpy2DAsync Y ROI");
            throw_cuda(
                cudaMemcpy2DAsync(
                    compact + static_cast<size_t>(crop_width_) * crop_height_, crop_width_,
                    uv_source, source_width_, crop_width_, crop_height_ / 2,
                    cudaMemcpyHostToDevice, stream),
                "cudaMemcpy2DAsync UV ROI");
            if (output_fp16) {
                bridge_nv12_to_rgb_nchw<<<grid, block, 0, stream>>>(
                    compact, crop_width_, crop_height_, static_cast<__half*>(destination));
            } else {
                bridge_nv12_to_rgb_nchw<<<grid, block, 0, stream>>>(
                    compact, crop_width_, crop_height_, static_cast<float*>(destination));
            }
        }
        throw_cuda(cudaPeekAtLastError(), "bridge NV12 preprocess kernel");

        cudaEvent_t event = nullptr;
        if (!free_events_.empty()) {
            event = free_events_.back();
            free_events_.pop_back();
        } else {
            // Pool exhausted (should be rare); create one on demand and track it.
            throw_cuda(cudaEventCreateWithFlags(&event, cudaEventDisableTiming), "cudaEventCreate");
            all_events_.push_back(event);
        }
        throw_cuda(cudaEventRecord(event, stream), "cudaEventRecord");

        PendingSample pending;
        pending.sample = std::move(sample);
        pending.event = event;
        pending_.push_back(std::move(pending));
        if (sequence) *sequence = selected_sequence;
        if (capture_qpc) *capture_qpc = selected_qpc;
        return 0;
    }

    uint64_t received() const { return received_.load(std::memory_order_relaxed); }
    size_t registered_count() const { return registered_.size(); }

private:
    struct RegisteredBuffer {
        void* pointer = nullptr;
        void* device_pointer = nullptr;
        size_t size = 0;
    };

    struct PendingSample {
        ComPtr<IMediaSample> sample;
        cudaEvent_t event = nullptr;

        PendingSample() = default;
        PendingSample(PendingSample&& other) noexcept
            : sample(std::move(other.sample)), event(other.event) {
            other.event = nullptr;
        }
        PendingSample& operator=(PendingSample&& other) noexcept {
            if (this != &other) {
                sample = std::move(other.sample);
                event = other.event;
                other.event = nullptr;
            }
            return *this;
        }
        PendingSample(const PendingSample&) = delete;
        PendingSample& operator=(const PendingSample&) = delete;
        ~PendingSample() = default;
    };

    const std::uint8_t* ensure_registered(void* pointer, size_t size) {
        auto found = std::find_if(registered_.begin(), registered_.end(),
                                  [&](const RegisteredBuffer& item) { return item.pointer == pointer; });
        if (found != registered_.end()) return static_cast<const std::uint8_t*>(found->device_pointer);
        throw_cuda(
            cudaHostRegister(pointer, size, cudaHostRegisterPortable | cudaHostRegisterMapped),
            "cudaHostRegister GC573 sample");
        void* device_pointer = nullptr;
        throw_cuda(cudaHostGetDevicePointer(&device_pointer, pointer, 0), "cudaHostGetDevicePointer GC573 sample");
        registered_.push_back({pointer, device_pointer, size});
        return static_cast<const std::uint8_t*>(device_pointer);
    }

    void reap_completed() {
        auto iterator = pending_.begin();
        while (iterator != pending_.end()) {
            cudaError_t status = cudaEventQuery(iterator->event);
            if (status == cudaErrorNotReady) {
                ++iterator;
                continue;
            }
            throw_cuda(status, "cudaEventQuery capture sample");
            free_events_.push_back(iterator->event);
            iterator = pending_.erase(iterator);
        }
    }

    long source_width_ = 0;
    long source_height_ = 0;
    long crop_width_ = 0;
    long crop_height_ = 0;
    long crop_x_ = 0;
    long crop_y_ = 0;
    size_t compact_bytes_ = 0;
    void* compact_nv12_ = nullptr;
    std::mutex mutex_;
    std::condition_variable frame_ready_;
    ComPtr<IMediaSample> latest_;
    uint64_t latest_sequence_ = 0;
    uint64_t latest_qpc_ = 0;
    std::atomic<uint64_t> received_{0};
    std::vector<RegisteredBuffer> registered_;
    std::vector<PendingSample> pending_;
    std::vector<cudaEvent_t> all_events_;
    std::vector<cudaEvent_t> free_events_;
};

class CaptureCudaSession final {
public:
    explicit CaptureCudaSession(const Args& args) : args_(args) {
        HRESULT com_result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(com_result) && com_result != RPC_E_CHANGED_MODE) {
            check(com_result, "CoInitializeEx");
        }
        uninitialize_com_ = com_result == S_OK || com_result == S_FALSE;
        receiver_ = std::make_unique<CudaLatestReceiver>(args_);

        check(CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER,
                               IID_PPV_ARGS(&graph_)), "CoCreateInstance FilterGraph");
        check(CoCreateInstance(CLSID_CaptureGraphBuilder2, nullptr, CLSCTX_INPROC_SERVER,
                               IID_PPV_ARGS(&builder_)), "CoCreateInstance CaptureGraphBuilder2");
        check(builder_->SetFiltergraph(graph_.Get()), "SetFiltergraph");
        source_ = bind_device_filter(args_);
        check(graph_->AddFilter(source_.Get(), L"Capture Source"), "AddFilter source");

        const GUID* render_pin = &PIN_CATEGORY_CAPTURE;
        ComPtr<IAMStreamConfig> config;
        AM_MEDIA_TYPE* selected = nullptr;
        if (SUCCEEDED(builder_->FindInterface(
                &PIN_CATEGORY_CAPTURE, &MEDIATYPE_Video, source_.Get(), IID_PPV_ARGS(&config)))) {
            selected = select_format(config.Get(), args_);
        }
        if (!selected) {
            config.Reset();
            render_pin = &PIN_CATEGORY_PREVIEW;
            check(builder_->FindInterface(
                      &PIN_CATEGORY_PREVIEW, &MEDIATYPE_Video, source_.Get(), IID_PPV_ARGS(&config)),
                  "FindInterface preview IAMStreamConfig");
            selected = select_format(config.Get(), args_);
        }
        if (!selected) throw std::runtime_error("No matching GC573 NV12 format");
        check(config->SetFormat(selected), "SetFormat");

        ComPtr<IAMBufferNegotiation> buffer_negotiation;
        HRESULT negotiation_result = builder_->FindInterface(
            render_pin, &MEDIATYPE_Video, source_.Get(), IID_PPV_ARGS(&buffer_negotiation));
        if (SUCCEEDED(negotiation_result) && buffer_negotiation) {
            ALLOCATOR_PROPERTIES requested{};
            requested.cBuffers = 2;
            requested.cbBuffer = static_cast<long>(
                static_cast<size_t>(args_.width) * args_.height * 3 / 2);
            requested.cbAlign = 1;
            requested.cbPrefix = 0;
            HRESULT suggest_result = buffer_negotiation->SuggestAllocatorProperties(&requested);
            std::wcerr << L"ALLOCATOR SuggestAllocatorProperties buffers=2 bytes="
                       << requested.cbBuffer << L" hr=0x" << std::hex << suggest_result
                       << std::dec << L"\n";
        } else {
            std::wcerr << L"ALLOCATOR IAMBufferNegotiation unavailable hr=0x" << std::hex
                       << negotiation_result << std::dec << L"\n";
        }

        sink_.Attach(new CaptureSinkFilter(receiver_.get(), selected->majortype, selected->subtype));
        check(graph_->AddFilter(sink_.Get(), L"AIM CUDA Capture Sink"), "AddFilter CUDA sink");
        check(builder_->RenderStream(
                  render_pin, &MEDIATYPE_Video, source_.Get(), nullptr, sink_.Get()),
              "RenderStream CUDA sink");
        free_media_type(*selected);
        CoTaskMemFree(selected);

        ComPtr<IMediaFilter> media_filter;
        check(graph_.As(&media_filter), "QueryInterface IMediaFilter");
        check(media_filter->SetSyncSource(nullptr), "Disable graph reference clock");
        check(graph_.As(&control_), "QueryInterface IMediaControl");
        check(control_->Run(), "IMediaControl Run");
    }

    ~CaptureCudaSession() {
        if (control_) control_->Stop();
        control_.Reset();
        // Stop() is synchronous. Unregister the CUDA host ranges while the
        // source filter/allocator still owns the sample-pool allocations.
        receiver_.reset();
        sink_.Reset();
        source_.Reset();
        builder_.Reset();
        graph_.Reset();
        if (uninitialize_com_) CoUninitialize();
    }

    CudaLatestReceiver& receiver() { return *receiver_; }

private:
    Args args_;
    std::unique_ptr<CudaLatestReceiver> receiver_;
    bool uninitialize_com_ = false;
    ComPtr<IGraphBuilder> graph_;
    ComPtr<ICaptureGraphBuilder2> builder_;
    ComPtr<IBaseFilter> source_;
    ComPtr<IBaseFilter> sink_;
    ComPtr<IMediaControl> control_;
};

}  // namespace

extern "C" __declspec(dllexport) void* __stdcall aim_gc573_cuda_create(
    const wchar_t* device_name,
    int source_width,
    int source_height,
    int fps,
    int crop_width,
    int crop_height) {
    try {
        g_last_error.clear();
        Args args;
        args.name_contains = device_name ? device_name : L"AVerMedia";
        args.width = source_width;
        args.height = source_height;
        args.fps = fps;
        args.crop_width = crop_width;
        args.crop_height = crop_height;
        args.subtype = MEDIASUBTYPE_NV12;
        return new CaptureCudaSession(args);
    } catch (const std::exception& error) {
        g_last_error = error.what();
        return nullptr;
    }
}

extern "C" __declspec(dllexport) int __stdcall aim_gc573_cuda_launch_latest(
    void* handle,
    void* destination_device,
    int output_fp16,
    int mapped_direct,
    void* stream_handle,
    uint64_t* sequence,
    uint64_t* capture_qpc) {
    try {
        g_last_error.clear();
        if (!handle || !destination_device) throw std::runtime_error("Invalid bridge handle or destination");
        return static_cast<CaptureCudaSession*>(handle)->receiver().launch_latest(
            destination_device, output_fp16 != 0, mapped_direct != 0,
            reinterpret_cast<cudaStream_t>(stream_handle),
            sequence, capture_qpc);
    } catch (const std::exception& error) {
        g_last_error = error.what();
        return -1;
    }
}

extern "C" __declspec(dllexport) uint64_t __stdcall aim_gc573_cuda_received(void* handle) {
    if (!handle) return 0;
    return static_cast<CaptureCudaSession*>(handle)->receiver().received();
}

extern "C" __declspec(dllexport) int __stdcall aim_gc573_cuda_wait_latest(
    void* handle, uint32_t timeout_ms) {
    if (!handle) return -1;
    return static_cast<CaptureCudaSession*>(handle)->receiver().wait_latest(timeout_ms) ? 1 : 0;
}

extern "C" __declspec(dllexport) uint32_t __stdcall aim_gc573_cuda_registered_buffers(void* handle) {
    if (!handle) return 0;
    return static_cast<uint32_t>(
        static_cast<CaptureCudaSession*>(handle)->receiver().registered_count());
}

extern "C" __declspec(dllexport) const char* __stdcall aim_gc573_cuda_last_error() {
    return g_last_error.c_str();
}

extern "C" __declspec(dllexport) void __stdcall aim_gc573_cuda_destroy(void* handle) {
    delete static_cast<CaptureCudaSession*>(handle);
}
