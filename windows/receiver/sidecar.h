#pragma once
#include "common.h"

#include <shellapi.h>
#include <atomic>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace ssr {

// Manages AirPlay 2 (UxPlay 4K HEVC) sidecar cleanly:
//   - Recursively locates uxplay.exe in any subfolder
//   - Downloads official leapbtw/uxplay-windows 2.0.0.1736 release on demand
//   - Captures UxPlay's rendered window into a BGRA frame buffer so AirPlay 2 4K HEVC feeds
//     DIRECTLY into AG Mirror Virtual Camera (up to 4K!), Spout2, Stats Overlay, and OBS!
class SidecarManager {
 public:
  using FrameCallback = std::function<void(const uint8_t* bgra, int w, int h, int stride)>;

  ~SidecarManager() { stopUxPlay(); }

  static std::wstring uxplayDir() {
    return knownFolder(FOLDERID_LocalAppData, L"AGMirror2\\uxplay");
  }

  static std::wstring findInDir(const std::wstring& root) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::exists(root, ec)) return {};
    for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); ++it) {
      if (ec) { ec.clear(); continue; }
      if (it->is_regular_file(ec)) {
        std::wstring name = it->path().filename().wstring();
        std::wstring lower = name;
        for (auto& ch : lower) ch = towlower(ch);
        if (lower == L"uxplay.exe") return it->path().wstring();
      }
    }
    return {};
  }

  static std::wstring findUxPlayExe() {
    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir = exe;
    size_t slash = dir.find_last_of(L"\\/");
    dir = (slash != std::wstring::npos ? dir.substr(0, slash + 1) : L"");
    std::wstring found = findInDir(dir);
    if (!found.empty()) return found;
    return findInDir(uxplayDir());
  }

  bool isUxPlayRunning() const {
    if (!uxProc_) return false;
    DWORD code = 0;
    return GetExitCodeProcess(uxProc_, &code) && code == STILL_ACTIVE;
  }

  DWORD getPid() const { return uxPid_; }

  bool startUxPlay(const std::string& serverName, bool use4kHevc, int fps,
                   const std::string& pin, bool muteAudio, bool bridgeCapture,
                   FrameCallback onFrame) {
    stopUxPlay();
    std::wstring exe = findUxPlayExe();
    if (exe.empty()) return false;

    std::wstring args = L"-n \"" + utf8ToWide(serverName.empty() ? "AG-Mirror-PC" : serverName) + L"\"";
    if (use4kHevc) args += L" -h265 -s 3840x2160";
    else args += L" -s 1920x1080";
    args += L" -fps " + std::to_wstring(fps >= 60 ? 60 : 30);
    if (!pin.empty()) args += L" -pw \"" + utf8ToWide(pin) + L"\"";
    if (muteAudio) args += L" -as 0";

    std::wstring cmd = L"\"" + exe + L"\" " + args;
    std::wstring workDir = exe.substr(0, exe.find_last_of(L"\\/"));
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, workDir.c_str(), &si, &pi))
      return false;
    CloseHandle(pi.hThread);
    uxProc_ = pi.hProcess;
    uxPid_ = pi.dwProcessId;
    onFrame_ = std::move(onFrame);

    if (bridgeCapture) {
      capturing_ = true;
      capThread_ = std::thread([this] { captureLoop(); });
    }
    return true;
  }

  void setBridgeEnabled(bool on, FrameCallback onFrame) {
    onFrame_ = std::move(onFrame);
    if (on && isUxPlayRunning() && !capturing_) {
      capturing_ = true;
      capThread_ = std::thread([this] { captureLoop(); });
    } else if (!on && capturing_) {
      capturing_ = false;
      if (capThread_.joinable()) capThread_.join();
    }
  }

  void stopUxPlay() {
    capturing_ = false;
    if (capThread_.joinable()) capThread_.join();
    if (!uxProc_) return;
    TerminateProcess(uxProc_, 0);
    WaitForSingleObject(uxProc_, 1500);
    CloseHandle(uxProc_);
    uxProc_ = nullptr;
    uxPid_ = 0;
  }

  int bridgedW() const { return bW_.load(); }
  int bridgedH() const { return bH_.load(); }
  double bridgedFps() const { return bFps_.load(); }

  static void downloadUxPlayAsync() {
    std::wstring dst = uxplayDir();
    std::wstring ps =
        L"-NoProfile -ExecutionPolicy Bypass -Command \""
        L"$ErrorActionPreference = 'Stop'; "
        L"Write-Host 'Downloading AirPlay 2 Engine (UxPlay 2.0.0.1736)...' -ForegroundColor Cyan; "
        L"$zip = '" + dst + L"\\uxplay.zip'; "
        L"Invoke-WebRequest -Uri 'https://github.com/leapbtw/uxplay-windows/releases/download/2.0.0.1736/uxplay-windows.zip' -OutFile $zip -UseBasicParsing; "
        L"Write-Host 'Extracting...' -ForegroundColor Cyan; "
        L"Expand-Archive -Path $zip -DestinationPath '" + dst + L"' -Force; "
        L"Remove-Item $zip -Force; "
        L"Write-Host 'Done! Click Start AirPlay 2 in AG Mirror 2.' -ForegroundColor Green; "
        L"Pause\"";
    ShellExecuteW(nullptr, L"open", L"powershell.exe", ps.c_str(), nullptr, SW_SHOWNORMAL);
  }

  static void openSpoutPluginPage() {
    ShellExecuteW(nullptr, L"open", L"https://github.com/Off-World-Live/obs-spout2-plugin/releases", nullptr, nullptr, SW_SHOWNORMAL);
  }

 private:
  struct FindCtx { DWORD pid; HWND best; long bestArea; };
  static BOOL CALLBACK enumWinProc(HWND hwnd, LPARAM lp) {
    auto* ctx = reinterpret_cast<FindCtx*>(lp);
    DWORD wpid = 0;
    GetWindowThreadProcessId(hwnd, &wpid);
    if (wpid != ctx->pid) return TRUE;
    if (!IsWindowVisible(hwnd)) return TRUE;
    RECT rc{}; GetClientRect(hwnd, &rc);
    long w = rc.right - rc.left, h = rc.bottom - rc.top;
    if (w < 160 || h < 120) return TRUE;
    long area = w * h;
    if (area > ctx->bestArea) { ctx->bestArea = area; ctx->best = hwnd; }
    return TRUE;
  }

  HWND findUxWindow() const {
    if (!uxPid_) return nullptr;
    FindCtx ctx{uxPid_, nullptr, 0};
    EnumWindows(enumWinProc, reinterpret_cast<LPARAM>(&ctx));
    return ctx.best;
  }

  void captureLoop() {
    HDC memDc = nullptr;
    HBITMAP dib = nullptr;
    void* bits = nullptr;
    int bw = 0, bh = 0;
    uint64_t frames = 0, t0 = nowNs();

    while (capturing_ && isUxPlayRunning()) {
      HWND target = findUxWindow();
      if (!target) { bW_ = 0; bH_ = 0; bFps_ = 0; Sleep(250); continue; }
      RECT rc{}; GetClientRect(target, &rc);
      int w = rc.right - rc.left, h = rc.bottom - rc.top;
      if (w < 64 || h < 64) { Sleep(50); continue; }
      w = std::min(w, 3840); h = std::min(h, 2160);

      if (!memDc || bw != w || bh != h) {
        if (dib) { DeleteObject(dib); dib = nullptr; }
        if (!memDc) memDc = CreateCompatibleDC(nullptr);
        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h;  // top-down BGRA
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        dib = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!dib || !bits) { Sleep(50); continue; }
        SelectObject(memDc, dib);
        bw = w; bh = h;
      }

      // PW_RENDERFULLCONTENT (2) captures Direct3D11/GStreamer swapchains cleanly even behind other windows!
      BOOL ok = PrintWindow(target, memDc, 2);
      if (!ok) {
        HDC src = GetDC(target);
        if (src) { ok = BitBlt(memDc, 0, 0, w, h, src, 0, 0, SRCCOPY); ReleaseDC(target, src); }
      }
      if (ok && bits && onFrame_) {
        onFrame_(static_cast<const uint8_t*>(bits), w, h, w * 4);
        bW_ = w; bH_ = h;
        frames++;
        uint64_t t = nowNs();
        double dt = double(t - t0) / 1e9;
        if (dt >= 0.5) { bFps_ = double(frames) / dt; frames = 0; t0 = t; }
      }
      Sleep(16);  // ~60 fps capture pacing
    }
    if (dib) DeleteObject(dib);
    if (memDc) DeleteDC(memDc);
    bW_ = 0; bH_ = 0; bFps_ = 0;
  }

  HANDLE uxProc_ = nullptr;
  DWORD uxPid_ = 0;
  std::atomic<bool> capturing_{false};
  std::thread capThread_;
  FrameCallback onFrame_;
  std::atomic<int> bW_{0}, bH_{0};
  std::atomic<double> bFps_{0.0};
};

}  // namespace ssr
