"""Minimal 240fps bridge test: no D2H copy, no numpy, just wait+launch.

Purpose: see whether GC553G2 can actually feed ~240fps through the bridge
when the Python consumer is not slowed down by per-frame D2H + numpy.
"""

from __future__ import annotations

import argparse
import ctypes
import os
import sys
import time
from pathlib import Path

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
    raise RuntimeError("cudart64_12.dll not found")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--device-name", default="Live Gamer")
    parser.add_argument("--source-size", default="1920x1080")
    parser.add_argument("--fps", type=int, default=240)
    parser.add_argument("--crop-size", default="640x640")
    parser.add_argument("--seconds", type=float, default=5.0)
    parser.add_argument("--mapped", action="store_true")
    args = parser.parse_args()

    width, height = (int(v) for v in args.source_size.lower().split("x"))
    crop_width, crop_height = (int(v) for v in args.crop_size.lower().split("x"))

    cudart = load_cudart()
    cudart.cudaMalloc.restype = ctypes.c_int
    cudart.cudaMalloc.argtypes = [ctypes.POINTER(ctypes.c_void_p), ctypes.c_size_t]
    cudart.cudaFree.restype = ctypes.c_int
    cudart.cudaFree.argtypes = [ctypes.c_void_p]

    tensor_bytes = crop_width * crop_height * 3 * 4
    device_ptr = ctypes.c_void_p()
    if cudart.cudaMalloc(ctypes.byref(device_ptr), tensor_bytes) != 0:
        raise RuntimeError("cudaMalloc failed")

    bridge = GC573CudaBridge(
        device_name=args.device_name,
        source_size=(width, height),
        fps=args.fps,
        crop_size=(crop_width, crop_height),
    )
    print(
        f"capture={width}x{height}@{args.fps} crop={crop_width}x{crop_height} "
        f"mode={'mapped-direct' if args.mapped else 'roi-copy'} (no D2H)"
    )

    start = time.perf_counter()
    last_report = start
    launched = 0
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
            launched += 1

            now = time.perf_counter()
            if now - last_report >= 1.0:
                elapsed = now - start
                print(
                    f"fps={launched / elapsed:.1f} launched={launched} "
                    f"callbacks={bridge.received} "
                    f"registered_buffers={bridge.registered_buffers}"
                )
                last_report = now
    finally:
        elapsed = max(1e-9, time.perf_counter() - start)
        print(
            f"done: launched={launched} fps={launched / elapsed:.1f} "
            f"callbacks={bridge.received} "
            f"registered_buffers={bridge.registered_buffers}"
        )
        bridge.close()
        cudart.cudaFree(device_ptr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
