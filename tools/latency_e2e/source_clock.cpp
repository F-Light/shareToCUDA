// source_clock.cpp
//
// Source-side pattern generator for end-to-end latency measurement.
//
// It finds the monitor whose device name contains GC553/AVT/Live Gamer/ULTRA
// (fallback: primary monitor), opens a 640x640 borderless topmost window in
// the center of that monitor, and draws a binary Unix-microsecond timecode
// that the capture analyzer can decode from the bridge's 640x640 ROI.
//
// Build:
//   cl /nologo /utf-8 /EHsc /O2 /MT source_clock.cpp user32.lib gdi32.lib
//
// Run:
//   source_clock.exe [--seconds N] [--monitor N]

#include "e2e_sync.h"  // winsock2.h must come before windows.h
#include <windows.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "latency_codec.h"
#include "firewall_guard.h"

namespace {

constexpr int kWindowSize = latency_codec::kGrid * latency_codec::kCell;  // 640

struct MonitorInfo {
    HMONITOR handle = nullptr;
    RECT rect{};
    std::wstring device;
};

BOOL CALLBACK MonitorEnumProc(HMONITOR hMonitor, HDC, LPRECT, LPARAM lParam) {
    auto* monitors = reinterpret_cast<std::vector<MonitorInfo>*>(lParam);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(hMonitor, &mi)) {
        monitors->push_back({hMonitor, mi.rcMonitor, mi.szDevice});
    }
    return TRUE;
}

std::wstring find_target_device_name() {
    for (DWORD i = 0;; ++i) {
        DISPLAY_DEVICEW dd{};
        dd.cb = sizeof(dd);
        if (!EnumDisplayDevicesW(nullptr, i, &dd, 0)) break;
        const std::wstring name = dd.DeviceString;
        if (name.find(L"GC553") != std::wstring::npos ||
            name.find(L"AVT") != std::wstring::npos ||
            name.find(L"Live Gamer") != std::wstring::npos ||
            name.find(L"ULTRA") != std::wstring::npos) {
            return dd.DeviceName;
        }
    }
    return L"";
}

RECT choose_target_rect(int monitor_index) {
    std::vector<MonitorInfo> monitors;
    EnumDisplayMonitors(nullptr, nullptr, MonitorEnumProc, reinterpret_cast<LPARAM>(&monitors));

    RECT target{};
    bool found = false;

    const std::wstring target_device = find_target_device_name();
    if (!target_device.empty()) {
        for (const auto& m : monitors) {
            if (m.device == target_device) {
                target = m.rect;
                found = true;
                break;
            }
        }
    }

    if (!found && monitor_index >= 0 && monitor_index < static_cast<int>(monitors.size())) {
        target = monitors[monitor_index].rect;
        found = true;
    }

    if (!found && !monitors.empty()) {
        target = monitors[0].rect;
        found = true;
    }

    if (!found) {
        target = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    }

    return target;
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                DestroyWindow(hwnd);
                return 0;
            }
            break;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    SetConsoleOutputCP(CP_UTF8);

    double seconds = 0.0;
    int monitor_index = -1;
    bool solid_white = false;
    std::wstring server_arg;

    for (int i = 1; i < argc; ++i) {
        std::wstring arg = argv[i];
        auto next = [&]() -> std::wstring {
            if (i + 1 < argc) return argv[++i];
            return L"";
        };
        if (arg == L"--seconds") seconds = _wtof(next().c_str());
        else if (arg == L"--monitor") monitor_index = _wtoi(next().c_str());
        else if (arg == L"--server") server_arg = next();
        else if (arg == L"--solid") solid_white = true;
        else {
            std::fwprintf(stderr, L"Unknown option: %ls\n", arg.c_str());
            return 2;
        }
    }

    // 启动时手动输入采集电脑 IP；直接回车则自动广播发现。
    if (server_arg.empty()) {
        std::printf("请输入采集电脑 IP（直接回车将自动广播发现）: ");
        std::fflush(stdout);
        std::string typed_ip;
        if (std::getline(std::cin, typed_ip)) {
            while (!typed_ip.empty() &&
                   (typed_ip.back() == '\r' || typed_ip.back() == '\n' || typed_ip.back() == ' ')) {
                typed_ip.pop_back();
            }
            if (!typed_ip.empty()) {
                server_arg.assign(typed_ip.begin(), typed_ip.end());
            }
        }
    }

    SetProcessDPIAware();

    const HINSTANCE instance = GetModuleHandleW(nullptr);
    const wchar_t kClassName[] = L"LatencySourceClockWindow";

    WNDCLASSW wc{};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = instance;
    wc.lpszClassName = kClassName;
    wc.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
    wc.hbrBackground = reinterpret_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    RegisterClassW(&wc);

    const RECT target = choose_target_rect(monitor_index);
    const int x = target.left + (target.right - target.left - kWindowSize) / 2;
    const int y = target.top + (target.bottom - target.top - kWindowSize) / 2;

    HWND hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_NOACTIVATE,
        kClassName,
        L"延迟测试源端时间码",
        WS_POPUP,
        x, y, kWindowSize, kWindowSize,
        nullptr, nullptr, instance, nullptr);

    if (!hwnd) {
        std::fwprintf(stderr, L"CreateWindowEx failed: %lu\n", GetLastError());
        return 1;
    }

    ShowWindow(hwnd, SW_SHOWNOACTIVATE);
    SetWindowPos(hwnd, HWND_TOPMOST, x, y, kWindowSize, kWindowSize,
                 SWP_SHOWWINDOW | SWP_NOACTIVATE);

    HDC window_dc = GetDC(hwnd);
    HDC mem_dc = CreateCompatibleDC(window_dc);
    HBITMAP mem_bmp = CreateCompatibleBitmap(window_dc, kWindowSize, kWindowSize);
    HGDIOBJ old_bmp = SelectObject(mem_dc, mem_bmp);
    HBRUSH black = CreateSolidBrush(RGB(0, 0, 0));
    HBRUSH white = CreateSolidBrush(RGB(255, 255, 255));

    std::printf("源端时间码窗口: 尺寸=%dx%d 位置=(%d,%d) 运行秒数=%g\n",
                kWindowSize, kWindowSize, x, y, seconds);

    e2e_sync::SyncClient sync_client;

    // --server overrides; otherwise read e2e_server_ip.txt next to the exe.
    std::string direct_server;
    if (!server_arg.empty()) {
        direct_server.assign(server_arg.begin(), server_arg.end());
    } else {
        wchar_t exe_path[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
        std::wstring dir(exe_path);
        const auto slash = dir.find_last_of(L"\\/");
        if (slash != std::wstring::npos) dir.resize(slash);
        FILE* cfg = nullptr;
        if (_wfopen_s(&cfg, (dir + L"\\e2e_server_ip.txt").c_str(), L"rt") == 0 && cfg) {
            char line[256]{};
            if (std::fgets(line, sizeof(line), cfg)) {
                std::string s(line);
                while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) {
                    s.pop_back();
                }
                direct_server = s;
            }
            std::fclose(cfg);
        }
    }
    if (!direct_server.empty()) {
        sync_client.set_server_ip(direct_server);
        std::printf("对时服务器已设为: %s\n", direct_server.c_str());
    }

    std::string sync_error;
    if (!sync_client.start(&sync_error)) {
        std::printf("自动对时启动失败: %s\n", sync_error.c_str());
    } else {
        std::printf("自动对时已启动（UDP 端口 %u）\n",
                    static_cast<unsigned int>(e2e_sync::kPort));
    }

    auto start = std::chrono::steady_clock::now();
    bool running = true;
    bool firewall_prompted = false;
    std::uint64_t frames = 0;

    while (running) {
        if (seconds > 0.0) {
            double elapsed = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - start).count();
            if (elapsed >= seconds) break;
        }

        FILETIME ft{};
        GetSystemTimePreciseAsFileTime(&ft);
        const std::uint64_t unix_us = latency_codec::filetime_to_unix_us(ft);

        bool bits[latency_codec::kData][latency_codec::kData]{};
        latency_codec::encode(unix_us, bits);

        if (frames % 60 == 0) {
            int white_bits = 0;
            for (int r = 0; r < latency_codec::kData; ++r)
                for (int c = 0; c < latency_codec::kData; ++c)
                    if (bits[r][c]) ++white_bits;
            std::printf("源端时间码: 帧=%llu 时间戳=%llu 白块=%d 对时状态=%d 时钟偏移=%.1f us\n",
                        static_cast<unsigned long long>(frames),
                        static_cast<unsigned long long>(unix_us), white_bits,
                        sync_client.state(), sync_client.offset_us());
        }

        // 对时一直未连通时，检查防火墙并请求授权放行 UDP 45678。
        if (!firewall_prompted && sync_client.state() == 0 &&
            std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() > 3.0) {
            firewall_guard::ensure_rules(true, true, hwnd);
            firewall_prompted = true;
        }

        PatBlt(mem_dc, 0, 0, kWindowSize, kWindowSize, BLACKNESS);

        if (solid_white) {
            RECT all{0, 0, kWindowSize, kWindowSize};
            FillRect(mem_dc, &all, white);
            BitBlt(window_dc, 0, 0, kWindowSize, kWindowSize, mem_dc, 0, 0, SRCCOPY);
            GdiFlush();
            ++frames;
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) running = false;
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            Sleep(1);
            continue;
        }

        // Sync: top-left outer cell is white.
        RECT sync_rect{0, 0, latency_codec::kCell, latency_codec::kCell};
        FillRect(mem_dc, &sync_rect, white);

        // Data cells.
        for (int r = 0; r < latency_codec::kData; ++r) {
            for (int c = 0; c < latency_codec::kData; ++c) {
                if (!bits[r][c]) continue;
                RECT cell{
                    (c + 1) * latency_codec::kCell,
                    (r + 1) * latency_codec::kCell,
                    (c + 2) * latency_codec::kCell,
                    (r + 2) * latency_codec::kCell
                };
                FillRect(mem_dc, &cell, white);
            }
        }

        BitBlt(window_dc, 0, 0, kWindowSize, kWindowSize, mem_dc, 0, 0, SRCCOPY);
        GdiFlush();
        ++frames;

        // Process messages and pace the loop a little.
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) running = false;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        Sleep(1);
    }

    std::printf("源端时间码已停止，共 %llu 帧\n",
                static_cast<unsigned long long>(frames));

    SelectObject(mem_dc, old_bmp);
    DeleteObject(mem_bmp);
    DeleteObject(black);
    DeleteObject(white);
    DeleteDC(mem_dc);
    ReleaseDC(hwnd, window_dc);
    DestroyWindow(hwnd);

    sync_client.stop();

    return 0;
}
