# Varispeed for Windows: builds and tests everything with Visual Studio 2022 (or its Build Tools)
# and CMake, then optionally installs.
#
#   powershell -ExecutionPolicy Bypass -File windows\build.ps1 [-Install]
param([switch]$Install)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
Push-Location $root
try {
    if (-not (Get-Command cmake -ErrorAction SilentlyContinue)) {
        throw "CMake not found. Install Visual Studio 2022 (or Build Tools) with 'Desktop development with C++', which includes CMake, and run this from a 'Developer PowerShell for VS 2022'."
    }
    cmake -S windows -B build/windows -A x64
    if ($LASTEXITCODE) { throw "CMake configure failed" }
    cmake --build build/windows --config Release --parallel
    if ($LASTEXITCODE) { throw "Build failed" }
    ctest --test-dir build/windows -C Release --output-on-failure
    if ($LASTEXITCODE) { throw "Tests failed" }
    Write-Host "Built: build\windows\Release\VarispeedASIO.dll and Varispeed.exe"
} finally {
    Pop-Location
}
if ($Install) { & "$PSScriptRoot\install.ps1" -From "$root\build\windows\Release" }
