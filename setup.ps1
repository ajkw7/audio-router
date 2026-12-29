param(
    [switch]$Release,
    [switch]$Run
)

$ErrorActionPreference = "Stop"
$RepoRoot = $PSScriptRoot

function Fail($message) {
    Write-Host "FAILED: $message" -ForegroundColor Red
    exit 1
}

function Step($message) {
    Write-Host "==> $message" -ForegroundColor Cyan
}

Step "Locating a Visual Studio C++ toolchain"
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vsPath = $null
if (Test-Path $vswhere) {
    $vsPath = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
        -property installationPath
}
if (-not $vsPath) {
    $vcVarsFallback = Get-ChildItem "${env:ProgramFiles}\Microsoft Visual Studio\*\*\Common7\Tools\VsDevCmd.bat", "${env:ProgramFiles(x86)}\Microsoft Visual Studio\*\*\Common7\Tools\VsDevCmd.bat" -ErrorAction SilentlyContinue | Select-Object -First 1
    if ($vcVarsFallback) {
        $vsPath = Split-Path (Split-Path (Split-Path $vcVarsFallback.FullName -Parent) -Parent) -Parent
    }
}
if (-not $vsPath) {
    Fail "No Visual Studio install with C++ tools found. Install Visual Studio with the 'Desktop development with C++' workload from https://visualstudio.microsoft.com/downloads/"
}
$vcVars = Join-Path $vsPath "Common7\Tools\VsDevCmd.bat"
if (-not (Test-Path $vcVars)) {
    Fail "Found Visual Studio at '$vsPath' but not Common7\Tools\VsDevCmd.bat - install looks incomplete."
}
Write-Host "  Using: $vsPath"

$miniaudioPath = Join-Path $RepoRoot "miniaudio.h"
if (-not (Test-Path $miniaudioPath)) {
    Step "miniaudio.h not found - downloading"
    $url = "https://raw.githubusercontent.com/mackron/miniaudio/master/miniaudio.h"
    try {
        Invoke-WebRequest -Uri $url -OutFile $miniaudioPath -UseBasicParsing
    } catch {
        Fail "Could not download miniaudio.h from $url - download it manually into $RepoRoot"
    }
    Write-Host "  Saved to $miniaudioPath"
} else {
    Step "miniaudio.h already present"
}

Step "Checking Rust toolchain"
if (-not (Get-Command cargo -ErrorAction SilentlyContinue)) {
    Fail "cargo not found on PATH. Install Rust via https://rustup.rs and re-run."
}
# The version comes from rust-toolchain.toml, because an override would hide that file.
$channel = Select-String -Path (Join-Path $RepoRoot "rust-toolchain.toml") -Pattern '^channel = "([^"]+)"' |
    ForEach-Object { $_.Matches[0].Groups[1].Value }
if (-not $channel) { Fail "rust-toolchain.toml has no channel" }
$msvcToolchain = "$channel-x86_64-pc-windows-msvc"
$rustupToolchains = & rustup toolchain list 2>$null
$hasMsvcToolchain = $rustupToolchains | Where-Object { $_ -match "^$([regex]::Escape($msvcToolchain))" }
if (-not $hasMsvcToolchain) {
    Step "Installing the MSVC-ABI Rust toolchain"
    & rustup toolchain install $msvcToolchain --component rustfmt --component clippy
    if ($LASTEXITCODE -ne 0) { Fail "rustup toolchain install failed" }
}
$activeToolchain = (& rustup show active-toolchain 2>$null)
if ($activeToolchain -notmatch "pc-windows-msvc") {
    Step "Active Rust toolchain isn't MSVC-ABI - setting a directory-scoped override"
    Push-Location $RepoRoot
    & rustup override set $msvcToolchain
    Pop-Location
    if ($LASTEXITCODE -ne 0) { Fail "rustup override set failed" }
}

Step "Loading MSVC environment (VsDevCmd.bat)"
$envLines = cmd /c "`"$vcVars`" -arch=x64 -no_logo && set"
foreach ($line in $envLines) {
    if ($line -match '^([^=]+)=(.*)$') {
        [System.Environment]::SetEnvironmentVariable($matches[1], $matches[2], "Process")
    }
}
if (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    Fail "cl.exe still not on PATH after loading VsDevCmd.bat - something's off with the VS install."
}

$profile = if ($Release) { "release" } else { "debug" }
Step "Building AudioRouter ($profile)"
Push-Location $RepoRoot
try {
    if ($Release) {
        cargo build --release
    } else {
        cargo build
    }
    if ($LASTEXITCODE -ne 0) { Fail "cargo build failed" }
} finally {
    Pop-Location
}

$exePath = Join-Path $RepoRoot "target\$profile\AudioRouter.exe"
Write-Host "Build succeeded: $exePath" -ForegroundColor Green

if ($Run) {
    Step "Launching AudioRouter.exe"
    & $exePath
}
