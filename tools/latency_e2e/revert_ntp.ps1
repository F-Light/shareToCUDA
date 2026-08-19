# revert_ntp.ps1
#
# Revert the changes made by sync_ntp.ps1.
# Run as Administrator on the machine you want to restore.
#
# Capture machine:
#   powershell -ExecutionPolicy Bypass -File .\revert_ntp.ps1 -Role Capture
#
# Source machine:
#   powershell -ExecutionPolicy Bypass -File .\revert_ntp.ps1 -Role Source

param(
    [ValidateSet("Capture", "Source")]
    [string]$Role = "Source"
)

$ErrorActionPreference = "Stop"

$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = New-Object Security.Principal.WindowsPrincipal($identity)
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw "Please run this script as Administrator."
}

Set-Service -Name w32time -StartupType Automatic -ErrorAction SilentlyContinue
Start-Service -Name w32time -ErrorAction SilentlyContinue

if ($Role -eq "Capture") {
    Write-Host "Restoring capture machine NTP client to time.windows.com ..."
    w32tm /config /manualpeerlist:"time.windows.com,0x9" /syncfromflags:manual /reliable:no /update

    Write-Host "Disabling built-in NTP server ..."
    reg add "HKLM\SYSTEM\CurrentControlSet\Services\W32Time\TimeProviders\NtpServer" /v Enabled /t REG_DWORD /d 0 /f | Out-Null
    reg add "HKLM\SYSTEM\CurrentControlSet\Services\W32Time\Config" /v AnnounceFlags /t REG_DWORD /d 10 /f | Out-Null

    Write-Host "Removing firewall rule 'W32Time NTP Server' ..."
    Get-NetFirewallRule -DisplayName "W32Time NTP Server" -ErrorAction SilentlyContinue |
        Remove-NetFirewallRule

    Restart-Service -Name w32time -Force
    Start-Service -Name w32time
} else {
    Write-Host "Restoring source machine NTP client to time.windows.com ..."
    w32tm /config /manualpeerlist:"time.windows.com,0x9" /syncfromflags:manual /reliable:no /update

    Write-Host "Removing phase-correction overrides added by sync_ntp.ps1 ..."
    reg delete "HKLM\SYSTEM\CurrentControlSet\Services\W32Time\Config" /v MaxPosPhaseCorrection /f 2>$null
    reg delete "HKLM\SYSTEM\CurrentControlSet\Services\W32Time\Config" /v MaxNegPhaseCorrection /f 2>$null

    Restart-Service -Name w32time -Force
    Start-Service -Name w32time
}

w32tm /resync /rediscover /nowait
Start-Sleep -Seconds 2
w32tm /query /status
