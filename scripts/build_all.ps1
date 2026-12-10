# AirScreen Full-Stack Automated Build Script (Windows 10 / 11)
# Builds:
# 1. C++20 Native Core Engine (airscreen-core.dll) + CLI PoC tools via CMake + MSVC
# 2. .NET 8 WPF Chinese UI Application (AirScreen.exe)
# 3. Copies native DLLs into the UI output folder for immediate execution

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $PSScriptRoot
Write-Host "=== [1/3] Building C++20 Native Core Engine (airscreen-core.dll) ===" -ForegroundColor Cyan

$BuildDir = Join-Path $RepoRoot "build"
if (-not (Test-Path $BuildDir)) {
    New-Item -ItemType Directory -Path $BuildDir | Out-Null
}

Push-Location $BuildDir
cmake .. -G "Visual Studio 17 2022" -A x64
cmake --build . --config Release --parallel
ctest -C Release --output-on-failure
Pop-Location

Write-Host "=== [2/3] Building .NET 8 WPF Chinese Desktop App (AirScreen.exe) ===" -ForegroundColor Cyan
$UiProj = Join-Path $RepoRoot "ui\AirScreen.App\AirScreen.App.csproj"
$PublishDir = Join-Path $RepoRoot "dist\AirScreen"
dotnet publish $UiProj -c Release -r win-x64 --self-contained false -o $PublishDir

Write-Host "=== [3/3] Bundling airscreen-core.dll & Driver Assets ===" -ForegroundColor Cyan
$CoreDll = Join-Path $BuildDir "Release\airscreen-core.dll"
if (Test-Path $CoreDll) {
    Copy-Item $CoreDll -Destination $PublishDir -Force
}

$DriverOutDir = Join-Path $PublishDir "driver"
New-Item -ItemType Directory -Path $DriverOutDir -Force | Out-Null
Copy-Item (Join-Path $RepoRoot "src\driver\iddcx_driver\AirScreenVDD.inf") -Destination $DriverOutDir -Force

Write-Host "=== Build Complete! Output located at: $PublishDir ===" -ForegroundColor Green
