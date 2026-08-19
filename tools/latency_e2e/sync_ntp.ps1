# sync_ntp.ps1
#
# Rough NTP sync helper for the two-machine e2e latency test.
# Run as Administrator on BOTH machines before measuring.
#
# Usage:
#   On the time source (e.g. capture PC or a LAN NTP server):
#     powershell -ExecutionPolicy Bypass -File .\sync_ntp.ps1 -Role Source
#
#   On the other machine (source clock PC):
#     powershell -ExecutionPolicy Bypass -File .\sync_ntp.ps1 -Role Client -Server <ip>
#
# Note: Windows NTP typically gives 0.5~2 ms on a LAN. For better than that,
# use a PTP-capable setup or a hardware sync signal.

param(
    [ValidateSet("Source", "Client")]
    [string]$Role = "Client",
    [string]$Server = ""
)

$ErrorActionPreference = "Stop"

# Must run as Administrator to start/configure w32time.
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
$principal = New-Object Security.Principal.WindowsPrincipal($identity)
if (-not $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw "Please run this script as Administrator."
}

# Windows Time service must be running.
Write-Host "Starting Windows Time service (w32time)..."
Set-Service -Name w32time -StartupType Automatic -ErrorAction SilentlyContinue
Start-Service -Name w32time -ErrorAction Stop

if ($Role -eq "Source") {
    Write-Host "Configuring this machine as a reliable NTP time source..."

    # Sync this machine itself from public NTP first.
    w32tm /config /manualpeerlist:"0.pool.ntp.org,1.pool.ntp.org" /syncfromflags:manual /reliable:yes /update
    w32tm /resync /rediscover /nowait

    # Enable the built-in NTP server provider so LAN clients can query us.
    reg add "HKLM\SYSTEM\CurrentControlSet\Services\W32Time\TimeProviders\NtpServer" /v Enabled /t REG_DWORD /d 1 /f | Out-Null
    reg add "HKLM\SYSTEM\CurrentControlSet\Services\W32Time\Config" /v AnnounceFlags /t REG_DWORD /d 5 /f | Out-Null
    w32tm /config /update

    # Allow inbound UDP 123 for NTP.
    if (-not (Get-NetFirewallRule -DisplayName "W32Time NTP Server" -ErrorAction SilentlyContinue)) {
        New-NetFirewallRule -DisplayName "W32Time NTP Server" -Direction Inbound -Protocol UDP -LocalPort 123 -Action Allow | Out-Null
        Write-Host "Firewall rule 'W32Time NTP Server' created."
    }

    # Restart service to apply NTP server settings.
    Restart-Service -Name w32time -Force
    Start-Service -Name w32time
} else {
    if (-not $Server) {
        throw "Client role requires -Server <ip>"
    }
    Write-Host "Pointing this machine to NTP server $Server ..."

    # Allow large immediate clock corrections (disable the default cap).
    reg add "HKLM\SYSTEM\CurrentControlSet\Services\W32Time\Config" /v MaxPosPhaseCorrection /t REG_DWORD /d 0xFFFFFFFF /f | Out-Null
    reg add "HKLM\SYSTEM\CurrentControlSet\Services\W32Time\Config" /v MaxNegPhaseCorrection /t REG_DWORD /d 0xFFFFFFFF /f | Out-Null
    reg add "HKLM\SYSTEM\CurrentControlSet\Services\W32Time\Parameters" /v NtpServer /t REG_SZ /d "$Server,0x1" /f | Out-Null

    w32tm /config /manualpeerlist:"$Server" /syncfromflags:manual /reliable:no /update

    # Restart the service so the new peer config actually takes effect.
    Restart-Service -Name w32time -Force
    Start-Service -Name w32time

    w32tm /resync /rediscover /nowait
    Start-Sleep -Seconds 2
    w32tm /resync /rediscover /nowait
    Start-Sleep -Seconds 2
    w32tm /resync /rediscover /nowait
}

Start-Sleep -Seconds 3
w32tm /query /status
