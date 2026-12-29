# AudioRouter

LAN stereo audio mixer with a Rust `iced` UI (`src/`) over a C++23 engine (`bridge/` + `miniaudio.h`). Mixes local microphones, single apps (Windows only), and Windows/iOS network streams to any local output. Physical microphone capture and playback use miniaudio's native backend on Windows, macOS (CoreAudio), and Linux (the available ALSA, PulseAudio, or JACK backend). Capturing a single app uses a Windows API; on macOS and Linux only microphones and network streams can be sources.

## Requirements

Rust/Cargo (MSVC-ABI on Windows), MSVC (C++20/23) + Windows SDK 10.0.20348.0+, and CMake 3.21+/Ninja for C++ tests.

## Quick start

```powershell
.\setup.ps1           # checks prerequisites, vendors miniaudio.h, builds target\debug\AudioRouter.exe
.\setup.ps1 -Run      # builds and launches
cargo run --release
```

To stream from an iPhone, see [ios-sender/README.md](ios-sender/README.md).

## Mixing

- Every volume goes up to 200%; Ctrl+click a slider in the cards view to return to 100%. A limiter turns boosted audio down before it exceeds full scale. It only works while a volume is above 100% and for about a second after, and leaves the audio alone otherwise. AudioRouter versions without this load a saved volume above 100% as 100%.
- **S** solos a channel: outputs and LAN streams then get only the soloed channels, including what is mixed into them and what is mixed from them. Mute wins over solo, so a channel that is both is silent and still silences the others. Solo is not saved.
- Saved routes to a device, app or sender that is not there are shown as "Unavailable" in their channel. They reconnect when it comes back, or can be removed with ×.

## LAN streams

Listens on UDP ports `47990`/`47991`.

- Wire format: [net_protocol.h](net_protocol.h) — 48 kHz stereo `s16le`/`f32le` over UDP (LAN-only, unencrypted, and unsigned unless a LAN key is set). The receiver ties each stream to the IP address it started from until that address has been silent for 3 seconds. This is not a defence against forged source addresses; a LAN key is.
- LAN key ([net_auth.h](net_auth.h)): enter the same key, of at least 8 characters, on every computer under **Latency**. Each packet is then signed (HMAC-SHA-256), and a receiver with a key refuses audio that is unsigned, signed with another key, or a replay. The clocks of both sides may differ by at most 5 minutes. A packet does not say which receiver it is for: someone on the network who records audio sent to one computer can play it, for up to 5 minutes, on another computer with the same key. Receivers that must not get each other's audio need different keys. The audio is still not encrypted, receiver announcements are not signed, and the key is stored as text in `config.json` (on macOS and Linux only you can read that file). Older versions cannot receive signed audio.
- Receivers do not answer audio packets, so a sender judges by their once-a-second broadcast on `47990`. "Streaming" means the receiver was heard in the last 5 seconds, "No receiver" that it went quiet or that its name is now at another address, and "Not confirmed" that nothing has been heard from that address, for example because it is on another subnet. Audio is sent in all three cases, so a receiver that comes back at the same address continues by itself.
- Each LAN source shows its packet loss over the last 10 seconds (packets that never came or came too late to play) and the delay added by the receive buffer. The delay in the network cannot be measured, and receivers do not answer, so there are no such figures for streams that AudioRouter sends.

## Settings

- Settings: `%APPDATA%\AudioRouter\config.json`. A damaged file is renamed to `config.json.bak`. `router_state.json` next to it lists what Router-Only Mode changed in Windows, and is undone at the next start if AudioRouter crashed. The default device and the default communications device are restored separately. On macOS and Linux the file holds the default output that was replaced by the virtual cable; after a crash it is set again at the next start, unless you have picked another device since. On Linux the leftover `audiorouter_cable` sink is also removed.
- Only one copy runs at a time for each Windows user (or settings folder). `instance.lock` in the settings folder can stay behind; it only counts while AudioRouter is running.

## Testing

```powershell
cargo test
cmake --preset x64-debug; cmake --build out\build\x64-debug; .\out\build\x64-debug\bin\AudioRouterTests.exe
```

## Packaging

Build the Windows installer with Inno Setup:

```powershell
"$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe" installer\AudioRouter.iss
```

## License

Apache-2.0. See [LICENSE](LICENSE) and [NOTICE](NOTICE).
