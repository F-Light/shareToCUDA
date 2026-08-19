"""自包含示例：验证 GC573 -> CUDA 采集桥能出画面（不需要 TensorRT）。

流程：
  1. 用 cudart 在显存里分配一块 3x320x320x4 字节的 float 缓冲；
  2. 打开采集桥（默认 1920x1080@144，中心 320x320，NV12）；
  3. 每帧 wait_latest -> launch_latest 写入显存 -> cudaMemcpy 拷回 CPU；
  4. 每秒打印 FPS、回调数、注册缓冲数、序列丢失和画面平均亮度。

运行（需要 CUDA runtime 和已编译的 bin/gc573_cuda_bridge.dll）：
  python example_use_cuda_bridge.py [--seconds 10] [--device-name AVerMedia]
"""

from __future__ import annotations

import argparse
import ctypes
import os
import sys
import time
from pathlib import Path

import numpy as np

from gc573_cuda_bridge import GC573CudaBridge


def load_cudart() -> ctypes.CDLL:
    for name in ("cudart64_12.dll", "cudart64_13.dll"):
        try:
            return ctypes.CDLL(name)
        except OSError:
            continue
    cuda_path = os.environ.get("CUDA_PATH") or r"C:\Program Files\NVIDIA GPU Computing Toolkit\CUDA\v12.6"
    bin_dir = Path(cuda_path) / "bin"
    if bin_dir.exists():
        os.add_dll_directory(str(bin_dir))
        return ctypes.CDLL(str(bin_dir / "cudart64_12.dll"))
    raise RuntimeError("cudart64_12.dll not found; is the CUDA Toolkit installed?")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--seconds", type=float, default=10.0)
    parser.add_argument("--device-name", default="AVerMedia")
    parser.add_argument("--source-size", default="1920x1080")
    parser.add_argument("--fps", type=int, default=144)
    parser.add_argument("--crop-size", default="640x640")
    parser.add_argument("--mapped", action="store_true", help="kernel 直接读映射内存")
    args = parser.parse_args()

    width, height = (int(v) for v in args.source_size.lower().split("x"))
    crop_width, crop_height = (int(v) for v in args.crop_size.lower().split("x"))

    cudart = load_cudart()
    cudart.cudaMalloc.restype = ctypes.c_int
    cudart.cudaMalloc.argtypes = [ctypes.POINTER(ctypes.c_void_p), ctypes.c_size_t]
    cudart.cudaMemcpy.restype = ctypes.c_int
    cudart.cudaMemcpy.argtypes = [
        ctypes.c_void_p,
        ctypes.c_void_p,
        ctypes.c_size_t,
        ctypes.c_int,
    ]
    cudart.cudaFree.restype = ctypes.c_int
    cudart.cudaFree.argtypes = [ctypes.c_void_p]
    cudart.cudaGetLastError.restype = ctypes.c_int

    tensor_bytes = crop_width * crop_height * 3 * 4  # float32 RGB NCHW
    device_ptr = ctypes.c_void_p()
    if cudart.cudaMalloc(ctypes.byref(device_ptr), tensor_bytes) != 0:
        raise RuntimeError("cudaMalloc failed")
    host = np.zeros(crop_width * crop_height * 3, dtype=np.float32)

    bridge = GC573CudaBridge(
        device_name=args.device_name,
        source_size=(width, height),
        fps=args.fps,
        crop_size=(crop_width, crop_height),
    )
    print(
        f"capture={width}x{height}@{args.fps} crop={crop_width}x{crop_height} "
        f"mode={'mapped-direct' if args.mapped else 'roi-copy'}"
    )

    start = time.perf_counter()
    last_report = start
    last_sequence: int | None = None
    launched = 0
    sequence_loss = 0
    try:
        while time.perf_counter() - start < args.seconds:
            if not bridge.wait_latest(1000):
                continue
            meta = bridge.launch_latest(
                int(device_ptr.value or 0),
                stream=0,
                output_fp16=False,
                mapped_direct=args.mapped,
            )
            if meta is None:
                continue
            sequence, _ = meta
            if last_sequence is not None:
                sequence_loss += max(0, sequence - last_sequence - 1)
            last_sequence = sequence
            launched += 1

            # 同一默认流上 memcpy D2H，保证排在 kernel 之后。
            if cudart.cudaMemcpy(
                host.ctypes.data,
                device_ptr,
                tensor_bytes,
                2,  # cudaMemcpyDeviceToHost
            ) != 0:
                raise RuntimeError("cudaMemcpy D2H failed")
            if cudart.cudaGetLastError() != 0:
                raise RuntimeError("CUDA error while reading frame back")

            now = time.perf_counter()
            if now - last_report >= 1.0:
                elapsed = now - start
                fps = launched / elapsed
                mean = float(np.mean(host))
                print(
                    f"fps={fps:.1f} launched={launched} callbacks={bridge.received} "
                    f"registered_buffers={bridge.registered_buffers} "
                    f"sequence_loss={sequence_loss} mean_rgb={mean:.3f}"
                )
                last_report = now
    finally:
        elapsed = max(1e-9, time.perf_counter() - start)
        print(
            f"done: launched={launched} fps={launched / elapsed:.1f} "
            f"callbacks={bridge.received} registered_buffers={bridge.registered_buffers} "
            f"sequence_loss={sequence_loss}"
        )
        bridge.close()
        cudart.cudaFree(device_ptr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
