#pragma once
#include "decoder.h"
#include "spout_out.h"
#include "vcam_writer.h"
#include "mjpeg_server.h"

#include <d3dcompiler.h>
#include <dxgi1_5.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace ssr {

// AG Mirror 2 Renderer:
//   - Fixed 180-deg landscape orientation mapping (rot 1/3 swapped to match ReplayKit!)
//   - Renders FULL decoded resolution (up to 4K 3840x2160!) to offscreen outTex_ for Virtual Camera + Spout2
//     so minimizing or shrinking the PC preview window NEVER degrades OBS Virtual Camera quality!
//   - Accepts EITHER decoded D3D11VA/SW NV12 sessions OR bridged AirPlay 2 (UxPlay 4K HEVC) BGRA frames!
//   - Optional burn-in Stats Overlay rendered directly onto outTex_ when burnOverlay is toggled ON
//   - Supports CAS-style sharpening, Chroma Key Green/Magenta BG, rounded bezel, and OBS BitBlt-Safe GDI!
static const char* kHlslShader = R"(
cbuffer CB : register(b0) {
  int rot;
  int flipH;
  int fullRange;
  int matrixId;
  float2 uvScale;
  float sharpenAmt;
  int bezelOn;
};
Texture2D ty : register(t0);
Texture2D tuv : register(t1);
SamplerState ss : register(s0);

struct VO { float4 p : SV_Position; float2 uv : TEXCOORD0; };
VO vs(uint id : SV_VertexID) {
  VO o;
  float2 t = float2((id << 1) & 2, id & 2);
  o.uv = t;
  o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
  return o;
}

float2 mapUv(float2 u) {
  if (flipH != 0) u.x = 1.0 - u.x;
  float2 s = u;
  if (rot == 1)      s = float2(1.0 - u.y, u.x);
  else if (rot == 2) s = float2(1.0 - u.x, 1.0 - u.y);
  else if (rot == 3) s = float2(u.y, 1.0 - u.x);
  s = clamp(s, float2(0.0, 0.0), float2(1.0, 1.0)) * uvScale;
  return min(s, uvScale - float2(0.0005, 0.0005));
}

float3 yuvToRgb(float y, float2 c) {
  if (fullRange != 0) {
    c -= float2(128.0 / 255.0, 128.0 / 255.0);
  } else {
    y = (y - 16.0 / 255.0) * (255.0 / 219.0);
    c = (c - 128.0 / 255.0) * (255.0 / 224.0);
  }
  if (matrixId == 1) return saturate(float3(y + 1.4020 * c.y, y - 0.344136 * c.x - 0.714136 * c.y, y + 1.7720 * c.x));
  if (matrixId == 2) return saturate(float3(y + 1.4746 * c.y, y - 0.16455 * c.x - 0.57135 * c.y, y + 1.8814 * c.x));
  return saturate(float3(y + 1.5748 * c.y, y - 0.1873 * c.x - 0.4681 * c.y, y + 1.8556 * c.x));
}

float4 ps(VO i) : SV_Target {
  float2 s = mapUv(i.uv);
  float y = ty.Sample(ss, s).r;
  float2 c = tuv.Sample(ss, s).rg;
  if (sharpenAmt > 0.01) {
    uint tw, th; ty.GetDimensions(tw, th);
    float2 px = float2(1.0 / max(tw, 1), 1.0 / max(th, 1));
    float yL = ty.Sample(ss, clamp(s - float2(px.x, 0), float2(0,0), uvScale)).r;
    float yR = ty.Sample(ss, clamp(s + float2(px.x, 0), float2(0,0), uvScale)).r;
    float yU = ty.Sample(ss, clamp(s - float2(0, px.y), float2(0,0), uvScale)).r;
    float yD = ty.Sample(ss, clamp(s + float2(0, px.y), float2(0,0), uvScale)).r;
    y = saturate(y + (y - 0.25 * (yL + yR + yU + yD)) * sharpenAmt);
  }
  float3 rgb = yuvToRgb(y, c);
  if (bezelOn != 0) {
    float2 q = abs(i.uv - 0.5) - float2(0.47, 0.47);
    float d = length(max(q, 0.0)) - 0.03;
    if (d > 0.0) discard;
    if (d > -0.008) rgb = lerp(rgb, float3(0.28, 0.30, 0.36), 0.85);
  }
  return float4(rgb, 1.0);
}
)";

static const char* kBlitPs = R"(
Texture2D tSrc : register(t0);
SamplerState ss : register(s0);
struct VO { float4 p : SV_Position; float2 uv : TEXCOORD0; };
float4 psBlit(VO i) : SV_Target { return tSrc.Sample(ss, i.uv); }
)";

static const char* kOverlayPs = R"(
Texture2D tOvl : register(t0);
SamplerState ss : register(s0);
struct VO { float4 p : SV_Position; float2 uv : TEXCOORD0; };
float4 psOvl(VO i) : SV_Target { return tOvl.Sample(ss, i.uv); }
)";

struct alignas(16) ShaderCB {
  int rot = 0, flipH = 0, fullRange = 0, matrixId = 0;
  float uvScaleX = 1.0f, uvScaleY = 1.0f, sharpenAmt = 0.35f;
  int bezelOn = 0;
};

struct RenderTile {
  VideoSurface* surface = nullptr;
  int streamRot = 0;
  bool focused = false;
  RECT rect{};
};

inline int resolveRotation(int streamRot, int rotMode) {
  switch (rotMode) {
    case 1: return (streamRot & 1) ? ((streamRot + 2) & 3) : streamRot;
    case 2: return 0; case 3: return 1; case 4: return 2; case 5: return 3;
    default: return streamRot & 3;
  }
}

class Renderer {
 public:
  ComPtr<ID3D11Device> dev;
  ComPtr<ID3D11DeviceContext> ctx;
  std::recursive_mutex d3dLock;
  bool tearingSupported = false;

  SpoutOut spout;
  VCamWriter vcam;
  MjpegServer mjpeg;

  int bw = 1, bh = 1;
  int outW = 0, outH = 0;   // Actual output texture dims fed to VCam/Spout2!
  int scaleMode = 0;
  int rotMode = 0;
  bool flipH = false;
  int colorMode = 0;
  int sharpen = 1;
  int bgMode = 0;
  bool bezelFrame = false;
  int obsCompatMode = 0;
  bool burnOverlay = false;
  float zoom = 1.0f, panX = 0.0f, panY = 0.0f;

  // AirPlay 2 (UxPlay) bridged BGRA frame staging
  void submitBridgeBgra(const uint8_t* bgra, int w, int h, int stride) {
    if (!bgra || w <= 0 || h <= 0) return;
    std::lock_guard<std::mutex> lk(bridgeMu_);
    bridgeW_ = w; bridgeH_ = h;
    bridgeBuf_.resize(size_t(w) * size_t(h) * 4);
    for (int y = 0; y < h; ++y)
      memcpy(bridgeBuf_.data() + size_t(y) * size_t(w) * 4, bgra + size_t(y) * size_t(stride), size_t(w) * 4);
    bridgeDirty_ = true;
    bridgeValid_ = true;
  }
  void clearBridge() {
    std::lock_guard<std::mutex> lk(bridgeMu_);
    bridgeValid_ = false; bridgeDirty_ = false; bridgeBuf_.clear(); bridgeW_ = bridgeH_ = 0;
  }

  // Burn-in overlay text updated from main.cpp timer
  void setOverlayText(const std::string& text) {
    std::lock_guard<std::mutex> lk(ovlMu_);
    if (text != ovlText_) { ovlText_ = text; ovlDirty_ = true; }
  }

  bool init(HWND hwnd, int compatMode) {
    hwnd_ = hwnd; obsCompatMode = compatMode;
    UINT flags = D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL flOut{}, levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                   levels, 2, D3D11_SDK_VERSION, &dev, &flOut, &ctx);
    if (FAILED(hr)) {
      hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                             nullptr, 0, D3D11_SDK_VERSION, &dev, &flOut, &ctx);
      if (FAILED(hr)) return false;
    }
    ComPtr<ID3D10Multithread> mt;
    if (SUCCEEDED(dev.As(&mt))) mt->SetMultithreadProtected(TRUE);

    ComPtr<IDXGIDevice> dd; dev.As(&dd);
    ComPtr<IDXGIAdapter> ad; dd->GetAdapter(&ad);
    ComPtr<IDXGIFactory2> fac2; ad->GetParent(IID_PPV_ARGS(&fac2));
    ComPtr<IDXGIFactory5> fac5;
    if (SUCCEEDED(fac2.As(&fac5))) {
      BOOL allow = FALSE;
      if (SUCCEEDED(fac5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof(allow))))
        tearingSupported = (allow == TRUE);
    }

    DXGI_SWAP_CHAIN_DESC1 d{};
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM; d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; d.BufferCount = 2;
    d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD; d.Scaling = DXGI_SCALING_NONE;
    if (tearingSupported) d.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

    RECT rc{}; GetClientRect(hwnd, &rc);
    d.Width = UINT(std::max<LONG>(rc.right, 1)); d.Height = UINT(std::max<LONG>(rc.bottom, 1));
    if (FAILED(fac2->CreateSwapChainForHwnd(dev.Get(), hwnd, &d, nullptr, nullptr, &sc_))) return false;
    fac2->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);

    ComPtr<ID3DBlob> vb, pb, bb, ob, err;
    if (FAILED(D3DCompile(kHlslShader, strlen(kHlslShader), nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vb, &err))) return false;
    if (FAILED(D3DCompile(kHlslShader, strlen(kHlslShader), nullptr, nullptr, nullptr, "ps", "ps_5_0", 0, 0, &pb, &err))) return false;
    if (FAILED(D3DCompile(kBlitPs, strlen(kBlitPs), nullptr, nullptr, nullptr, "psBlit", "ps_5_0", 0, 0, &bb, &err))) return false;
    if (FAILED(D3DCompile(kOverlayPs, strlen(kOverlayPs), nullptr, nullptr, nullptr, "psOvl", "ps_5_0", 0, 0, &ob, &err))) return false;
    dev->CreateVertexShader(vb->GetBufferPointer(), vb->GetBufferSize(), nullptr, &vs_);
    dev->CreatePixelShader(pb->GetBufferPointer(), pb->GetBufferSize(), nullptr, &ps_);
    dev->CreatePixelShader(bb->GetBufferPointer(), bb->GetBufferSize(), nullptr, &psBlit_);
    dev->CreatePixelShader(ob->GetBufferPointer(), ob->GetBufferSize(), nullptr, &psOvl_);

    D3D11_SAMPLER_DESC sd{}; sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    dev->CreateSamplerState(&sd, &smp_);

    D3D11_BUFFER_DESC bd{}; bd.ByteWidth = sizeof(ShaderCB); bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    dev->CreateBuffer(&bd, nullptr, &cb_);

    D3D11_BLEND_DESC bld{};
    bld.RenderTarget[0].BlendEnable = TRUE;
    bld.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bld.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bld.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bld.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bld.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bld.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bld.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    dev->CreateBlendState(&bld, &alphaBlend_);

    spout.init(dev.Get());
    return resize(int(d.Width), int(d.Height));
  }

  bool resize(int w, int h) {
    if (!sc_ || w <= 0 || h <= 0) return true;
    std::lock_guard<std::recursive_mutex> dl(d3dLock);
    rtv_.Reset(); gdiStage_.Reset();
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    UINT fl = tearingSupported ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    if (FAILED(sc_->ResizeBuffers(0, UINT(w), UINT(h), DXGI_FORMAT_UNKNOWN, fl))) return false;
    ComPtr<ID3D11Texture2D> bb; sc_->GetBuffer(0, IID_PPV_ARGS(&bb));
    if (FAILED(dev->CreateRenderTargetView(bb.Get(), nullptr, &rtv_))) return false;
    bw = w; bh = h;
    return true;
  }

  void ensureOutTex(int w, int h) {
    w = std::clamp(w, 16, 3840); h = std::clamp(h, 16, 2160);
    if (outTex_ && outW == w && outH == h) return;
    outSrv_.Reset(); outRtv_.Reset(); outTex_.Reset();
    D3D11_TEXTURE2D_DESC td{};
    td.Width = UINT(w); td.Height = UINT(h); td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &outTex_))) {
      dev->CreateRenderTargetView(outTex_.Get(), nullptr, &outRtv_);
      dev->CreateShaderResourceView(outTex_.Get(), nullptr, &outSrv_);
      outW = w; outH = h;
    }
  }

  void draw(std::vector<RenderTile>& tiles, int streamFps = 60, bool useBridge = false) {
    if (!rtv_) return;
    std::lock_guard<std::recursive_mutex> dl(d3dLock);

    // Pick full decoded resolution for single-device or AirPlay 2 bridge so VCam/Spout2 NEVER shrink!
    int targetW = std::max(bw, 16), targetH = std::max(bh, 16);
    if (useBridge) {
      std::lock_guard<std::mutex> lk(bridgeMu_);
      if (bridgeValid_ && bridgeW_ > 0 && bridgeH_ > 0) { targetW = bridgeW_; targetH = bridgeH_; }
    } else if (tiles.size() == 1 && tiles[0].surface) {
      std::lock_guard<std::mutex> sl(tiles[0].surface->mu);
      if (tiles[0].surface->valid && tiles[0].surface->contentW > 0 && tiles[0].surface->contentH > 0) {
        int rot = resolveRotation(tiles[0].streamRot, rotMode);
        targetW = (rot & 1) ? tiles[0].surface->contentH : tiles[0].surface->contentW;
        targetH = (rot & 1) ? tiles[0].surface->contentW : tiles[0].surface->contentH;
      }
    }
    ensureOutTex(targetW, targetH);
    if (!outRtv_ || !outTex_) return;

    float clear[4] = {0.04f, 0.04f, 0.055f, 1.0f};
    if (bgMode == 1) { clear[0] = 0; clear[1] = 0; clear[2] = 0; }
    else if (bgMode == 2) { clear[0] = 0; clear[1] = 1; clear[2] = 0; }
    else if (bgMode == 3) { clear[0] = 1; clear[1] = 0; clear[2] = 1; }

    ctx->OMSetRenderTargets(1, outRtv_.GetAddressOf(), nullptr);
    ctx->ClearRenderTargetView(outRtv_.Get(), clear);

    if (useBridge) {
      bool uploaded = false;
      {
        std::lock_guard<std::mutex> lk(bridgeMu_);
        if (bridgeValid_ && bridgeW_ > 0 && bridgeH_ > 0) {
          if (bridgeDirty_) {
            if (!bridgeTex_ || bTexW_ != bridgeW_ || bTexH_ != bridgeH_) {
              bridgeSrv_.Reset(); bridgeTex_.Reset();
              D3D11_TEXTURE2D_DESC td{};
              td.Width = UINT(bridgeW_); td.Height = UINT(bridgeH_);
              td.MipLevels = 1; td.ArraySize = 1; td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
              td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DYNAMIC;
              td.BindFlags = D3D11_BIND_SHADER_RESOURCE; td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
              if (SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &bridgeTex_))) {
                dev->CreateShaderResourceView(bridgeTex_.Get(), nullptr, &bridgeSrv_);
                bTexW_ = bridgeW_; bTexH_ = bridgeH_;
              }
            }
            if (bridgeTex_) {
              D3D11_MAPPED_SUBRESOURCE m{};
              if (SUCCEEDED(ctx->Map(bridgeTex_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
                for (int y = 0; y < bridgeH_; ++y)
                  memcpy(static_cast<uint8_t*>(m.pData) + size_t(y) * m.RowPitch,
                         bridgeBuf_.data() + size_t(y) * size_t(bridgeW_) * 4, size_t(bridgeW_) * 4);
                ctx->Unmap(bridgeTex_.Get(), 0);
              }
            }
            bridgeDirty_ = false;
          }
          uploaded = (bridgeSrv_ != nullptr);
        }
      }
      if (uploaded) {
        D3D11_VIEWPORT vp{0, 0, float(outW), float(outH), 0, 1};
        ctx->RSSetViewports(1, &vp);
        D3D11_RECT sr{0, 0, outW, outH}; ctx->RSSetScissorRects(1, &sr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->IASetInputLayout(nullptr);
        ctx->VSSetShader(vs_.Get(), nullptr, 0); ctx->PSSetShader(psBlit_.Get(), nullptr, 0);
        ctx->PSSetSamplers(0, 1, smp_.GetAddressOf());
        ctx->PSSetShaderResources(0, 1, bridgeSrv_.GetAddressOf());
        ctx->Draw(3, 0);
        ID3D11ShaderResourceView* nullS = nullptr; ctx->PSSetShaderResources(0, 1, &nullS);
      }
    } else if (!tiles.empty()) {
      const size_t n = tiles.size();
      int cols = (n == 1) ? 1 : 2, rows = (n <= 2) ? 1 : 2;
      int cellW = std::max(1, outW / cols), cellH = std::max(1, outH / rows);
      int gap = (n > 1) ? 4 : 0;

      ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->IASetInputLayout(nullptr);
      ctx->VSSetShader(vs_.Get(), nullptr, 0); ctx->PSSetShader(ps_.Get(), nullptr, 0);
      ctx->PSSetConstantBuffers(0, 1, cb_.GetAddressOf()); ctx->PSSetSamplers(0, 1, smp_.GetAddressOf());

      for (size_t i = 0; i < n && i < 4; ++i) {
        int col = int(i) % cols, row = int(i) / cols;
        int cx = col * cellW + gap / 2, cy = row * cellH + gap / 2;
        int cw = std::max(1, cellW - gap), ch = std::max(1, cellH - gap);
        // Hit-test rect mapped to window coordinates
        tiles[i].rect = {int(double(cx) * bw / outW), int(double(cy) * bh / outH),
                         int(double(cx + cw) * bw / outW), int(double(cy + ch) * bh / outH)};
        VideoSurface* surf = tiles[i].surface;
        if (!surf) continue;
        std::lock_guard<std::mutex> sl(surf->mu);
        if (!surf->valid) continue;

        if (!surf->isGpu && surf->swDirty && surf->swW >= 2 && surf->swH >= 2) {
          if (surf->texW != UINT(surf->swW) || surf->texH != UINT(surf->swH) || !surf->cpuY) {
            surf->srvY.Reset(); surf->srvUV.Reset(); surf->cpuY.Reset(); surf->cpuUV.Reset();
            D3D11_TEXTURE2D_DESC d{};
            d.Width = UINT(surf->swW); d.Height = UINT(surf->swH); d.MipLevels = d.ArraySize = 1;
            d.Format = DXGI_FORMAT_R8_UNORM; d.SampleDesc.Count = 1;
            d.Usage = D3D11_USAGE_DYNAMIC; d.BindFlags = D3D11_BIND_SHADER_RESOURCE; d.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            dev->CreateTexture2D(&d, nullptr, &surf->cpuY);
            d.Width = UINT(surf->swW / 2); d.Height = UINT(surf->swH / 2); d.Format = DXGI_FORMAT_R8G8_UNORM;
            dev->CreateTexture2D(&d, nullptr, &surf->cpuUV);
            if (surf->cpuY) dev->CreateShaderResourceView(surf->cpuY.Get(), nullptr, &surf->srvY);
            if (surf->cpuUV) dev->CreateShaderResourceView(surf->cpuUV.Get(), nullptr, &surf->srvUV);
            surf->texW = UINT(surf->swW); surf->texH = UINT(surf->swH);
          }
          D3D11_MAPPED_SUBRESOURCE m{};
          if (surf->cpuY && SUCCEEDED(ctx->Map(surf->cpuY.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            for (int y = 0; y < surf->swH; ++y) memcpy((uint8_t*)m.pData + size_t(y) * m.RowPitch, &surf->swY[size_t(y) * surf->swW], surf->swW);
            ctx->Unmap(surf->cpuY.Get(), 0);
          }
          if (surf->cpuUV && SUCCEEDED(ctx->Map(surf->cpuUV.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            for (int y = 0; y < surf->swH / 2; ++y) memcpy((uint8_t*)m.pData + size_t(y) * m.RowPitch, &surf->swUV[size_t(y) * surf->swW], surf->swW);
            ctx->Unmap(surf->cpuUV.Get(), 0);
          }
          surf->swDirty = false;
        }
        if (!surf->srvY || !surf->srvUV || surf->texW == 0 || surf->texH == 0) continue;

        int rot = resolveRotation(tiles[i].streamRot, rotMode);
        float iw = float((rot & 1) ? surf->contentH : surf->contentW);
        float ih = float((rot & 1) ? surf->contentW : surf->contentH);
        if (iw < 1.0f || ih < 1.0f) continue;

        float W = float(cw), H = float(ch), vw = W, vh = H;
        if (scaleMode == 1) { vw = W; vh = H; }
        else {
          float s = (scaleMode == 0) ? std::min(W / iw, H / ih) : (scaleMode == 2) ? std::max(W / iw, H / ih) : 1.0f;
          vw = iw * s; vh = ih * s;
        }
        float z = (n == 1) ? zoom : 1.0f;
        float px = (n == 1) ? panX : 0.0f, py = (n == 1) ? panY : 0.0f;
        vw *= z; vh *= z;
        D3D11_VIEWPORT vp{float(cx) + (W - vw) * 0.5f + px, float(cy) + (H - vh) * 0.5f + py, vw, vh, 0, 1};
        ctx->RSSetViewports(1, &vp);
        D3D11_RECT sr{cx, cy, cx + cw, cy + ch}; ctx->RSSetScissorRects(1, &sr);

        ShaderCB cb{};
        cb.rot = rot; cb.flipH = flipH ? 1 : 0;
        cb.fullRange = (colorMode == 1) ? 1 : (colorMode == 2) ? 0 : (surf->fullRange ? 1 : 0);
        cb.matrixId = surf->colorMatrix;
        cb.uvScaleX = std::clamp(float(surf->contentW) / float(surf->texW), 0.01f, 1.0f);
        cb.uvScaleY = std::clamp(float(surf->contentH) / float(surf->texH), 0.01f, 1.0f);
        cb.sharpenAmt = (sharpen == 1) ? 0.35f : (sharpen == 2) ? 0.75f : 0.0f;
        cb.bezelOn = bezelFrame ? 1 : 0;
        ctx->UpdateSubresource(cb_.Get(), 0, nullptr, &cb, 0, 0);
        ID3D11ShaderResourceView* srvs[2] = {surf->srvY.Get(), surf->srvUV.Get()};
        ctx->PSSetShaderResources(0, 2, srvs);
        ctx->Draw(3, 0);
        ID3D11ShaderResourceView* nulls[2] = {nullptr, nullptr};
        ctx->PSSetShaderResources(0, 2, nulls);
      }
    }

    // Optional Burn-in Stats Overlay directly onto outTex_ (shows in Virtual Camera, Spout2, MJPEG & OBS!)
    if (burnOverlay) compositeBurnOverlay();

    // 1) Spout2 zero-copy VRAM output (full decoded resolution up to 4K!)
    spout.send(outTex_.Get());

    // 2) Virtual Camera shared memory (full decoded resolution up to 4K!)
    if (vcam.enabled) vcam.writeFromGpu(dev.Get(), ctx.Get(), outTex_.Get(), streamFps);

    // 3) Present to window (mode 0 = WGC-safe Flip no tearing; mode 1 = BitBlt-Safe GDI; mode 2 = Tearing)
    if (obsCompatMode == 1 && hwnd_) {
      if (!gdiStage_ || stW_ != outW || stH_ != outH) {
        gdiStage_.Reset();
        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = UINT(outW); sd.Height = UINT(outH); sd.MipLevels = 1; sd.ArraySize = 1;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &gdiStage_))) { stW_ = outW; stH_ = outH; }
      }
      if (gdiStage_) {
        ctx->CopyResource(gdiStage_.Get(), outTex_.Get());
        D3D11_MAPPED_SUBRESOURCE m{};
        if (SUCCEEDED(ctx->Map(gdiStage_.Get(), 0, D3D11_MAP_READ, 0, &m))) {
          if (mjpeg.running.load()) mjpeg.submitBgra(static_cast<const uint8_t*>(m.pData), outW, outH, int(m.RowPitch));
          HDC hdc = GetDC(hwnd_);
          if (hdc) {
            BITMAPINFO bmi{}; bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = int(m.RowPitch / 4); bmi.bmiHeader.biHeight = -outH;
            bmi.bmiHeader.biPlanes = 1; bmi.bmiHeader.biBitCount = 32; bmi.bmiHeader.biCompression = BI_RGB;
            SetStretchBltMode(hdc, HALFTONE);
            StretchDIBits(hdc, 0, 0, bw, bh, 0, 0, outW, outH, m.pData, &bmi, DIB_RGB_COLORS, SRCCOPY);
            ReleaseDC(hwnd_, hdc);
          }
          ctx->Unmap(gdiStage_.Get(), 0);
        }
      }
    } else {
      if (mjpeg.running.load()) {
        if (!gdiStage_ || stW_ != outW || stH_ != outH) {
          gdiStage_.Reset();
          D3D11_TEXTURE2D_DESC sd{};
          sd.Width = UINT(outW); sd.Height = UINT(outH); sd.MipLevels = 1; sd.ArraySize = 1;
          sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; sd.SampleDesc.Count = 1;
          sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
          if (SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &gdiStage_))) { stW_ = outW; stH_ = outH; }
        }
        if (gdiStage_) {
          ctx->CopyResource(gdiStage_.Get(), outTex_.Get());
          D3D11_MAPPED_SUBRESOURCE m{};
          if (SUCCEEDED(ctx->Map(gdiStage_.Get(), 0, D3D11_MAP_READ, 0, &m))) {
            mjpeg.submitBgra(static_cast<const uint8_t*>(m.pData), outW, outH, int(m.RowPitch));
            ctx->Unmap(gdiStage_.Get(), 0);
          }
        }
      }
      ctx->OMSetRenderTargets(1, rtv_.GetAddressOf(), nullptr);
      float wClear[4] = {0.03f, 0.03f, 0.04f, 1}; ctx->ClearRenderTargetView(rtv_.Get(), wClear);
      float s = std::min(float(bw) / float(outW), float(bh) / float(outH));
      float dw = float(outW) * s, dh = float(outH) * s;
      D3D11_VIEWPORT vp{(float(bw) - dw) * 0.5f, (float(bh) - dh) * 0.5f, dw, dh, 0, 1};
      ctx->RSSetViewports(1, &vp);
      D3D11_RECT sr{0, 0, bw, bh}; ctx->RSSetScissorRects(1, &sr);
      ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->IASetInputLayout(nullptr);
      ctx->VSSetShader(vs_.Get(), nullptr, 0); ctx->PSSetShader(psBlit_.Get(), nullptr, 0);
      ctx->PSSetSamplers(0, 1, smp_.GetAddressOf());
      ctx->PSSetShaderResources(0, 1, outSrv_.GetAddressOf());
      ctx->Draw(3, 0);
      ID3D11ShaderResourceView* nullS = nullptr; ctx->PSSetShaderResources(0, 1, &nullS);
      UINT pf = (obsCompatMode == 2 && tearingSupported) ? DXGI_PRESENT_ALLOW_TEARING : 0;
      sc_->Present(0, pf);
    }
  }

  void shutdown() {
    mjpeg.stop(); vcam.close(); spout.release();
    std::lock_guard<std::recursive_mutex> dl(d3dLock);
    ovlSrv_.Reset(); ovlTex_.Reset(); alphaBlend_.Reset();
    bridgeSrv_.Reset(); bridgeTex_.Reset();
    gdiStage_.Reset(); outSrv_.Reset(); outRtv_.Reset(); outTex_.Reset();
    cb_.Reset(); smp_.Reset(); psOvl_.Reset(); psBlit_.Reset(); ps_.Reset(); vs_.Reset();
    rtv_.Reset(); sc_.Reset(); ctx.Reset(); dev.Reset();
  }

 private:
  void compositeBurnOverlay() {
    static constexpr int kOw = 620, kOh = 56;
    bool dirty = false; std::string text;
    {
      std::lock_guard<std::mutex> lk(ovlMu_);
      if (ovlText_.empty()) return;
      dirty = ovlDirty_ || !ovlTex_;
      text = ovlText_;
      ovlDirty_ = false;
    }
    if (dirty) {
      HDC dc = CreateCompatibleDC(nullptr);
      BITMAPINFO bmi{}; bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
      bmi.bmiHeader.biWidth = kOw; bmi.bmiHeader.biHeight = -kOh;
      bmi.bmiHeader.biPlanes = 1; bmi.bmiHeader.biBitCount = 32; bmi.bmiHeader.biCompression = BI_RGB;
      void* bits = nullptr;
      HBITMAP dib = CreateDIBSection(dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
      if (dib && bits) {
        SelectObject(dc, dib);
        uint32_t* px = static_cast<uint32_t*>(bits);
        for (int i = 0; i < kOw * kOh; ++i) px[i] = 0xC8101218u;  // semi-transparent dark BG
        SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(240, 246, 255));
        HFONT f = CreateFontW(15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                              OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
        HGDIOBJ of = SelectObject(dc, f);
        RECT tr{12, 8, kOw - 10, kOh - 6};
        std::wstring wt = utf8ToWide(text);
        DrawTextW(dc, wt.c_str(), -1, &tr, DT_LEFT | DT_WORDBREAK);
        SelectObject(dc, of); DeleteObject(f);
        // Set full alpha on text pixels where GDI cleared alpha byte to 0
        for (int i = 0; i < kOw * kOh; ++i) {
          uint32_t c = px[i];
          if ((c & 0xFF000000u) == 0 && (c & 0x00FFFFFFu) != 0) px[i] = c | 0xFF000000u;
        }
        if (!ovlTex_) {
          D3D11_TEXTURE2D_DESC td{};
          td.Width = kOw; td.Height = kOh; td.MipLevels = 1; td.ArraySize = 1;
          td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
          td.Usage = D3D11_USAGE_DYNAMIC; td.BindFlags = D3D11_BIND_SHADER_RESOURCE; td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
          if (SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &ovlTex_)))
            dev->CreateShaderResourceView(ovlTex_.Get(), nullptr, &ovlSrv_);
        }
        if (ovlTex_) {
          D3D11_MAPPED_SUBRESOURCE m{};
          if (SUCCEEDED(ctx->Map(ovlTex_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            for (int y = 0; y < kOh; ++y)
              memcpy(static_cast<uint8_t*>(m.pData) + size_t(y) * m.RowPitch,
                     static_cast<const uint8_t*>(bits) + size_t(y) * kOw * 4, kOw * 4);
            ctx->Unmap(ovlTex_.Get(), 0);
          }
        }
      }
      if (dib) DeleteObject(dib);
      DeleteDC(dc);
    }
    if (!ovlSrv_) return;
    float s = std::min(1.5f, std::max(0.75f, float(outW) / 1280.0f));
    D3D11_VIEWPORT vp{16.0f, 16.0f, float(kOw) * s, float(kOh) * s, 0, 1};
    ctx->RSSetViewports(1, &vp);
    D3D11_RECT sr{0, 0, outW, outH}; ctx->RSSetScissorRects(1, &sr);
    float bf[4] = {0, 0, 0, 0};
    ctx->OMSetBlendState(alphaBlend_.Get(), bf, 0xFFFFFFFF);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->IASetInputLayout(nullptr);
    ctx->VSSetShader(vs_.Get(), nullptr, 0); ctx->PSSetShader(psOvl_.Get(), nullptr, 0);
    ctx->PSSetSamplers(0, 1, smp_.GetAddressOf());
    ctx->PSSetShaderResources(0, 1, ovlSrv_.GetAddressOf());
    ctx->Draw(3, 0);
    ID3D11ShaderResourceView* nullS = nullptr; ctx->PSSetShaderResources(0, 1, &nullS);
    ctx->OMSetBlendState(nullptr, bf, 0xFFFFFFFF);
  }

  HWND hwnd_ = nullptr;
  ComPtr<IDXGISwapChain1> sc_;
  ComPtr<ID3D11RenderTargetView> rtv_;
  ComPtr<ID3D11Texture2D> outTex_;
  ComPtr<ID3D11RenderTargetView> outRtv_;
  ComPtr<ID3D11ShaderResourceView> outSrv_;
  ComPtr<ID3D11Texture2D> gdiStage_;
  int stW_ = 0, stH_ = 0;

  std::mutex bridgeMu_;
  std::vector<uint8_t> bridgeBuf_;
  int bridgeW_ = 0, bridgeH_ = 0, bTexW_ = 0, bTexH_ = 0;
  bool bridgeDirty_ = false, bridgeValid_ = false;
  ComPtr<ID3D11Texture2D> bridgeTex_;
  ComPtr<ID3D11ShaderResourceView> bridgeSrv_;

  std::mutex ovlMu_;
  std::string ovlText_;
  bool ovlDirty_ = false;
  ComPtr<ID3D11Texture2D> ovlTex_;
  ComPtr<ID3D11ShaderResourceView> ovlSrv_;
  ComPtr<ID3D11BlendState> alphaBlend_;

  ComPtr<ID3D11VertexShader> vs_;
  ComPtr<ID3D11PixelShader> ps_, psBlit_, psOvl_;
  ComPtr<ID3D11SamplerState> smp_;
  ComPtr<ID3D11Buffer> cb_;
};

}  // namespace ssr
