# AudioRouter Sender (iOS)

Captures the iPhone microphone and streams it to an `AudioRouter` receiver on the LAN using the UDP protocol in [../net_protocol.h](../net_protocol.h) (matching `network_sender.cpp`). Uses native `AVAudioEngine` and `Network.framework` so streaming continues when the screen locks, with a `WKWebView` UI (`Resources/ui.html`), intended for personal sideloading without a paid Apple Developer account.

## Setup

1. Create a new iOS **App** project in Xcode named `AudioRouterSender` (Interface: **SwiftUI**, Language: **Swift**).
2. Delete Xcode's default `ContentView.swift` and app-entry file; copy in all files from `AudioRouterSender/` including `Resources/ui.html` ("Copy items if needed").
3. Under **Signing & Capabilities**, set Team to your personal Apple ID ("Personal Team") and set a unique Bundle ID.
4. Under **Info**, add:

| Key | Type | Value |
| --- | --- | --- |
| `NSMicrophoneUsageDescription` | String | `Used to stream this device's microphone to AudioRouter on your PC.` |
| `NSLocalNetworkUsageDescription` | String | `Used to find and stream to AudioRouter on your local network.` |
| `UIBackgroundModes` | Array -> item 0 | `audio` |

5. Connect your iPhone, select it as the run target, click **Run**, and allow microphone and local-network permissions.

## Usage

- `AudioRouter.exe` must be running on the same Wi-Fi subnet (UDP broadcast discovery does not cross routers, VLANs, or guest isolation).
- Starts capturing and searching automatically (~1 s to connect), then appears in the desktop app's source list (streaming 48 kHz stereo `s16le` over UDP at ~1.5 Mbit/s); screen lock does not interrupt streaming.
- If the receiver is not found, for example because it is on another subnet, type its IPv4 address and tap **Connect**. It is used until you tap **Stop** and is not saved. The audio port is always `47991`.
- If the receiver has a LAN key, type the same key and tap **Set**. It is saved in the app's settings, not in the keychain. Tap **Set** with an empty field to remove it. The phone's clock may differ from the receiver's by at most 5 minutes.
- A phone call or Siri pauses the stream, and it continues afterwards. Plugging in or removing a headset or microphone restarts the capture on the new device. Discovery errors are shown under the status.
- Free Personal Team certificates expire every 7 days and require rebuilding from Xcode (a \$99/year Apple Developer account removes this limit).
