"""GC573 -> CUDA 低延迟采集桥的 Python ctypes 封装（独立可复用版）。

加载同目录（或同目录 bin/）下的 gc573_cuda_bridge.dll，通过 C ABI 调用。
要求：CUDA runtime（cudart64_12.dll 等）可用；DLL 由 build_gc573_cuda_bridge.ps1 编译。

最小用法：

    from gc573_cuda_bridge import GC573CudaBridge

    bridge = GC573CudaBridge(
        device_name="AVerMedia",
        source_size=(1920, 1080),
        fps=144,
        crop_size=(320, 320),
    )
    if bridge.wait_latest(1000):
        meta = bridge.launch_latest(destination_device_ptr=engine_binding_ptr, stream=cuda_stream)
        # meta 是 (sequence, capture_qpc) 或 None（无新帧）
    bridge.close()

输出格式：destination 显存里是 NCHW 的 RGB，值域 [0, 1]，
形状 (3, crop_h, crop_w)，dtype 为 float32（output_fp16=False）或 float16。
"""

from __future__ import annotations

import ctypes
from pathlib import Path


def _default_dll() -> Path:
    package_dir = Path(__file__).resolve().parent
    root_dir = package_dir.parent
    for candidate in (
        root_dir / "bin" / "gc573_cuda_bridge.dll",
        package_dir / "bin" / "gc573_cuda_bridge.dll",
        package_dir / "gc573_cuda_bridge.dll",
    ):
        if candidate.exists():
            return candidate
    return root_dir / "bin" / "gc573_cuda_bridge.dll"


DEFAULT_DLL = _default_dll()


class GC573CudaBridge:
    """In-process DirectShow capture whose source-owned buffers feed CUDA directly."""

    def __init__(
        self,
        *,
        device_name: str = "AVerMedia",
        source_size: tuple[int, int] = (1920, 1080),
        fps: int = 144,
        crop_size: tuple[int, int] = (640, 640),
        dll_path: str | Path | None = None,
    ) -> None:
        dll_path = DEFAULT_DLL if dll_path is None else Path(dll_path)
        if not dll_path.exists():
            raise RuntimeError(f"GC573 CUDA bridge DLL is missing: {dll_path}")
        self.dll = ctypes.WinDLL(str(dll_path))
        self._create = self.dll.aim_gc573_cuda_create
        self._create.argtypes = [
            ctypes.c_wchar_p,
            ctypes.c_int,
            ctypes.c_int,
            ctypes.c_int,
            ctypes.c_int,
            ctypes.c_int,
        ]
        self._create.restype = ctypes.c_void_p
        self._launch = self.dll.aim_gc573_cuda_launch_latest
        self._launch.argtypes = [
            ctypes.c_void_p,
            ctypes.c_void_p,
            ctypes.c_int,
            ctypes.c_int,
            ctypes.c_void_p,
            ctypes.POINTER(ctypes.c_uint64),
            ctypes.POINTER(ctypes.c_uint64),
        ]
        self._launch.restype = ctypes.c_int
        self._received = self.dll.aim_gc573_cuda_received
        self._received.argtypes = [ctypes.c_void_p]
        self._received.restype = ctypes.c_uint64
        self._wait = self.dll.aim_gc573_cuda_wait_latest
        self._wait.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
        self._wait.restype = ctypes.c_int
        self._registered = self.dll.aim_gc573_cuda_registered_buffers
        self._registered.argtypes = [ctypes.c_void_p]
        self._registered.restype = ctypes.c_uint32
        self._last_error = self.dll.aim_gc573_cuda_last_error
        self._last_error.argtypes = []
        self._last_error.restype = ctypes.c_char_p
        self._destroy = self.dll.aim_gc573_cuda_destroy
        self._destroy.argtypes = [ctypes.c_void_p]
        self._destroy.restype = None

        width, height = source_size
        crop_width, crop_height = crop_size
        self.source_size = (int(width), int(height))
        self.crop_size = (int(crop_width), int(crop_height))
        self.fps = int(fps)
        self.handle = int(
            self._create(
                device_name,
                width,
                height,
                fps,
                crop_width,
                crop_height,
            )
            or 0
        )
        if not self.handle:
            raise RuntimeError(f"Could not create GC573 CUDA bridge: {self.last_error}")
        self._closed = False

    @property
    def last_error(self) -> str:
        value = self._last_error()
        return value.decode(errors="replace") if value else "unknown native error"

    @property
    def received(self) -> int:
        return int(self._received(ctypes.c_void_p(self.handle))) if self.handle else 0

    @property
    def registered_buffers(self) -> int:
        return int(self._registered(ctypes.c_void_p(self.handle))) if self.handle else 0

    def wait_latest(self, timeout_ms: int = 1000) -> bool:
        if self._closed:
            raise RuntimeError("GC573CudaBridge is closed")
        result = int(self._wait(ctypes.c_void_p(self.handle), max(0, int(timeout_ms))))
        if result < 0:
            raise RuntimeError("Invalid GC573 CUDA bridge handle")
        return result == 1

    def launch_latest(
        self,
        destination_device_ptr: int,
        stream: int,
        *,
        output_fp16: bool = False,
        mapped_direct: bool = False,
    ) -> tuple[int, int] | None:
        """把最新一帧转换进 destination_device_ptr（显存指针）。

        返回 (sequence, capture_qpc)，或 None 表示没有新帧。
        返回 -1（抛异常）表示错误，用 last_error 查原因。
        """
        if self._closed:
            raise RuntimeError("GC573CudaBridge is closed")
        sequence = ctypes.c_uint64()
        capture_qpc = ctypes.c_uint64()
        result = self._launch(
            ctypes.c_void_p(self.handle),
            ctypes.c_void_p(int(destination_device_ptr)),
            int(bool(output_fp16)),
            int(bool(mapped_direct)),
            ctypes.c_void_p(int(stream)),
            ctypes.byref(sequence),
            ctypes.byref(capture_qpc),
        )
        if result == 1:
            return None
        if result != 0:
            raise RuntimeError(f"GC573 CUDA launch failed: {self.last_error}")
        return int(sequence.value), int(capture_qpc.value)

    def close(self) -> None:
        if self._closed:
            return
        self._closed = True
        if self.handle:
            self._destroy(ctypes.c_void_p(self.handle))
            self.handle = 0

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc_value, traceback):
        self.close()

    def __del__(self):
        try:
            self.close()
        except Exception:
            pass
