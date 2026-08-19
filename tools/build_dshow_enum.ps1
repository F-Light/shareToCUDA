# Build dshow_enum.exe (DirectShow device/format enumerator).
#
# Usage:
#   powershell -ExecutionPolicy Bypass -File .\build_dshow_enum.ps1
#
# Output:
#   .\dshow_enum.exe

$ErrorActionPreference = "Stop"

$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$source = Join-Path $scriptDir "dshow_enum.cpp"
$exe = Join-Path $scriptDir "dshow_enum.exe"

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsPath) {
    throw "MSVC C++ tools not found. Install Visual Studio Build Tools with 'Desktop development with C++'."
}

$vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"

# Prefer MSVC 14.44 (v143) when available; this machine's CUDA 12.8 needs it,
# and it is also the toolset this project is known to build with.
$msvcVer = "14.44"
$vcRoot = Join-Path $vsPath "VC\Tools\MSVC"
if (-not (Test-Path (Join-Path $vcRoot $msvcVer))) {
    $msvcVer = $null
}

if ($msvcVer) {
    $compile = "call `"$vcvars`" -vcvars_ver=$msvcVer && cl /nologo /utf-8 /EHsc /O2 /MT /W4 `"$source`" /Fe:`"$exe`""
} else {
    $compile = "call `"$vcvars`" && cl /nologo /utf-8 /EHsc /O2 /MT /W4 `"$source`" /Fe:`"$exe`""
}

Write-Host "Compiling dshow_enum.exe ..."
cmd.exe /c $compile
if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $exe)) {
    throw "Build failed"
}
Write-Host "Built: $exe"
