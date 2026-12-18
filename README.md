# AudioRouter

LAN stereo audio mixer with a Rust `iced` UI (`src/`) over a C++23 engine (`bridge/` + `miniaudio.h`). Mixes local mics, per-app capture, and Windows/iOS network streams to any local output.

Requires Rust/Cargo (MSVC-ABI on Windows), MSVC (C++20/23) + Windows SDK 10.0.20348.0+, and CMake 3.21+/Ninja for C++ tests.

```powershell
.\setup.ps1           # checks prerequisites, vendors miniaudio.h, builds target\debug\AudioRouter.exe
.\setup.ps1 -Run      # builds and launches
cargo run --release
cargo test
cmake --preset x64-debug; cmake --build out\build\x64-debug; .\out\build\x64-debug\bin\AudioRouterTests.exe
```

Listens on UDP ports `47990`/`47991`. Package the Windows installer with Inno Setup:

```powershell
"$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe" installer\AudioRouter.iss
```

- iOS mic sender: [ios-sender/README.md](ios-sender/README.md)
- Wire format: [net_protocol.h](net_protocol.h) — 48 kHz stereo `s16le`/`f32le` over UDP (LAN-only, unauthenticated, unencrypted).
