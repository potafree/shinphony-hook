// BGRA desktop picture -> scaled NV12 (BT.709, limited range) on the GPU with
// the D3D11 video processor, into a small ring of textures the encoder reads.
#pragma once

#include <d3d11.h>
#include <wrl/client.h>

#include <vector>

#include "screen_host/video_math.h"

namespace shs {

using Microsoft::WRL::ComPtr;

class VideoConverter {
 public:
  // crop: the part of the source (display pixels) scaled into dstW x dstH;
  // nullptr = the whole source.
  HRESULT Init(ID3D11Device* device, int srcW, int srcH, int dstW, int dstH, const Rect* crop = nullptr,
               int ringSize = 4);
  // Converts src (BGRA, srcW x srcH) into the next ring texture and returns it.
  HRESULT Convert(ID3D11Texture2D* src, ID3D11Texture2D** out);
  void set_flush(bool flush) { flush_ = flush; }

 private:
  ComPtr<ID3D11Device> device_;
  ComPtr<ID3D11DeviceContext> context_;
  ComPtr<ID3D11VideoDevice> videoDevice_;
  ComPtr<ID3D11VideoContext> videoContext_;
  ComPtr<ID3D11VideoProcessorEnumerator> enumerator_;
  ComPtr<ID3D11VideoProcessor> processor_;
  struct Slot {
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11VideoProcessorOutputView> view;
  };
  std::vector<Slot> ring_;
  size_t next_ = 0;
  bool flush_ = true;
  ID3D11Texture2D* inputTexture_ = nullptr;  // not owned; the view's source
  ComPtr<ID3D11VideoProcessorInputView> inputView_;
};

}  // namespace shs
