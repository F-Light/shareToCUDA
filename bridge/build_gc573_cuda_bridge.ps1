param(
    [ValidatePattern('^[A-Za-z0-9._-]+\.dll$')]
    [string]$OutputName = "gc573_cuda_bridge.dll"
)

$ErrorActionPreference = "Stop"

$scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
$rootDir = Split-Path -Parent $scriptDir
$source = Join-Path $scriptDir "gc573_cuda_bridge.cu"
$outDir = Join-Path $rootDir "bin"
$dll = Join-Path $outDir $OutputName

# Look for nvcc in common install paths first, then fall back to PATH.
$candidates = @(
    "C:\Program Files\NVIDIA GPU Computing Toolkit\CUDA\v12.8\bin\nvcc.exe",
    "C:\Program Files\NVIDIA GPU Computing Toolkit\CUDA\v12.7\bin\nvcc.exe",
    "C:\Program Files\NVIDIA GPU Computing Toolkit\CUDA\v12.6\bin\nvcc.exe",
    "C:\Program Files\NVIDIA GPU Computing Toolkit\CUDA\v12.5\bin\nvcc.exe",
    "C:\Program Files\NVIDIA GPU Computing Toolkit\CUDA\v12.4\bin\nvcc.exe",
    "C:\Program Files\NVIDIA GPU Computing Toolkit\CUDA\v12.3\bin\nvcc.exe"
)
$nvcc = $candidates | Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
if (-not $nvcc) {
    $nvcc = (Get-Command nvcc.exe -ErrorAction SilentlyContinue).Source
}
if (-not $nvcc) {
    throw "nvcc.exe not found. Install CUDA Toolkit 12.x (with the compiler) or add it to PATH."
}
Write-Host "Using nvcc: $nvcc"

New-Item -ItemType Directory -Force -Path $outDir | Out-Null

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vsPath) {
    throw "MSVC C++ tools not found. Install Visual Studio Build Tools 2022 with 'Desktop development with C++'."
}
$vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvars64.bat"

# Prefer MSVC 14.44 (v143). Newer MSVC (14.51+) is not supported by CUDA 12.8
# and can crash nvcc/cudafe++.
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

$compile = "call `"$vcvars`"$vcvarsArg && `"$nvcc`" -allow-unsupported-compiler -shared -O3 -lineinfo -Xcompiler /W4 -Xcompiler /EHsc -o `"$dll`" `"$source`" strmiids.lib ole32.lib oleaut32.lib"
cmd.exe /c $compile
if ($LASTEXITCODE -ne 0 -or -not (Test-Path -LiteralPath $dll)) {
    throw "Failed to build $dll"
}
Write-Host "Built $dll"
