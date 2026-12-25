AG Mirror 2 (v3.0) — Windows 11 x64 Receiver
============================================
Clean, driver-safe iPhone 17 Pro Max -> Windows 11 + OBS Studio Suite.

QUICK SETUP
-----------
1. Extract ALL files into one folder (keep every .dll next to AGMirrorReceiver.exe).
2. Right-click register-vcam.bat -> Run as administrator (or click "Register VCam (Admin)" in Settings).
3. Restart OBS Studio -> Add Source -> Video Capture Device -> "AG Mirror Virtual Camera" (up to 4K!).
4. Install AGMirror2-unsigned.ipa on iPhone using Sideloadly / AltStore / SideStore.

2 CLEAN ENGINES (Press S -> Settings, or toggle directly from the iPhone app!)
------------------------------------------------------------------------------
1. Engine 1: AG Mirror App (USB-C usbmuxd + Wi-Fi/LAN)
   - Lowest latency, charges phone, zero driver conflicts, works alongside Apple Devices / iTunes.
   - Apple OS limit: ReplayKit caps at ~1920px max edge, 60 fps, 50 MB RAM.

2. Engine 2: AirPlay 2 (UxPlay 4K HEVC — NO IPA needed!)
   - Click "Download AirPlay 2" once, check "4K", and click "Start AirPlay" (or tap Start 4K AirPlay inside the iPhone app!).
   - On iPhone: Control Center -> Screen Mirroring -> AG-Mirror-PC.
   - Pipes UxPlay's 4K HEVC frames directly into AG Mirror Virtual Camera, Spout2, Stats Overlay & OBS!

OBS & OVERLAY TOGGLES (Available in BOTH .exe AND .ipa — Two-Way Synced!)
-------------------------------------------------------------------------
- AG Mirror Virtual Camera (up to 4K 3840x2160, full decoded resolution even when window is minimized!)
- Spout2 GPU Output ("AG Mirror 2" — 0% CPU, <0.05 ms with OBS-Spout2-Plugin)
- Window Capture (F8 Clean Mode: D3D11 Flip WGC-safe OR BitBlt-Safe GDI for ALL OBS modes!)
- HTTP MJPEG Stream (http://127.0.0.1:5008/stream)
- Stats Overlay HUD (F10): live FPS, latency, in/out WxH, Mbps, battery, thermal, orientation
- Burn Overlay into Virtual Cam / OBS: OFF = clean video for streaming; ON = overlay baked into VCam/OBS

HOTKEYS
-------
  S / Tab        Open Settings (Two-Way Synced with iPhone)
  F8             OBS Clean Mode (title="AG Mirror OBS", hides HUD)
  F9             Record crash-safe MKV (Videos\ScreenShare)
  F10            Toggle Stats Overlay HUD
  F11 / Enter    Fullscreen (double-click window too; Esc exits)
  F12            Full-res PNG screenshot (Pictures\ScreenShare)
  R              Rotate +90 deg
  F              Mirror Horizontal
  M              Scale mode (Fit / Stretch / Crop / 1:1)
  Wheel / Drag   Zoom & Pan
  1-4 / Click    Focus device (up to 4 iPhones) | G = Grid
  0              Reset view & rotation
  T              Always on Top
  A              Mute Audio
  K              Force Keyframe
