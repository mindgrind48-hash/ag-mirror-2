# AG Mirror 2 (v3.0)

Clean, open-source-powered **iPhone 17 Pro Max -> Windows 11 & OBS Studio** mirroring suite with **4K AirPlay 2 HEVC**, **4K DirectShow Virtual Camera**, **Spout2 GPU output**, **Stats Overlay toggle**, and **full two-way `.exe` <-> `.ipa` toggle sync**.

## Highlights
- **4K DirectShow Virtual Camera (`AG Mirror Virtual Camera`)** — up to `3840×2160`, decoupled from preview window size so minimizing the window never lowers OBS quality.
- **AirPlay 2 4K HEVC (`UxPlay`)** — best Apple-allowed wireless quality (up to 4K HDR class on iPhone 17 Pro Max), auto-located in any subfolder, and bridged directly into Virtual Camera, Spout2, Stats Overlay & OBS!
- **AG Mirror App (`USB-C usbmuxd` + Wi-Fi/LAN)** — zero driver conflicts (keeps Apple Devices/iTunes working), Apple Ultra-Low-Latency VideoToolbox rate control, fixed 180° landscape rotation.
- **Full Two-Way Sync (`TCP 5009` + `TCP 5010`)** — every single toggle (AirPlay 4K Start/Stop, Virtual Camera, Spout2, MJPEG, OBS Clean, Stats Overlay HUD, Burn Overlay into VCam, Resolution, FPS, Latency, Bitrate, Codec, Color, Sharpen, Rotation, Audio, Delay) is mirrored and controllable from **both** Windows `.exe` and iPhone `.ipa`.
- **Clean Architecture** — removed the driver-breaking QuickTime WinUSB hack.

## Downloads
See [GitHub Releases](../../releases) for `AGMirror2-windows-x64.zip` and `AGMirror2-unsigned.ipa`.
