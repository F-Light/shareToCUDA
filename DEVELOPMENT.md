# shareToCUDA 开发过程记录

> 本文件记录从 `shareToKai` 到 `shareToCUDA` 的关键技术验证、优化与实测数据。

## 1. 项目是什么

`E:\C++\shareToCUDA` 是一个 **GC553G2 / GC573 采集卡 -> CUDA 低延迟采集桥** 项目。

核心链路：

```text
DirectShow 采集卡
  -> NV12 源缓冲
  -> 只拷贝中心 ROI（默认 640x640）
  -> CUDA kernel: NV12 -> RGB + 归一化 + NCHW
  -> 写入 TensorRT 输入显存
```

## 2. 目录结构

```text
shareToCUDA/
├─ README.md
├─ DEVELOPMENT.md
├─ bridge/
│  ├─ gc573_cuda_bridge.cu
│  ├─ aim_dshow_sink.hpp
│  └─ build_gc573_cuda_bridge.ps1
├─ bin/
│  └─ gc573_cuda_bridge.dll
├─ python/
│  ├─ gc573_cuda_bridge.py
│  ├─ example_use_cuda_bridge.py
│  └─ test_240_no_copy.py
├─ tools/
│  ├─ dshow_enum.cpp/.exe
│  ├─ bridge_bench.cpp/.exe
│  ├─ latency_test.cpp/.exe
│  └─ latency_e2e/
│     ├─ source_clock.cpp/.exe
│     ├─ capture_analyzer.cpp/.exe
│     ├─ latency_codec.h
│     ├─ e2e_sync.h
│     ├─ firewall_guard.h
│     ├─ build_latency_e2e.ps1
│     ├─ sync_ntp.ps1
│     └─ revert_ntp.ps1
└─ tests/
   └─ roi_copy_feasibility.cu
```

## 3. 重要术语

- **TDD 项目**：指 `TargetDetectionDevTool`（`E:\C++\TDD`），不是测试驱动开发。
- **ROI 拷贝模式**：`mapped_direct=0`，先 `cudaMemcpy2DAsync` 拷 Y/UV ROI，再跑转换 kernel。
- **mapped-direct 模式**：`mapped_direct=1`，kernel 直接读 `cudaHostRegisterMapped` 源缓冲。

## 4. 硬件 / 环境

- 采集卡：**AVerMedia GC553G2**（Live Gamer Ultra 2.1）
  - DirectShow 设备名：`Live Gamer Ultra 2.1-Video`
  - USB VID/PID：`VID_07CA&PID_2553`
  - NV12 能力：
    - `1920x1080` 最高 `fps_range=29.97..240.004`（默认 120）
    - `2560x1440` 最高 `144.001`
    - `3840x2160` 最高 `60`
- GPU：NVIDIA RTX 5070 Ti
- CUDA：12.8
- Visual Studio：VS2026，内含 MSVC 14.44 / 14.51
  - CUDA 12.8 与 MSVC 14.51 不兼容（cudafe++ 崩溃）
  - 必须用 MSVC 14.44（v143），nvcc 加 `-allow-unsupported-compiler`

## 5. 已验证结论

### 5.1 GC553G2 可直接复用 GC573 桥

- DirectShow 识别正常
- NV12 1920x1080@120/240 可用
- ROI 拷贝、mapped-direct 两种模式都可用
- 缓冲池稳定：`registered_buffers=10`，`read_only=yes`
- `cudaHostRegisterMapped` 可用

### 5.2 吞吐实测

C++ 压测 `tools/bridge_bench.exe`，`1920x1080@240`、ROI `640x640`：

```text
done: launched=2280 fps=227.9 callbacks=2280 registered=10
```

- 10 秒累计平均约 228 FPS，稳定后约 235 FPS
- 无丢帧；Python 版本约 200~216 FPS

### 5.3 软件链路延迟

`tools/latency_test.exe`，640x640 @ 240fps：

```text
frame_age                median=0.007  p95=0.011 ms
callback->launch         median=0.054  p95=0.099 ms
callback->gpu_ready      median=0.172  p95=0.214 ms
launch->gpu_ready        median=0.114  p95=0.150 ms
```

### 5.4 端到端延迟（双电脑）

`tools/latency_e2e/` 自动对时实测，640x640 @ 240fps：

```text
# 代表样本 1
clock_offset=-602545.0 us
median=22.4 ms  p95=30.4 ms

# 代表样本 2
clock_offset=-631599.0 us
median=26.6 ms  p95=34.9 ms

# 代表样本 3（集成设备选择后）
clock_offset=-651049.0 us
median=24.3 ms  p95=32.6 ms
```

- 端到端中位约 **22~27 ms**
- 软件链路只有约 0.17 ms，其余来自 HDMI 采集 + USB 传输 + DirectShow 管线

## 6. 关键优化

### 6.1 CUDA event 对象池

`bridge/gc573_cuda_bridge.cu`

- 原实现每帧 `cudaEventCreate/Destroy`
- 改为构造时预创建 64 个 event，用完归还池
- 吞吐提升约 3~5 FPS

### 6.2 默认 ROI 640x640

`python/*.py`、`tools/bridge_bench.cpp` 默认 `640x640`。

### 6.3 构建脚本适配

`bridge/build_gc573_cuda_bridge.ps1`

- 自动找 CUDA 12.3~12.8
- 自动选择 MSVC 14.44
- 自动加 `-allow-unsupported-compiler`

## 7. 端到端工具设计

### 7.1 时间码

`tools/latency_e2e/latency_codec.h`

- 10x10 网格（每格 64px），外圈同步，内圈 8x8
- 56-bit Unix 微秒时间戳 + 8-bit 校验
- 源端显示、采集端解码共用同一头文件

### 7.2 自动对时

`tools/latency_e2e/e2e_sync.h`

- UDP 45678
- 广播发现：`E2E_SRC_DISCOVER` / `E2E_CAP_ACK`
- NTP 式测偏移：`E2E_SYNC_REQ` / `E2E_SYNC_RESP`
- 源端每 1.5s 12 个样本取中位，上报 `E2E_OFFSET`
- 失败时用历史偏移线性外推
- 本地回环误差 ±2 us

### 7.3 防火墙

`tools/latency_e2e/firewall_guard.h`

- 检测 UDP 45678 入站/出站规则
- 3 秒未连通时弹中文提示 + UAC 自动添加规则

### 7.4 交互

- `source_clock.exe` 启动时可输入采集电脑 IP，回车则自动发现
- `capture_analyzer.exe` 启动时枚举视频设备，选择后打印 NV12 能力

## 8. 常用命令

```powershell
# 编译桥
cd E:\C++\shareToCUDA
powershell -ExecutionPolicy Bypass -File .\bridge\build_gc573_cuda_bridge.ps1

# 设备枚举
E:\C++\shareToCUDA\tools\dshow_enum.exe "Live Gamer" NV12

# C++ 吞吐
E:\C++\shareToCUDA\tools\bridge_bench.exe --seconds 10

# Python 示例
cd E:\C++\shareToCUDA\python
python .\example_use_cuda_bridge.py --device-name "Live Gamer" --fps 240 --crop-size 640x640 --seconds 5
```

## 9. 待办

- [ ] 集成进 TDD 项目（新增 `cap_mode`，设备名 `Live Gamer`，ROI 640x640）
- [ ] 预览方案：推理走桥，预览走 ROI 回读或独立 CPU 通道
- [ ] 满 240fps 进一步优化：专用 CUDA stream、event 保活快速路径
- [ ] 如支持其他采集卡：YUY2 支持、缓冲注册降级

## 10. 注意事项

- 采集卡是单消费者：OBS/RECentral 占用时桥打不开
- `destination` 必须是调用进程自己的 CUDA 显存指针
- NV12 ROI 要求偶数坐标/宽高
- 当前桥硬编码 NV12；其他格式需扩展
- 构建必须用 MSVC 14.44
