// ROI copy mode feasibility test (standalone, no DirectShow / no GC573).
//
// Purpose: prove that the "mapped_direct=0" path can be unit-tested on a
// normal CUDA machine with synthetic NV12 frames. It replicates the two
// cudaMemcpy2DAsync calls + NV12->RGB NCHW kernel used in
// gc573_cuda_bridge.cu and compares against a CPU reference implementation.
//
// Build:
//   nvcc -O2 -lineinfo -Xcompiler /W4 -Xcompiler /EHsc ^
//        -o roi_copy_feasibility.exe roi_copy_feasibility.cu
//
// Run:
//   roi_copy_feasibility.exe

#include <cuda_fp16.h>
#include <cuda_runtime.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace {

// --- Same math as gc573_cuda_bridge.cu --------------------------------

__host__ __device__ __forceinline__ float bridge_clamp_byte(float value) {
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

// CPU reference for the same conversion on a cropped NV12 frame.
std::vector<float> reference_nv12_crop_to_rgb(
    const std::vector<std::uint8_t>& nv12,
    int source_width,
    int source_height,
    int crop_x,
    int crop_y,
    int crop_width,
    int crop_height) {
    std::vector<float> rgb(static_cast<size_t>(crop_width) * crop_height * 3);
    for (int y = 0; y < crop_height; ++y) {
        for (int x = 0; x < crop_width; ++x) {
            const int source_y = crop_y + y;
            const int source_x = crop_x + x;
            const int y_index = source_y * source_width + source_x;
            const int uv_offset = source_width * source_height +
                                  (source_y >> 1) * source_width + (source_x & ~1);
            const float yy = static_cast<float>(nv12[y_index]) - 16.0f;
            const float uu = static_cast<float>(nv12[uv_offset]) - 128.0f;
            const float vv = static_cast<float>(nv12[uv_offset + 1]) - 128.0f;
            const float base = 1.16438356f * yy;
            const float red = bridge_clamp_byte(base + 1.59602678f * vv) * (1.0f / 255.0f);
            const float green = bridge_clamp_byte(base - 0.39176229f * uu - 0.81296764f * vv) * (1.0f / 255.0f);
            const float blue = bridge_clamp_byte(base + 2.01723214f * uu) * (1.0f / 255.0f);
            const int plane = crop_width * crop_height;
            const int pixel = y * crop_width + x;
            rgb[pixel] = red;
            rgb[plane + pixel] = green;
            rgb[plane * 2 + pixel] = blue;
        }
    }
    return rgb;
}

bool nearly_equal(float a, float b, float tolerance = 1e-5f) {
    return std::fabs(a - b) <= tolerance;
}

}  // namespace

int main() {
    // Small synthetic NV12 frame: 8x6, center crop 4x2.
    const int source_width = 8;
    const int source_height = 6;
    const int crop_width = 4;
    const int crop_height = 2;
    const int crop_x = (source_width - crop_width) / 2;   // 2
    const int crop_y = (source_height - crop_height) / 2; // 2

    const size_t nv12_bytes = static_cast<size_t>(source_width) * source_height * 3 / 2;
    std::vector<std::uint8_t> nv12(nv12_bytes);

    // Fill Y with a position-dependent pattern: Y = 16 + sy*8 + sx.
    // Fill UV with a pattern that also depends on source position, so a wrong
    // ROI offset / pitch will be caught.
    for (int sy = 0; sy < source_height; ++sy) {
        for (int sx = 0; sx < source_width; ++sx) {
            nv12[sy * source_width + sx] = static_cast<std::uint8_t>(16 + sy * 8 + sx);
            if ((sx & 1) == 0) {
                const int uv_row = sy / 2;
                const int pair = sx / 2;
                const int uv_offset = source_width * source_height +
                                      uv_row * source_width + sx;
                nv12[uv_offset] = static_cast<std::uint8_t>(80 + uv_row * 10 + pair * 2);
                nv12[uv_offset + 1] = static_cast<std::uint8_t>(180 + uv_row * 10 + pair * 2);
            }
        }
    }

    const std::vector<float> expected = reference_nv12_crop_to_rgb(
        nv12, source_width, source_height, crop_x, crop_y, crop_width, crop_height);

    // Device buffers.
    const size_t compact_bytes = static_cast<size_t>(crop_width) * crop_height * 3 / 2;
    const size_t out_bytes = static_cast<size_t>(crop_width) * crop_height * 3 * sizeof(float);

    std::uint8_t* compact = nullptr;
    float* destination = nullptr;
    float* host_out = nullptr;
    cudaError_t err = cudaSuccess;

    err = cudaMalloc(&compact, compact_bytes);
    if (err != cudaSuccess) {
        std::fprintf(stderr, "cudaMalloc compact failed: %s\n", cudaGetErrorString(err));
        return 1;
    }
    err = cudaMalloc(&destination, out_bytes);
    if (err != cudaSuccess) {
        std::fprintf(stderr, "cudaMalloc destination failed: %s\n", cudaGetErrorString(err));
        cudaFree(compact);
        return 1;
    }
    host_out = static_cast<float*>(std::malloc(out_bytes));
    if (!host_out) {
        std::fprintf(stderr, "malloc host_out failed\n");
        cudaFree(compact);
        cudaFree(destination);
        return 1;
    }

    // --- The exact ROI-copy path from gc573_cuda_bridge.cu (mapped_direct=0) ---
    const auto* y_source = nv12.data() + static_cast<size_t>(crop_y) * source_width + crop_x;
    const auto* uv_source = nv12.data() + static_cast<size_t>(source_width) * source_height +
                            static_cast<size_t>(crop_y / 2) * source_width + crop_x;

    const dim3 block(16, 16);
    const dim3 grid(
        static_cast<unsigned int>((crop_width + block.x - 1) / block.x),
        static_cast<unsigned int>((crop_height + block.y - 1) / block.y));

    err = cudaMemcpy2DAsync(
        compact, crop_width,
        y_source, source_width,
        crop_width, crop_height,
        cudaMemcpyHostToDevice);
    if (err != cudaSuccess) {
        std::fprintf(stderr, "cudaMemcpy2DAsync Y ROI failed: %s\n", cudaGetErrorString(err));
        return 1;
    }
    err = cudaMemcpy2DAsync(
        compact + static_cast<size_t>(crop_width) * crop_height, crop_width,
        uv_source, source_width,
        crop_width, crop_height / 2,
        cudaMemcpyHostToDevice);
    if (err != cudaSuccess) {
        std::fprintf(stderr, "cudaMemcpy2DAsync UV ROI failed: %s\n", cudaGetErrorString(err));
        return 1;
    }
    bridge_nv12_to_rgb_nchw<<<grid, block, 0, nullptr>>>(
        compact, crop_width, crop_height, destination);
    err = cudaPeekAtLastError();
    if (err != cudaSuccess) {
        std::fprintf(stderr, "kernel launch failed: %s\n", cudaGetErrorString(err));
        return 1;
    }
    err = cudaMemcpy(host_out, destination, out_bytes, cudaMemcpyDeviceToHost);
    if (err != cudaSuccess) {
        std::fprintf(stderr, "cudaMemcpy D2H failed: %s\n", cudaGetErrorString(err));
        return 1;
    }
    err = cudaDeviceSynchronize();
    if (err != cudaSuccess) {
        std::fprintf(stderr, "cudaDeviceSynchronize failed: %s\n", cudaGetErrorString(err));
        return 1;
    }

    // --- Compare ---
    bool ok = true;
    size_t mismatches = 0;
    for (size_t i = 0; i < expected.size(); ++i) {
        if (!nearly_equal(host_out[i], expected[i])) {
            if (mismatches < 10) {
                std::fprintf(stderr, "Mismatch at %zu: got %.6f expected %.6f\n",
                             i, host_out[i], expected[i]);
            }
            ++mismatches;
            ok = false;
        }
    }

    std::printf("ROI copy feasibility: %s\n", ok ? "PASS" : "FAIL");
    std::printf("  frame=%dx%d crop=%dx%d crop_xy=(%d,%d) bytes=%zu\n",
                source_width, source_height, crop_width, crop_height, crop_x, crop_y, nv12_bytes);
    std::printf("  pixels=%zu mismatches=%zu\n", expected.size(), mismatches);

    std::free(host_out);
    cudaFree(compact);
    cudaFree(destination);

    return ok ? 0 : 1;
}
