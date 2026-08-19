// firewall_guard.h
//
// Checks whether the UDP 45678 firewall rules exist and, if not, adds them.
// If the current process is not elevated, it pops a Chinese explanation and
// asks for administrator permission via UAC.

#pragma once

#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>

#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <string>

#pragma comment(lib, "shell32.lib")

namespace firewall_guard {

constexpr const wchar_t* kRuleIn = L"E2E Sync UDP In";
constexpr const wchar_t* kRuleOut = L"E2E Sync UDP Out";

inline bool is_admin() {
    return IsUserAnAdmin() != FALSE;
}

// netsh "show rule" returns exit code 1 when the rule exists, 0 otherwise.
inline bool rule_exists(const wchar_t* name) {
    std::wstring cmd = L"netsh advfirewall firewall show rule name=\"";
    cmd += name;
    cmd += L"\" >nul 2>&1";
    const int rc = _wsystem(cmd.c_str());
    return rc == 1;
}

inline void add_rules_direct() {
    _wsystem(L"netsh advfirewall firewall add rule name=\"E2E Sync UDP In\" dir=in action=allow protocol=UDP localport=45678 >nul 2>&1");
    _wsystem(L"netsh advfirewall firewall add rule name=\"E2E Sync UDP Out\" dir=out action=allow protocol=UDP remoteport=45678 >nul 2>&1");
}

inline bool add_rules_elevated(HWND owner) {
    std::wstring message =
        L"检测到防火墙可能阻止 UDP 45678 通信。\n\n"
        L"即将弹出管理员授权窗口，请点击“是”，\n"
        L"程序会自动添加以下两条放行规则：\n"
        L"  入站 UDP 45678\n"
        L"  出站 UDP 45678\n\n"
        L"添加完成后对时会自动重试。";
    MessageBoxW(owner, message.c_str(), L"E2E 延迟测试 - 防火墙", MB_OK | MB_ICONINFORMATION);

    std::wstring args =
        L"-NoProfile -ExecutionPolicy Bypass -Command \""
        L"netsh advfirewall firewall add rule name='E2E Sync UDP In' dir=in action=allow protocol=UDP localport=45678;"
        L"netsh advfirewall firewall add rule name='E2E Sync UDP Out' dir=out action=allow protocol=UDP remoteport=45678"
        L"\"";

    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.lpVerb = L"runas";
    sei.lpFile = L"powershell.exe";
    sei.lpParameters = args.c_str();
    sei.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&sei) != FALSE;
}

// need_in / need_out select which direction is required on this machine.
inline void ensure_rules(bool need_in, bool need_out, HWND owner = nullptr) {
    const bool in_ok = !need_in || rule_exists(kRuleIn);
    const bool out_ok = !need_out || rule_exists(kRuleOut);
    if (in_ok && out_ok) return;

    if (is_admin()) {
        add_rules_direct();
        return;
    }

    add_rules_elevated(owner);
}

}  // namespace firewall_guard
