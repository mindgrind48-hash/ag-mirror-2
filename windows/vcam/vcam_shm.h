#pragma once
#include <cstdint>

namespace vcam {

// Shared memory layout between AGMirrorReceiver.exe (writer) and AGMirrorVCam.dll (reader).
// Supports up to true 4K (3840x2160) BGRA, lazily allocated only when Virtual Camera is enabled.
static constexpr wchar_t kShmName[] = L"Local\\AGMirrorVCamV3";
static constexpr uint32_t kMagic = 0x41474D33u;  // "AGM3"
static constexpr uint32_t kMaxW = 3840;
static constexpr uint32_t kMaxH = 2160;
static constexpr uint32_t kMaxPixelsBytes = kMaxW * kMaxH * 4;

struct alignas(16) SharedHeader {
  volatile uint32_t magic;
  volatile uint32_t seq;        // Odd = writer updating, Even = ready frame
  volatile uint32_t width;
  volatile uint32_t height;
  volatile uint32_t stride;     // Always width * 4 (BGRA)
  volatile uint32_t fps;
  volatile uint64_t timestampNs;
};

static constexpr size_t kTotalShmBytes = sizeof(SharedHeader) + kMaxPixelsBytes;

}  // namespace vcam
