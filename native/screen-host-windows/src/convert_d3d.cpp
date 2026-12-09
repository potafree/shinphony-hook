#include "screen_host/convert.h"

namespace shs {

HRESULT VideoConverter::Init(ID3D11Device* device, int srcW, int srcH, int dstW, int dstH, const Rect* crop,
                             int ringSize) {
  device_ = device;
  device->GetImmediateContext(context_.ReleaseAndGetAddressOf());
  HRESULT hr = device_.As(&videoDevice_);
  if (FAILED(hr)) return hr;
  hr = context_.As(&videoContext_);
  if (FAILED(hr)) return hr;

  D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
  cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
  cd.InputWidth = static_cast<UINT>(srcW);
  cd.InputHeight = static_cast<UINT>(srcH);
  cd.OutputWidth = static_cast<UINT>(dstW);
  cd.OutputHeight = static_cast<UINT>(dstH);
  cd.InputFrameRate = {60, 1};
  cd.OutputFrameRate = {60, 1};
  cd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
  hr = videoDevice_->CreateVideoProcessorEnumerator(&cd, &enumerator_);
  if (FAILED(hr)) return hr;
  UINT support = 0;
  if (FAILED(enumerator_->CheckVideoProcessorFormat(DXGI_FORMAT_NV12, &support)) ||
      !(support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)) {
    return E_NOTIMPL;
  }
  hr = videoDevice_->CreateVideoProcessor(enumerator_.Get(), 0, &processor_);
  if (FAILED(hr)) return hr;

  D3D11_VIDEO_PROCESSOR_COLOR_SPACE in{};
  in.RGB_Range = 0;  // full range RGB
  videoContext_->VideoProcessorSetStreamColorSpace(processor_.Get(), 0, &in);
  D3D11_VIDEO_PROCESSOR_COLOR_SPACE outCs{};
  outCs.YCbCr_Matrix = 1;  // BT.709
  outCs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
  videoContext_->VideoProcessorSetOutputColorSpace(processor_.Get(), &outCs);
  videoContext_->VideoProcessorSetStreamFrameFormat(processor_.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
  videoContext_->VideoProcessorSetStreamAutoProcessingMode(processor_.Get(), 0, FALSE);
  // The region: only this part of the source is scaled into the output.
  RECT src{0, 0, srcW, srcH}, dst{0, 0, dstW, dstH};
  if (crop) src = RECT{crop->left, crop->top, crop->right, crop->bottom};
  videoContext_->VideoProcessorSetStreamSourceRect(processor_.Get(), 0, TRUE, &src);
  videoContext_->VideoProcessorSetStreamDestRect(processor_.Get(), 0, TRUE, &dst);
  videoContext_->VideoProcessorSetOutputTargetRect(processor_.Get(), TRUE, &dst);

  ring_.clear();
  for (int i = 0; i < ringSize; ++i) {
    D3D11_TEXTURE2D_DESC td{};
    td.Width = static_cast<UINT>(dstW);
    td.Height = static_cast<UINT>(dstH);
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_NV12;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_VIDEO_ENCODER;
    Slot slot;
    hr = device_->CreateTexture2D(&td, nullptr, &slot.texture);
    if (FAILED(hr)) {
      td.BindFlags = D3D11_BIND_RENDER_TARGET;  // drivers without the encoder bind flag
      hr = device_->CreateTexture2D(&td, nullptr, &slot.texture);
    }
    if (FAILED(hr)) return hr;
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
    ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    hr = videoDevice_->CreateVideoProcessorOutputView(slot.texture.Get(), enumerator_.Get(), &ovd, &slot.view);
    if (FAILED(hr)) return hr;
    ring_.push_back(std::move(slot));
  }
  inputTexture_ = nullptr;
  inputView_.Reset();
  return S_OK;
}

HRESULT VideoConverter::Convert(ID3D11Texture2D* src, ID3D11Texture2D** out) {
  if (src != inputTexture_ || !inputView_) {
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
    ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    inputView_.Reset();
    HRESULT hr = videoDevice_->CreateVideoProcessorInputView(src, enumerator_.Get(), &ivd, &inputView_);
    if (FAILED(hr)) return hr;
    inputTexture_ = src;
  }
  Slot& slot = ring_[next_];
  next_ = (next_ + 1) % ring_.size();
  D3D11_VIDEO_PROCESSOR_STREAM stream{};
  stream.Enable = TRUE;
  stream.pInputSurface = inputView_.Get();
  HRESULT hr = videoContext_->VideoProcessorBlt(processor_.Get(), slot.view.Get(), 0, 1, &stream);
  if (FAILED(hr)) return hr;
  // Submit the copy and the conversion now; the encoder reads the texture
  // from its own queue and would otherwise wait for our next flush.
  if (flush_) context_->Flush();
  *out = slot.texture.Get();
  return S_OK;
}

}  // namespace shs
