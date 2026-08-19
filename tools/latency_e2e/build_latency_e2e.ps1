# Build source_clock.exe and capture_analyzer.exe for e2e latency test.
#
# Usage:
#   powershell -ExecutionPolicy Bypass -File .\build_latency_e2e.ps1

$ErrorActionPreference = "Stop"

$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$vcvars = "E:\VisualStudio\VC\Auxiliary\Build\vcvars64.bat"
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsPath) {
    throw "MSVC not found"
}
$vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"

$msvcVer = "14.44"
$vcRoot = Join-Path $vsPath "VC\Tools\MSVC"
$hasV143 = Get-ChildItem -LiteralPath $vcRoot -Directory -ErrorAction SilentlyContinue |
    Where-Object { $_.Name -like "$msvcVer*" } |
    Select-Object -First 1
if ($hasV143) {
    $vcvarsArg = " -vcvars_ver=$msvcVer"
} else {
    $vcvarsArg = ""
}

$src1 = Join-Path $scriptDir "source_clock.cpp"
$exe1 = Join-Path $scriptDir "source_clock.exe"
$src2 = Join-Path $scriptDir "capture_analyzer.cpp"
$exe2 = Join-Path $scriptDir "capture_analyzer.exe"

Write-Host "Building source_clock.exe ..."
$cmd1 = "call `"$vcvars`"$vcvarsArg && cl /nologo /utf-8 /EHsc /O2 /MT /W4 `"$src1`" /Fe:`"$exe1`" user32.lib gdi32.lib"
cmd.exe /c $cmd1
if ($LASTEXITCODE -ne 0) { throw "source_clock build failed" }

Write-Host "Building capture_analyzer.exe ..."
$cmd2 = "call `"$vcvars`"$vcvarsArg && cl /nologo /utf-8 /EHsc /O2 /MT /W4 `"$src2`" /Fe:`"$exe2`" user32.lib"
cmd.exe /c $cmd2
if ($LASTEXITCODE -ne 0) { throw "capture_analyzer build failed" }

Write-Host "Built:"
Get-Item $exe1,$exe2 | Select-Object FullName,Length | Format-Table -AutoSize
