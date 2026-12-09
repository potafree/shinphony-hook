// The video processor crops a region (synthetic pictures, no desktop needed):
// the output is the region's size and shows the region; without a crop the
// whole picture at full size. The hardware encoder takes the region size.
#include <mfapi.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

#include "check.h"
#include "screen_host/convert.h"
#include "screen_host/d3d.h"
#include "screen_host/encoder.h"
#include "screen_host/video_math.h"

namespace {

using shs::ComPtr;

constexpr int kW = 640, kH = 360;

bool MakeDevice(ComPtr<ID3D11Device>* device, ComPtr<ID3D11DeviceContext>* context) {
  ComPtr<IDXGIFactory1> factory;
  ComPtr<IDXGIAdapter1> adapter;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) || FAILED(factory->EnumAdapters1(0, &adapter))) return false;
  return SUCCEEDED(shs::CreateVideoDevice(adapter.Get(), device, context));
}

// BGRA quadrants: top left black, top right white, bottom left grey, bottom
// right black.
ComPtr<ID3D11Texture2D> Quadrants(ID3D11Device* device) {
  std::vector<uint32_t> px(static_cast<size_t>(kW) * kH);
  for (int y = 0; y < kH; ++y) {
    for (int x = 0; x < kW; ++x) {
      const bool right = x >= kW / 2, bottom = y >= kH / 2;
      uint32_t v = 0xFF000000u;
      if (right && !bottom) v = 0xFFFFFFFFu;
      if (!right && bottom) v = 0xFF808080u;
      px[static_cast<size_t>(y) * kW + x] = v;
    }
  }
  D3D11_TEXTURE2D_DESC td{};
  td.Width = kW;
  td.Height = kH;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  D3D11_SUBRESOURCE_DATA data{px.data(), kW * 4, 0};
  ComPtr<ID3D11Texture2D> t;
  device->CreateTexture2D(&td, &data, &t);
  return t;
}

struct Luma {
  int width = 0, height = 0;
  double mean = -1;  // of the Y plane
};

Luma ReadLuma(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* nv12) {
  Luma out;
  D3D11_TEXTURE2D_DESC td{};
  nv12->GetDesc(&td);
  out.width = static_cast<int>(td.Width);
  out.height = static_cast<int>(td.Height);
  td.Usage = D3D11_USAGE_STAGING;
  td.BindFlags = 0;
  td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  td.MiscFlags = 0;
  ComPtr<ID3D11Texture2D> staging;
  if (FAILED(device->CreateTexture2D(&td, nullptr, &staging))) return out;
  context->CopyResource(staging.Get(), nv12);
  D3D11_MAPPED_SUBRESOURCE m{};
  if (FAILED(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m))) return out;
  double sum = 0;
  for (int y = 0; y < out.height; ++y) {
    const auto* row = static_cast<const uint8_t*>(m.pData) + static_cast<size_t>(y) * m.RowPitch;
    for (int x = 0; x < out.width; ++x) sum += row[x];
  }
  context->Unmap(staging.Get(), 0);
  out.mean = sum / (static_cast<double>(out.width) * out.height);
  return out;
}

Luma ConvertOnce(ID3D11Device* device, ID3D11DeviceContext* context, ID3D11Texture2D* src, const shs::Size& out,
                 const shs::Rect* crop) {
  shs::VideoConverter c;
  if (FAILED(c.Init(device, kW, kH, out.width, out.height, crop))) return {};
  ID3D11Texture2D* nv12 = nullptr;
  if (FAILED(c.Convert(src, &nv12)) || !nv12) return {};
  return ReadLuma(device, context, nv12);
}

bool Near(double v, double want) { return v > want - 6 && v < want + 6; }

TEST(ConverterCropsTheRegionOfASyntheticPicture) {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  if (!MakeDevice(&device, &context)) {
    std::printf("  converter crop: no video device, skipped\n");
    return;
  }
  ComPtr<ID3D11Texture2D> src = Quadrants(device.Get());
  CHECK(src != nullptr);
  if (!src) return;

  // The top right quadrant (white): limited-range luma 235, at its own size.
  const shs::RegionPlan tr = shs::PlanRegion(kW / 2, 0, kW / 2, kH / 2, kW, kH, kW, kH, 0, 0);
  CHECK((tr.output == shs::Size{320, 180}));
  Luma l = ConvertOnce(device.Get(), context.Get(), src.Get(), tr.output, &tr.source);
  std::printf("  region top right: %dx%d, mean Y %.1f\n", l.width, l.height, l.mean);
  CHECK(l.width == 320 && l.height == 180);
  CHECK(Near(l.mean, 235));

  // The top left quadrant (black) at 2x: luma 16, twice the region's pixels.
  const shs::RegionPlan tl = shs::PlanRegion(0, 0, kW / 4, kH / 4, kW / 2, kH / 2, kW, kH, 0, 0);
  CHECK((tl.output == shs::Size{320, 180}));
  l = ConvertOnce(device.Get(), context.Get(), src.Get(), tl.output, &tl.source);
  std::printf("  region top left at 2x: %dx%d, mean Y %.1f\n", l.width, l.height, l.mean);
  CHECK(l.width == 320 && l.height == 180);
  CHECK(Near(l.mean, 16));

  // No crop: the whole picture at full size (a quarter white, a quarter grey).
  l = ConvertOnce(device.Get(), context.Get(), src.Get(), shs::Size{kW, kH}, nullptr);
  std::printf("  whole: %dx%d, mean Y %.1f\n", l.width, l.height, l.mean);
  CHECK(l.width == kW && l.height == kH);
  CHECK(l.mean > 60 && l.mean < 110);
}

TEST(EncoderTakesTheRegionSize) {
  ComPtr<ID3D11Device> device;
  ComPtr<ID3D11DeviceContext> context;
  if (!MakeDevice(&device, &context)) {
    std::printf("  region encoder: no video device, skipped\n");
    return;
  }
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  MFStartup(MF_VERSION, MFSTARTUP_LITE);
  ComPtr<ID3D11Texture2D> src = Quadrants(device.Get());
  const shs::RegionPlan tr = shs::PlanRegion(kW / 2, 0, kW / 2, kH / 2, kW, kH, kW, kH, 0, 0);
  shs::VideoConverter c;
  CHECK(SUCCEEDED(c.Init(device.Get(), kW, kH, tr.output.width, tr.output.height, &tr.source)));
  shs::MfEncoder encoder;
  shs::EncoderConfig ec;
  ec.width = tr.output.width;
  ec.height = tr.output.height;
  std::atomic<int> frames{0}, keyframes{0};
  const HRESULT hr = encoder.Init(device.Get(), ec, [&](const shs::EncodedFrame& f) {
    ++frames;
    if (shs::PackAccessUnit(encoder.codec(), f.annexB, f.size).keyframe) ++keyframes;
  });
  if (FAILED(hr)) {
    std::printf("  region encoder: no hardware encoder (0x%08lx), skipped\n", static_cast<unsigned long>(hr));
    MFShutdown();
    return;
  }
  for (int i = 0; i < 5; ++i) {
    ID3D11Texture2D* nv12 = nullptr;
    CHECK(SUCCEEDED(c.Convert(src.Get(), &nv12)));
    CHECK(encoder.Encode(nv12, 1'000 + i * 33'333, i == 0, 500));
  }
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (frames < 5 && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  encoder.Shutdown();
  std::printf("  region encoder %dx%d: %d frames, %d keyframes\n", ec.width, ec.height, frames.load(), keyframes.load());
  CHECK(frames >= 1 && keyframes >= 1);
  MFShutdown();
}

}  // namespace
