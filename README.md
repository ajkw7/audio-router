# AudioRouter

Low-latency LAN stereo audio mixer. Receives audio over the local network from Windows PCs and iOS devices, mixes it with local microphones and applications into stereo, and plays it to any local output device (including Bluetooth headsets).

Built with a Rust `iced` UI (`src/`) over the C++23 `AudioRouterCore` engine (`bridge/` + `miniaudio.h`).

## Quick Start

Requires Rust/Cargo (MSVC-ABI on Windows), MSVC (C++20/23) + Windows SDK 10.0.20348.0+, and (for C++ unit tests) CMake 3.21+ and Ninja.

```powershell
.\setup.ps1           # checks prerequisites, vendors miniaudio.h, builds target\debug\AudioRouter.exe
.\setup.ps1 -Run      # builds and launches
```

Manual build & tests:

```powershell
cargo run --release
cargo test
cmake --preset x64-debug; cmake --build out\build\x64-debug; .\out\build\x64-debug\bin\AudioRouterTests.exe
```

## Usage

- **Receive**: Run `AudioRouter.exe` (listens on UDP ports `47990`/`47991`). Add sources (mics, per-app capture, network senders) to a Channel and route it to an Output, or switch to **Patchbay** to wire nodes directly.
- **Send**: Add a Channel, mix sources, open **Stream**, and choose a LAN receiver. Multiple channels can stream simultaneously to different receivers.

## Installer

Packages `AudioRouter.exe` using Inno Setup into `installer\Output\AudioRouterSetup.exe`:

```powershell
"$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe" installer\AudioRouter.iss
```

## References

- iOS mic sender: [ios-sender/README.md](ios-sender/README.md)
- Wire format: [net_protocol.h](net_protocol.h) — 48 kHz stereo `s16le` (format `1`, default, ~1.5 Mbit/s) and `f32le` (format `0`, ~3.1 Mbit/s) over UDP, LAN-only, unauthenticated and unencrypted.
