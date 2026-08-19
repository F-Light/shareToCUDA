# shareToCUDA

GC553G2 / GC573 采集卡 -> CUDA 低延迟采集桥，以及配套的性能与端到端延迟测试工具。

```text
DirectShow 采集卡
  -> NV12 源缓冲
  -> 只拷贝中心 ROI（默认 640x640）
  -> CUDA kernel: NV12 -> RGB + 归一化 + NCHW
  -> 写入 TensorRT 输入显存
```

## 目录结构

```text
shareToCUDA/
├─ README.md                   本文件
├─ DEVELOPMENT.md              开发过程与实测数据记录
├─ bridge/                     采集桥核心源码
│  ├─ gc573_cuda_bridge.cu     CUDA 桥主文件（kernel + DirectShow 会话 + C ABI）
│  ├─ aim_dshow_sink.hpp       DirectShow 基础设施（header-only）
│  └─ build_gc573_cuda_bridge.ps1
├─ bin/
│  └─ gc573_cuda_bridge.dll    编译产物
├─ python/
│  ├─ gc573_cuda_bridge.py     Python ctypes 封装
│  ├─ example_use_cuda_bridge.py
│  └─ test_240_no_copy.py      240fps 轻量压测
├─ tools/
│  ├─ dshow_enum.cpp/.exe      采集设备/格式枚举工具
│  ├─ bridge_bench.cpp/.exe    C++ 吞吐压测
│  ├─ latency_test.cpp/.exe    软件链路延迟测试
│  └─ latency_e2e/             端到端延迟测试（双电脑）
│     ├─ source_clock.cpp/.exe       源端时间码显示
│     ├─ capture_analyzer.cpp/.exe   采集端解码与延迟统计
│     ├─ latency_codec.h             时间码编解码
│     ├─ e2e_sync.h                  UDP 自动对时
│     ├─ firewall_guard.h            防火墙自动检测/UAC 放行
│     ├─ build_latency_e2e.ps1
│     ├─ sync_ntp.ps1                Windows NTP 备用脚本
│     └─ revert_ntp.ps1              NTP 配置还原脚本
└─ tests/
   └─ roi_copy_feasibility.cu  ROI 拷贝模式可行性验证
```

## 环境

- Windows 10/11 x64
- AVerMedia GC553G2（Live Gamer Ultra 2.1）或 GC573
- NVIDIA GPU + CUDA Toolkit 12.x
- Visual Studio 2022/2026 + MSVC 14.44（v143）

## 编译采集桥

```powershell
cd E:\C++\shareToCUDA
powershell -ExecutionPolicy Bypass -File .\bridge\build_gc573_cuda_bridge.ps1
```

输出：`bin\gc573_cuda_bridge.dll`

> 注意：CUDA 12.8 与 MSVC 14.51 不兼容，构建脚本已自动优先使用 14.44 并加
> `-allow-unsupported-compiler`。

## 快速验证（Python）

```powershell
cd E:\C++\shareToCUDA\python
python .\example_use_cuda_bridge.py --device-name "Live Gamer" --fps 240 --crop-size 640x640 --seconds 5
```

## 采集设备枚举

```powershell
E:\C++\shareToCUDA\tools\dshow_enum.exe
E:\C++\shareToCUDA\tools\dshow_enum.exe "Live Gamer" NV12
```

双击运行会暂停等待回车；脚本调用加 `--no-pause`。

## C++ 吞吐压测

```powershell
E:\C++\shareToCUDA\tools\bridge_bench.exe --seconds 10
```

默认参数：`Live Gamer` / `1920x1080@240` / ROI `640x640`。

## 端到端延迟测试（双电脑）

### 双击使用

1. **源电脑**：双击 `tools\latency_e2e\source_clock.exe`
   - 启动时提示输入采集电脑 IP，直接回车则 UDP 广播自动发现
   - 自动在采集显示器中心显示 640x640 时间码窗口
2. **采集电脑**：双击 `tools\latency_e2e\capture_analyzer.exe`
   - 启动时列出所有视频采集设备，输入编号选择
   - 自动 UDP 对时、自动扣除时钟偏移
   - 结果显示并保存到 `tools\latency_e2e\latency_result.txt`

### 自动对时

- UDP 端口 45678
- 源端每 1.5s 做 12 次 NTP 式时间戳交换，取中位时钟偏移上报采集端
- 本轮失败时用历史偏移线性外推
- 3 秒未连通会自动检查防火墙并通过 UAC 添加放行规则

## 实测数据

详见 `DEVELOPMENT.md`：

- 640x640 @ 240fps 吞吐：约 228~235 FPS
- 软件链路延迟：中位约 0.17 ms
- 端到端延迟：中位约 22~27 ms
