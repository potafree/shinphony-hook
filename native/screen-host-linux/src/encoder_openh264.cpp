// OpenH264 (BSD-2-Clause, Cisco's codec_api.h): the software fallback when
// no VA-API encoder works. Screen content real-time mode, bitrate rate
// control without frame skipping, no long-term references; one slice, or
// one slice per thread (up to 4) from 720p up, so 1080p keeps up.
#include <wels/codec_api.h>

#include <algorithm>
#include <cstring>
#include <thread>

#include "screen_host/clock.h"
#include "screen_host/color.h"
#include "screen_host/encoder.h"

namespace shs {

namespace {

class OpenH264Encoder : public VideoEncoder {
 public:
  ~OpenH264Encoder() override {
    if (enc_) {
      enc_->Uninitialize();
      WelsDestroySVCEncoder(enc_);
    }
  }

  bool Init(const EncoderConfig& c, std::string* error) override {
    if (c.width < 16 || c.height < 16 || (c.width & 1) || (c.height & 1)) {
      if (error) *error = "bad size";
      return false;
    }
    config_ = c;
    if (config_.crop.right <= config_.crop.left || config_.crop.bottom <= config_.crop.top) {
      config_.crop = {0, 0, c.sourceWidth, c.sourceHeight};
    }
    if (WelsCreateSVCEncoder(&enc_) != 0 || !enc_) {
      enc_ = nullptr;
      if (error) *error = "WelsCreateSVCEncoder failed";
      return false;
    }
    int quiet = WELS_LOG_QUIET;  // its warnings would go to our stderr
    enc_->SetOption(ENCODER_OPTION_TRACE_LEVEL, &quiet);
    enc_->GetDefaultParams(&params_);
    params_.iUsageType = SCREEN_CONTENT_REAL_TIME;
    params_.iPicWidth = c.width;
    params_.iPicHeight = c.height;
    params_.iRCMode = RC_BITRATE_MODE;
    params_.fMaxFrameRate = static_cast<float>(std::max(1, c.fps));
    params_.iTemporalLayerNum = 1;
    params_.iSpatialLayerNum = 1;
    params_.bEnableFrameSkip = false;
    params_.uiIntraPeriod = static_cast<unsigned>(std::max(1, c.keyframeSeconds) * std::max(1, c.fps));
    params_.bEnableLongTermReference = false;
    params_.iNumRefFrame = 1;
    params_.eSpsPpsIdStrategy = CONSTANT_ID;
    params_.bPrefixNalAddingCtrl = false;
    const unsigned cores = std::max(1u, std::thread::hardware_concurrency());
    const int threads = c.width * c.height >= 1280 * 720 ? static_cast<int>(std::min(4u, cores)) : 1;
    params_.iMultipleThreadIdc = static_cast<unsigned short>(threads);
    params_.iEntropyCodingModeFlag = 0;
    params_.iMaxQp = 51;
    params_.iMinQp = 1;
    SSpatialLayerConfig& l = params_.sSpatialLayers[0];
    l.iVideoWidth = c.width;
    l.iVideoHeight = c.height;
    l.fFrameRate = params_.fMaxFrameRate;
    l.uiProfileIdc = PRO_BASELINE;
    l.sSliceArgument.uiSliceMode = threads > 1 ? SM_FIXEDSLCNUM_SLICE : SM_SINGLE_SLICE;
    l.sSliceArgument.uiSliceNum = static_cast<unsigned>(threads);
    // BT.709 limited range in the VUI (also rewritten after encoding).
    l.bVideoSignalTypePresent = true;
    l.uiVideoFormat = VF_UNDEF;
    l.bFullRange = false;
    l.bColorDescriptionPresent = true;
    l.uiColorPrimaries = CP_BT709;
    l.uiTransferCharacteristics = TRC_BT709;
    l.uiColorMatrix = CM_BT709;
    ApplyBitrate(c.bitsPerSecond, 1);
    if (enc_->InitializeExt(&params_) != cmResultSuccess) {
      if (error) *error = "InitializeExt failed";
      return false;
    }
    int format = videoFormatI420;
    enc_->SetOption(ENCODER_OPTION_DATAFORMAT, &format);
    bitsPerSecond_ = c.bitsPerSecond;
    i420_.Resize(c.width, c.height);
    return true;
  }

  bool Encode(const Picture& picture, bool keyframe, EncodedPicture* out) override {
    out->annexB.clear();
    out->keyframe = false;
    if (!enc_ || !picture.data) return false;
    ConvertToI420(picture, config_.crop, &i420_);
    havePicture_ = true;
    if (refined_) {
      // Back to the normal limits after a refine.
      refined_ = false;
      Reconfigure(bitsPerSecond_, 1, 51);
    }
    return EncodeI420(keyframe, out);
  }

  bool EncodeRefine(EncodedPicture* out) override {
    out->annexB.clear();
    if (!enc_ || !havePicture_) return false;
    Reconfigure(bitsPerSecond_, 8, kRefineMaxQp);
    refined_ = true;
    return EncodeI420(true, out);
  }

  void SetBitrate(uint32_t bitsPerSecond) override {
    bitsPerSecond_ = bitsPerSecond;
    if (!enc_ || refined_) return;
    SBitrateInfo target{SPATIAL_LAYER_ALL, static_cast<int>(bitsPerSecond)};
    enc_->SetOption(ENCODER_OPTION_BITRATE, &target);
    SBitrateInfo peak{SPATIAL_LAYER_ALL, static_cast<int>(bitsPerSecond / 2 * 3)};
    enc_->SetOption(ENCODER_OPTION_MAX_BITRATE, &peak);
  }

  Codec codec() const override { return Codec::kH264; }
  std::string name() const override { return "openh264"; }
  int width() const override { return config_.width; }
  int height() const override { return config_.height; }

 private:
  void ApplyBitrate(uint32_t bps, int multiplier) {
    const int64_t target = int64_t{bps} * multiplier;
    params_.iTargetBitrate = static_cast<int>(std::min<int64_t>(target, 1'000'000'000));
    params_.iMaxBitrate = static_cast<int>(std::min<int64_t>(target / 2 * 3, 1'000'000'000));
    params_.sSpatialLayers[0].iSpatialBitrate = params_.iTargetBitrate;
    params_.sSpatialLayers[0].iMaxSpatialBitrate = params_.iMaxBitrate;
  }

  // Rate limits that take effect without a new sequence.
  void Reconfigure(uint32_t bps, int multiplier, int maxQp) {
    ApplyBitrate(bps, multiplier);
    params_.iMaxQp = maxQp;
    enc_->SetOption(ENCODER_OPTION_SVC_ENCODE_PARAM_EXT, &params_);
  }

  bool EncodeI420(bool keyframe, EncodedPicture* out) {
    SSourcePicture src{};
    src.iColorFormat = videoFormatI420;
    src.iPicWidth = i420_.width;
    src.iPicHeight = i420_.height;
    src.iStride[0] = i420_.width;
    src.iStride[1] = src.iStride[2] = i420_.width / 2;
    src.pData[0] = i420_.y.data();
    src.pData[1] = i420_.u.data();
    src.pData[2] = i420_.v.data();
    // Increasing millisecond stamps: the rate control's clock.
    timestampMs_ = std::max(timestampMs_ + 1, NowMicros() / 1000);
    src.uiTimeStamp = timestampMs_;
    if (keyframe) enc_->ForceIntraFrame(true);
    SFrameBSInfo info{};
    if (enc_->EncodeFrame(&src, &info) != cmResultSuccess) return false;
    if (info.eFrameType == videoFrameTypeSkip || info.eFrameType == videoFrameTypeInvalid) return false;
    for (int i = 0; i < info.iLayerNum; ++i) {
      const SLayerBSInfo& layer = info.sLayerInfo[i];
      size_t size = 0;
      for (int n = 0; n < layer.iNalCount; ++n) size += static_cast<size_t>(layer.pNalLengthInByte[n]);
      out->annexB.insert(out->annexB.end(), layer.pBsBuf, layer.pBsBuf + size);
    }
    out->keyframe = info.eFrameType == videoFrameTypeIDR;
    RewriteSpsVui(Codec::kH264, &out->annexB);
    return !out->annexB.empty();
  }

  EncoderConfig config_;
  ISVCEncoder* enc_ = nullptr;
  SEncParamExt params_{};
  I420 i420_;
  bool havePicture_ = false;
  bool refined_ = false;
  uint32_t bitsPerSecond_ = 0;
  int64_t timestampMs_ = 0;
};

}  // namespace

std::unique_ptr<VideoEncoder> MakeOpenH264Encoder() { return std::make_unique<OpenH264Encoder>(); }

}  // namespace shs
