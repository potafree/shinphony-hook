// VA-API hardware encoder (libva, libva-drm: MIT), following the VA-API
// headers' documentation (va.h, va_enc_h264.h, va_enc_hevc.h, va_vpp.h,
// va_drmcommon.h):
//   - the first render node (/dev/dri/renderD128..135) with an HEVC Main
//     (else H.264) EncSlice entrypoint and a VideoProc entrypoint;
//   - VPP: the captured RGB picture (a DMA-BUF imported as a DRM PRIME
//     surface, or memory uploaded into an RGB surface) cropped, scaled and
//     converted to NV12, BT.709, limited range;
//   - encode: IDR + P frames only (ip_period 1), one slice, VBR with the
//     peak at 1.5x the target (target_percentage 67, as the Windows host's
//     peak-constrained VBR), keyframes on request;
//   - refine: the last NV12 picture once more as an IDR with max_qp 24 and
//     the rate and HRD buffer x8 for that frame only;
//   - headers: when the driver takes packed headers (VAConfigAttribEncPackedHeaders,
//     va.h), we write the parameter sets (with engine C's VUI) and the slice
//     headers ourselves (bitstream.h); some drivers (Mesa's radeonsi) write
//     no usable headers otherwise. A driver that writes its own gets engine
//     C's VUI put into each SPS afterwards (RewriteSpsVui).
#include <drm_fourcc.h>
#include <fcntl.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>
#include <va/va_vpp.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "screen_host/bitstream.h"
#include "screen_host/encoder.h"

namespace shs {

namespace {

int AlignUp(int v, int a) { return (v + a - 1) / a * a; }

uint32_t VaFourcc(PixelFormat f) {
  switch (f) {
    case PixelFormat::kBGRA:
      return VA_FOURCC_BGRA;
    case PixelFormat::kRGBx:
      return VA_FOURCC_RGBX;
    case PixelFormat::kRGBA:
      return VA_FOURCC_RGBA;
    case PixelFormat::kBGRx:
    default:
      return VA_FOURCC_BGRX;
  }
}

uint32_t DrmFourcc(PixelFormat f) {
  switch (f) {
    case PixelFormat::kBGRA:
      return DRM_FORMAT_ARGB8888;
    case PixelFormat::kRGBx:
      return DRM_FORMAT_XBGR8888;
    case PixelFormat::kRGBA:
      return DRM_FORMAT_ABGR8888;
    case PixelFormat::kBGRx:
    default:
      return DRM_FORMAT_XRGB8888;
  }
}

// H.264 Annex A table A-1: the smallest level for the frame size and
// macroblock rate.
int H264Level(int w, int h, int fps) {
  const int64_t mbs = int64_t{AlignUp(w, 16) / 16} * (AlignUp(h, 16) / 16);
  const int64_t rate = mbs * fps;
  struct L {
    int idc;
    int64_t mbps, fs;
  };
  static const L kLevels[] = {{31, 108000, 3600},   {32, 216000, 5120},   {40, 245760, 8192},
                              {42, 522240, 8704},   {50, 589824, 22080},  {51, 983040, 36864},
                              {52, 2073600, 36864}, {60, 4177920, 139264}};
  for (const L& l : kLevels) {
    if (mbs <= l.fs && rate <= l.mbps) return l.idc;
  }
  return 62;
}

// HEVC Annex A table A-8 (Main tier): general_level_idc = 30 x level.
int HevcLevel(int w, int h, int fps) {
  const int64_t ps = int64_t{w} * h, sr = ps * fps;
  struct L {
    int idc;
    int64_t ps, sr;
  };
  static const L kLevels[] = {{93, 983040, 33177600},     {120, 2228224, 66846720},  {123, 2228224, 133693440},
                              {150, 8912896, 267386880},  {153, 8912896, 534773760}, {156, 8912896, 1069547520},
                              {183, 35651584, 1069547520}, {186, 35651584, 2139095040}};
  for (const L& l : kLevels) {
    if (ps <= l.ps && sr <= l.sr) return l.idc;
  }
  return 186;
}

class VaapiEncoder : public VideoEncoder {
 public:
  ~VaapiEncoder() override { Close(); }

  bool Init(const EncoderConfig& c, std::string* error) override {
    config_ = c;
    if (config_.crop.right <= config_.crop.left || config_.crop.bottom <= config_.crop.top) {
      config_.crop = {0, 0, c.sourceWidth, c.sourceHeight};
    }
    std::vector<std::string> nodes = c.renderNode.empty() ? RenderNodes() : std::vector<std::string>{c.renderNode};
    if (nodes.empty()) {
      if (error) *error = "no render node";
      return false;
    }
    std::string why;
    for (const std::string& node : nodes) {
      if (Open(node, &why)) return true;
      Close();
    }
    if (error) *error = why;
    return false;
  }

  bool Encode(const Picture& picture, bool keyframe, EncodedPicture* out) override {
    out->annexB.clear();
    out->keyframe = false;
    if (!dpy_) return false;
    const int slot = (lastNv12_ + 1) % 2;
    if (!Convert(picture, nv12_[slot])) return false;
    lastNv12_ = slot;
    const bool refined = refined_;
    refined_ = false;
    return EncodeSurface(nv12_[slot], keyframe, false, refined, out);
  }

  bool EncodeRefine(EncodedPicture* out) override {
    out->annexB.clear();
    if (!dpy_ || lastNv12_ < 0) return false;
    refined_ = true;
    return EncodeSurface(nv12_[lastNv12_], true, true, false, out);
  }

  void SetBitrate(uint32_t bitsPerSecond) override {
    if (bitsPerSecond != bitsPerSecond_) {
      bitsPerSecond_ = bitsPerSecond;
      rateChanged_ = true;
    }
  }

  Codec codec() const override { return codec_; }
  std::string name() const override { return "vaapi " + node_ + " " + vendor_; }
  int width() const override { return width_; }
  int height() const override { return height_; }
  bool dmabuf() const override { return true; }

 private:
  bool Open(const std::string& node, std::string* why) {
    node_ = node;
    fd_ = open(node.c_str(), O_RDWR | O_CLOEXEC);
    if (fd_ < 0) {
      *why = node + ": cannot open";
      return false;
    }
    dpy_ = vaGetDisplayDRM(fd_);
    if (!dpy_) {
      *why = node + ": vaGetDisplayDRM failed";
      return false;
    }
    // libva logs to stdout by default; the host's output stays clean.
    vaSetInfoCallback(dpy_, nullptr, nullptr);
    int major = 0, minor = 0;
    if (vaInitialize(dpy_, &major, &minor) != VA_STATUS_SUCCESS) {
      vaTerminate(dpy_);
      dpy_ = nullptr;
      *why = node + ": vaInitialize failed";
      return false;
    }
    if (const char* v = vaQueryVendorString(dpy_)) vendor_ = v;
    if (!PickProfile(why)) return false;

    // Sizes: H.264 codes 16x16 macroblocks and crops in the SPS; HEVC's
    // smallest coding block is 8x8 and VA-API's sequence parameters carry
    // no conformance window, so the picture is a multiple of 8.
    width_ = config_.width & ~1;
    height_ = config_.height & ~1;
    if (codec_ == Codec::kHevc) {
      width_ &= ~7;
      height_ &= ~7;
    }
    if (width_ < 64 || height_ < 64) {
      *why = "picture too small";
      return false;
    }
    if (!CreateConfigs(why) || !CreateSurfaces(why)) return false;
    bitsPerSecond_ = config_.bitsPerSecond;
    intraPeriod_ = std::max(1, config_.keyframeSeconds) * std::max(1, config_.fps);
    return true;
  }

  void Close() {
    if (!dpy_) {
      if (fd_ >= 0) close(fd_);
      fd_ = -1;
      return;
    }
    if (coded_ != VA_INVALID_ID) vaDestroyBuffer(dpy_, coded_);
    if (encCtx_ != VA_INVALID_ID) vaDestroyContext(dpy_, encCtx_);
    if (vppCtx_ != VA_INVALID_ID) vaDestroyContext(dpy_, vppCtx_);
    std::vector<VASurfaceID> all;
    for (VASurfaceID s : {nv12_[0], nv12_[1], recon_[0], recon_[1], upload_}) {
      if (s != VA_INVALID_SURFACE) all.push_back(s);
    }
    if (!all.empty()) vaDestroySurfaces(dpy_, all.data(), static_cast<int>(all.size()));
    if (encCfg_ != VA_INVALID_ID) vaDestroyConfig(dpy_, encCfg_);
    if (vppCfg_ != VA_INVALID_ID) vaDestroyConfig(dpy_, vppCfg_);
    vaTerminate(dpy_);
    dpy_ = nullptr;
    close(fd_);
    fd_ = -1;
    coded_ = encCtx_ = vppCtx_ = encCfg_ = vppCfg_ = VA_INVALID_ID;
    nv12_[0] = nv12_[1] = recon_[0] = recon_[1] = upload_ = VA_INVALID_SURFACE;
  }

  bool HasEntrypoint(VAProfile profile, VAEntrypoint entry) {
    std::vector<VAEntrypoint> eps(static_cast<size_t>(vaMaxNumEntrypoints(dpy_)));
    int n = 0;
    if (vaQueryConfigEntrypoints(dpy_, profile, eps.data(), &n) != VA_STATUS_SUCCESS) return false;
    return std::find(eps.begin(), eps.begin() + n, entry) != eps.begin() + n;
  }

  bool PickProfile(std::string* why) {
    std::vector<VAProfile> profiles(static_cast<size_t>(vaMaxNumProfiles(dpy_)));
    int n = 0;
    if (vaQueryConfigProfiles(dpy_, profiles.data(), &n) != VA_STATUS_SUCCESS) n = 0;
    profiles.resize(static_cast<size_t>(n));
    const auto has = [&](VAProfile p) { return std::find(profiles.begin(), profiles.end(), p) != profiles.end(); };
    if (!has(VAProfileNone) || !HasEntrypoint(VAProfileNone, VAEntrypointVideoProc)) {
      *why = node_ + ": no video processor";
      return false;
    }
    std::vector<std::pair<VAProfile, Codec>> wanted;
    if (config_.codec != CodecPreference::kH264) wanted.push_back({VAProfileHEVCMain, Codec::kHevc});
    if (config_.codec != CodecPreference::kHevc) {
      wanted.push_back({VAProfileH264Main, Codec::kH264});
      wanted.push_back({VAProfileH264High, Codec::kH264});
      wanted.push_back({VAProfileH264ConstrainedBaseline, Codec::kH264});
    }
    for (const auto& [p, c] : wanted) {
      if (!has(p)) continue;
      for (VAEntrypoint e : {VAEntrypointEncSlice, VAEntrypointEncSliceLP}) {
        if (HasEntrypoint(p, e)) {
          profile_ = p;
          entry_ = e;
          codec_ = c;
          return true;
        }
      }
    }
    *why = node_ + ": no HEVC or H.264 encoder";
    return false;
  }

  bool CreateConfigs(std::string* why) {
    std::vector<VAConfigAttrib> q = {
        {VAConfigAttribRTFormat, 0}, {VAConfigAttribRateControl, 0}, {VAConfigAttribEncPackedHeaders, 0}};
#if VA_CHECK_VERSION(1, 13, 0)
    if (codec_ == Codec::kHevc) {
      q.push_back({VAConfigAttribEncHEVCFeatures, 0});
      q.push_back({VAConfigAttribEncHEVCBlockSizes, 0});
    }
#endif
    vaGetConfigAttributes(dpy_, profile_, entry_, q.data(), static_cast<int>(q.size()));
    if (q[0].value == VA_ATTRIB_NOT_SUPPORTED || !(q[0].value & VA_RT_FORMAT_YUV420)) {
      *why = node_ + ": no 4:2:0 encode";
      return false;
    }
    const uint32_t rc = q[1].value == VA_ATTRIB_NOT_SUPPORTED ? 0 : q[1].value;
    rcMode_ = (rc & VA_RC_VBR) ? VA_RC_VBR : (rc & VA_RC_CBR) ? VA_RC_CBR : 0;
    if (!rcMode_) {
      *why = node_ + ": no VBR or CBR rate control";
      return false;
    }
#if VA_CHECK_VERSION(1, 13, 0)
    if (codec_ == Codec::kHevc) {
      if (q[3].value != VA_ATTRIB_NOT_SUPPORTED) {
        VAConfigAttribValEncHEVCFeatures f;
        f.value = q[3].value;
        amp_ = f.bits.amp != 0;
        sao_ = f.bits.sao != 0;
        temporalMvp_ = f.bits.temporal_mvp != 0;
        strongIntra_ = f.bits.strong_intra_smoothing != 0;
        cuQpDelta_ = f.bits.cu_qp_delta != 0;
      }
      if (q[4].value != VA_ATTRIB_NOT_SUPPORTED) {
        VAConfigAttribValEncHEVCBlockSizes b;
        b.value = q[4].value;
        log2MinCbMinus3_ = static_cast<int>(b.bits.log2_min_luma_coding_block_size_minus3);
        log2MaxCtbMinus3_ = static_cast<int>(b.bits.log2_max_coding_tree_block_size_minus3);
        log2MinTbMinus2_ = static_cast<int>(b.bits.log2_min_luma_transform_block_size_minus2);
        log2MaxTbMinus2_ = static_cast<int>(b.bits.log2_max_luma_transform_block_size_minus2);
        maxDepthInter_ = static_cast<int>(b.bits.max_max_transform_hierarchy_depth_inter);
        maxDepthIntra_ = static_cast<int>(b.bits.max_max_transform_hierarchy_depth_intra);
      }
    }
#endif
    // Our own sequence and slice headers when the driver takes both.
    const uint32_t wantPacked = VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_SLICE;
    packed_ = q[2].value != VA_ATTRIB_NOT_SUPPORTED && (q[2].value & wantPacked) == wantPacked &&
              std::getenv("SHS_VAAPI_DRIVER_HEADERS") == nullptr;
    VAConfigAttrib attrs[3] = {{VAConfigAttribRTFormat, VA_RT_FORMAT_YUV420},
                               {VAConfigAttribRateControl, rcMode_},
                               {VAConfigAttribEncPackedHeaders, wantPacked}};
    if (vaCreateConfig(dpy_, profile_, entry_, attrs, packed_ ? 3 : 2, &encCfg_) != VA_STATUS_SUCCESS) {
      encCfg_ = VA_INVALID_ID;
      *why = node_ + ": vaCreateConfig (encode) failed";
      return false;
    }
    if (vaCreateConfig(dpy_, VAProfileNone, VAEntrypointVideoProc, nullptr, 0, &vppCfg_) != VA_STATUS_SUCCESS) {
      vppCfg_ = VA_INVALID_ID;
      *why = node_ + ": vaCreateConfig (video processor) failed";
      return false;
    }
    return true;
  }

  bool CreateSurfaces(std::string* why) {
    VASurfaceAttrib fourcc{};
    fourcc.type = VASurfaceAttribPixelFormat;
    fourcc.flags = VA_SURFACE_ATTRIB_SETTABLE;
    fourcc.value.type = VAGenericValueTypeInteger;
    fourcc.value.value.i = VA_FOURCC_NV12;
    VASurfaceID s[4];
    if (vaCreateSurfaces(dpy_, VA_RT_FORMAT_YUV420, static_cast<unsigned>(width_), static_cast<unsigned>(height_), s, 4,
                         &fourcc, 1) != VA_STATUS_SUCCESS) {
      *why = node_ + ": vaCreateSurfaces (NV12) failed";
      return false;
    }
    nv12_[0] = s[0];
    nv12_[1] = s[1];
    recon_[0] = s[2];
    recon_[1] = s[3];
    if (vaCreateContext(dpy_, encCfg_, width_, height_, VA_PROGRESSIVE, s, 4, &encCtx_) != VA_STATUS_SUCCESS) {
      encCtx_ = VA_INVALID_ID;
      *why = node_ + ": vaCreateContext (encode) failed";
      return false;
    }
    if (vaCreateContext(dpy_, vppCfg_, width_, height_, VA_PROGRESSIVE, nv12_, 2, &vppCtx_) != VA_STATUS_SUCCESS) {
      vppCtx_ = VA_INVALID_ID;
      *why = node_ + ": vaCreateContext (video processor) failed";
      return false;
    }
    // Room for a refine keyframe at 8x the rate.
    const unsigned codedSize = static_cast<unsigned>(std::max(width_ * height_ * 3, 1 << 20));
    if (vaCreateBuffer(dpy_, encCtx_, VAEncCodedBufferType, codedSize, 1, nullptr, &coded_) != VA_STATUS_SUCCESS) {
      coded_ = VA_INVALID_ID;
      *why = node_ + ": coded buffer failed";
      return false;
    }
    return true;
  }

  // ---- VPP: picture -> NV12 BT.709 limited range ----

  VASurfaceID ImportDmabuf(const Picture& p) {
    VADRMPRIMESurfaceDescriptor d{};
    d.fourcc = VaFourcc(p.format);
    d.width = static_cast<uint32_t>(p.width);
    d.height = static_cast<uint32_t>(p.height);
    d.num_objects = 1;
    d.objects[0].fd = p.dmabufFd;
    const off_t end = lseek(p.dmabufFd, 0, SEEK_END);
    d.objects[0].size = end > 0 ? static_cast<uint32_t>(end) : p.offset + static_cast<uint32_t>(p.stride) * p.height;
    d.objects[0].drm_format_modifier = p.modifier;
    d.num_layers = 1;
    d.layers[0].drm_format = DrmFourcc(p.format);
    d.layers[0].num_planes = 1;
    d.layers[0].object_index[0] = 0;
    d.layers[0].offset[0] = p.offset;
    d.layers[0].pitch[0] = static_cast<uint32_t>(p.stride);
    VASurfaceAttrib a[2]{};
    a[0].type = VASurfaceAttribMemoryType;
    a[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
    a[0].value.type = VAGenericValueTypeInteger;
    a[0].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
    a[1].type = VASurfaceAttribExternalBufferDescriptor;
    a[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
    a[1].value.type = VAGenericValueTypePointer;
    a[1].value.value.p = &d;
    VASurfaceID s = VA_INVALID_SURFACE;
    if (vaCreateSurfaces(dpy_, VA_RT_FORMAT_RGB32, d.width, d.height, &s, 1, a, 2) != VA_STATUS_SUCCESS) {
      return VA_INVALID_SURFACE;
    }
    return s;
  }

  bool Upload(const Picture& p) {
    if (upload_ != VA_INVALID_SURFACE && (uploadW_ != p.width || uploadH_ != p.height || uploadFormat_ != p.format)) {
      vaDestroySurfaces(dpy_, &upload_, 1);
      upload_ = VA_INVALID_SURFACE;
    }
    if (upload_ == VA_INVALID_SURFACE) {
      VASurfaceAttrib fourcc{};
      fourcc.type = VASurfaceAttribPixelFormat;
      fourcc.flags = VA_SURFACE_ATTRIB_SETTABLE;
      fourcc.value.type = VAGenericValueTypeInteger;
      fourcc.value.value.i = static_cast<int>(VaFourcc(p.format));
      if (vaCreateSurfaces(dpy_, VA_RT_FORMAT_RGB32, static_cast<unsigned>(p.width), static_cast<unsigned>(p.height),
                           &upload_, 1, &fourcc, 1) != VA_STATUS_SUCCESS) {
        upload_ = VA_INVALID_SURFACE;
        return false;
      }
      uploadW_ = p.width;
      uploadH_ = p.height;
      uploadFormat_ = p.format;
    }
    VAImage img{};
    bool derived = vaDeriveImage(dpy_, upload_, &img) == VA_STATUS_SUCCESS;
    if (!derived) {
      VAImageFormat fmt{};
      fmt.fourcc = VaFourcc(p.format);
      fmt.byte_order = VA_LSB_FIRST;
      fmt.bits_per_pixel = 32;
      fmt.depth = 24;
      if (vaCreateImage(dpy_, &fmt, p.width, p.height, &img) != VA_STATUS_SUCCESS) return false;
    }
    void* map = nullptr;
    bool ok = vaMapBuffer(dpy_, img.buf, &map) == VA_STATUS_SUCCESS;
    if (ok) {
      uint8_t* dst = static_cast<uint8_t*>(map) + img.offsets[0];
      const size_t row = static_cast<size_t>(p.width) * 4;
      for (int y = 0; y < p.height; ++y) {
        std::memcpy(dst + static_cast<size_t>(y) * img.pitches[0], p.data + static_cast<size_t>(y) * p.stride, row);
      }
      vaUnmapBuffer(dpy_, img.buf);
      if (!derived) {
        ok = vaPutImage(dpy_, upload_, img.image_id, 0, 0, static_cast<unsigned>(p.width),
                        static_cast<unsigned>(p.height), 0, 0, static_cast<unsigned>(p.width),
                        static_cast<unsigned>(p.height)) == VA_STATUS_SUCCESS;
      }
    }
    vaDestroyImage(dpy_, img.image_id);
    return ok;
  }

  bool Convert(const Picture& p, VASurfaceID target) {
    VASurfaceID src = VA_INVALID_SURFACE;
    bool imported = false;
    if (!p.data && p.dmabufFd >= 0) {
      src = ImportDmabuf(p);
      imported = src != VA_INVALID_SURFACE;
    } else if (p.data && Upload(p)) {
      src = upload_;
    }
    if (src == VA_INVALID_SURFACE) return false;
    const Rect& c = config_.crop;
    VARectangle in{static_cast<int16_t>(c.left), static_cast<int16_t>(c.top),
                   static_cast<uint16_t>(c.right - c.left), static_cast<uint16_t>(c.bottom - c.top)};
    VARectangle out{0, 0, static_cast<uint16_t>(width_), static_cast<uint16_t>(height_)};
    VAProcPipelineParameterBuffer pp{};
    pp.surface = src;
    pp.surface_region = &in;
    pp.surface_color_standard = VAProcColorStandardBT709;
    pp.output_region = &out;
    pp.output_background_color = 0xff000000;
    pp.output_color_standard = VAProcColorStandardBT709;
    pp.filter_flags = VA_FILTER_SCALING_HQ;
    pp.input_color_properties.color_range = VA_SOURCE_RANGE_FULL;
    pp.output_color_properties.color_range = VA_SOURCE_RANGE_REDUCED;
    VABufferID buf = VA_INVALID_ID;
    bool ok = vaCreateBuffer(dpy_, vppCtx_, VAProcPipelineParameterBufferType, sizeof pp, 1, &pp, &buf) ==
              VA_STATUS_SUCCESS;
    ok = ok && vaBeginPicture(dpy_, vppCtx_, target) == VA_STATUS_SUCCESS;
    ok = ok && vaRenderPicture(dpy_, vppCtx_, &buf, 1) == VA_STATUS_SUCCESS;
    ok = ok && vaEndPicture(dpy_, vppCtx_) == VA_STATUS_SUCCESS;
    if (buf != VA_INVALID_ID) vaDestroyBuffer(dpy_, buf);
    if (imported) {
      // The DMA-BUF goes back to PipeWire after this returns: finish reading it.
      vaSyncSurface(dpy_, target);
      vaDestroySurfaces(dpy_, &src, 1);
    }
    return ok;
  }

  // ---- encode ----

  template <typename T>
  VABufferID Param(VABufferType type, const T& value) {
    VABufferID id = VA_INVALID_ID;
    if (vaCreateBuffer(dpy_, encCtx_, type, sizeof(T), 1, const_cast<T*>(&value), &id) != VA_STATUS_SUCCESS) {
      return VA_INVALID_ID;
    }
    return id;
  }

  template <typename T>
  VABufferID Misc(VAEncMiscParameterType type, const T& value) {
    VABufferID id = VA_INVALID_ID;
    const unsigned size = sizeof(VAEncMiscParameterBuffer) + sizeof(T);
    if (vaCreateBuffer(dpy_, encCtx_, VAEncMiscParameterBufferType, size, 1, nullptr, &id) != VA_STATUS_SUCCESS) {
      return VA_INVALID_ID;
    }
    void* map = nullptr;
    if (vaMapBuffer(dpy_, id, &map) != VA_STATUS_SUCCESS) {
      vaDestroyBuffer(dpy_, id);
      return VA_INVALID_ID;
    }
    auto* misc = static_cast<VAEncMiscParameterBuffer*>(map);
    misc->type = type;
    std::memcpy(misc->data, &value, sizeof(T));
    vaUnmapBuffer(dpy_, id);
    return id;
  }

  struct Buffers {
    std::vector<VABufferID> seq, pic, slice;
  };

  VABufferID Data(VABufferType type, unsigned size, const void* data) {
    VABufferID id = VA_INVALID_ID;
    if (vaCreateBuffer(dpy_, encCtx_, type, size, 1, const_cast<void*>(data), &id) != VA_STATUS_SUCCESS) {
      return VA_INVALID_ID;
    }
    return id;
  }

  void Packed(uint32_t type, const bits::Bytes& data, size_t bitLength, std::vector<VABufferID>* out) {
    VAEncPackedHeaderParameterBuffer h{};
    h.type = type;
    h.bit_length = static_cast<uint32_t>(bitLength);
    h.has_emulation_bytes = 1;
    out->push_back(Param(VAEncPackedHeaderParameterBufferType, h));
    out->push_back(Data(VAEncPackedHeaderDataBufferType, static_cast<unsigned>(data.size()), data.data()));
  }

  // The parameter sets, each after a start code, as one packed sequence header.
  void PackedSequence(std::initializer_list<bits::Bytes> nals, Buffers* b) {
    bits::Bytes data;
    for (const auto& n : nals) {
      data.insert(data.end(), {0, 0, 0, 1});
      data.insert(data.end(), n.begin(), n.end());
    }
    Packed(VAEncPackedHeaderSequence, data, data.size() * 8, &b->pic);
  }

  void PackedSlice(const bits::Bytes& header, size_t bitLength, Buffers* b) {
    bits::Bytes data = {0, 0, 0, 1};
    data.insert(data.end(), header.begin(), header.end());
    Packed(VAEncPackedHeaderSlice, data, 32 + bitLength, &b->slice);
  }

  // The rate: normal (peak 1.5x, 67 % of it on average) or refine (x8, QP
  // at most 24, for one frame).
  void RateParams(bool refine, std::vector<VABufferID>* buffers) {
    const uint64_t target = bitsPerSecond_;
    const uint64_t peak = refine ? target * 8 : target * 3 / 2;
    VAEncMiscParameterRateControl rc{};
    rc.bits_per_second = static_cast<uint32_t>(std::min<uint64_t>(peak, 0xFFFFFFFFu));
    rc.target_percentage = refine ? 100 : (rcMode_ == VA_RC_VBR ? 67 : 100);
    rc.window_size = 1000;
    rc.initial_qp = 26;
    rc.min_qp = 1;
    rc.max_qp = refine ? kRefineMaxQp : 51;
    rc.rc_flags.bits.disable_frame_skip = 1;
    buffers->push_back(Misc(VAEncMiscParameterTypeRateControl, rc));
    VAEncMiscParameterHRD hrd{};
    hrd.buffer_size = rc.bits_per_second;  // one second at the peak
    hrd.initial_buffer_fullness = hrd.buffer_size / 2;
    buffers->push_back(Misc(VAEncMiscParameterTypeHRD, hrd));
    VAEncMiscParameterFrameRate fr{};
    fr.framerate = static_cast<uint32_t>(std::max(1, config_.fps));
    buffers->push_back(Misc(VAEncMiscParameterTypeFrameRate, fr));
  }

  void H264Params(bool idr, Buffers* b) {
    const int mbW = AlignUp(width_, 16) / 16, mbH = AlignUp(height_, 16) / 16;
    if (idr) {
      VAEncSequenceParameterBufferH264 s{};
      s.seq_parameter_set_id = 0;
      s.level_idc = static_cast<uint8_t>(H264Level(width_, height_, config_.fps));
      s.intra_period = static_cast<uint32_t>(intraPeriod_);
      s.intra_idr_period = static_cast<uint32_t>(intraPeriod_);
      s.ip_period = 1;
      s.bits_per_second = bitsPerSecond_ / 2 * 3;
      s.max_num_ref_frames = 1;
      s.picture_width_in_mbs = static_cast<uint16_t>(mbW);
      s.picture_height_in_mbs = static_cast<uint16_t>(mbH);
      s.seq_fields.bits.chroma_format_idc = 1;
      s.seq_fields.bits.frame_mbs_only_flag = 1;
      s.seq_fields.bits.direct_8x8_inference_flag = 1;
      s.seq_fields.bits.log2_max_frame_num_minus4 = 4;
      s.seq_fields.bits.pic_order_cnt_type = 0;
      s.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4 = 4;
      if (mbW * 16 != width_ || mbH * 16 != height_) {
        s.frame_cropping_flag = 1;
        s.frame_crop_right_offset = static_cast<uint32_t>((mbW * 16 - width_) / 2);
        s.frame_crop_bottom_offset = static_cast<uint32_t>((mbH * 16 - height_) / 2);
      }
      s.vui_parameters_present_flag = 0;
      b->seq.push_back(Param(VAEncSequenceParameterBufferType, s));
    }
    const uint32_t poc = (frameInGop_ * 2) & 0xFF;
    VAEncPictureParameterBufferH264 p{};
    for (auto& r : p.ReferenceFrames) {
      r.picture_id = VA_INVALID_SURFACE;
      r.flags = VA_PICTURE_H264_INVALID;
    }
    p.CurrPic.picture_id = recon_[cur_];
    p.CurrPic.frame_idx = frameNum_;
    p.CurrPic.TopFieldOrderCnt = static_cast<int32_t>(frameInGop_ * 2);
    if (!idr) {
      p.ReferenceFrames[0].picture_id = recon_[cur_ ^ 1];
      p.ReferenceFrames[0].frame_idx = (frameNum_ + 255) & 0xFF;
      p.ReferenceFrames[0].flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE;
      p.ReferenceFrames[0].TopFieldOrderCnt = static_cast<int32_t>((frameInGop_ - 1) * 2);
    }
    p.coded_buf = coded_;
    p.pic_parameter_set_id = 0;
    p.seq_parameter_set_id = 0;
    p.frame_num = static_cast<uint16_t>(frameNum_);
    p.pic_init_qp = 26;
    p.num_ref_idx_l0_active_minus1 = 0;
    p.pic_fields.bits.idr_pic_flag = idr ? 1 : 0;
    p.pic_fields.bits.reference_pic_flag = 1;
    p.pic_fields.bits.entropy_coding_mode_flag = profile_ == VAProfileH264ConstrainedBaseline ? 0 : 1;
    p.pic_fields.bits.deblocking_filter_control_present_flag = 1;
    b->pic.push_back(Param(VAEncPictureParameterBufferType, p));

    VAEncSliceParameterBufferH264 sl{};
    for (auto& r : sl.RefPicList0) {
      r.picture_id = VA_INVALID_SURFACE;
      r.flags = VA_PICTURE_H264_INVALID;
    }
    for (auto& r : sl.RefPicList1) {
      r.picture_id = VA_INVALID_SURFACE;
      r.flags = VA_PICTURE_H264_INVALID;
    }
    sl.macroblock_address = 0;
    sl.num_macroblocks = static_cast<uint32_t>(mbW * mbH);
    sl.slice_type = idr ? 2 : 0;  // I : P
    sl.pic_parameter_set_id = 0;
    sl.idr_pic_id = static_cast<uint16_t>(idrCount_ & 0xFFFF);
    sl.pic_order_cnt_lsb = static_cast<uint16_t>(poc);
    sl.direct_spatial_mv_pred_flag = 1;
    if (!idr) sl.RefPicList0[0] = p.ReferenceFrames[0];
    if (packed_) {
      bits::H264Sequence hs;
      hs.profileIdc = profile_ == VAProfileH264High ? 100 : profile_ == VAProfileH264ConstrainedBaseline ? 66 : 77;
      hs.constraintFlags = hs.profileIdc == 100 ? 0x00 : hs.profileIdc == 66 ? 0xC0 : 0x40;
      hs.levelIdc = H264Level(width_, height_, config_.fps);
      hs.width = width_;
      hs.height = height_;
      hs.cabac = p.pic_fields.bits.entropy_coding_mode_flag != 0;
      hs.picInitQp = p.pic_init_qp;
      if (idr) PackedSequence({bits::H264Sps(hs), bits::H264Pps(hs)}, b);
      size_t n = 0;
      const bits::Bytes header =
          bits::H264SliceHeader(hs, {idr, frameNum_, sl.idr_pic_id, poc}, &n);
      PackedSlice(header, n, b);
    }
    b->slice.push_back(Param(VAEncSliceParameterBufferType, sl));
  }

  void HevcParams(bool idr, Buffers* b) {
    const int ctb = 1 << (log2MaxCtbMinus3_ + 3);
    const int ctus = (AlignUp(width_, ctb) / ctb) * (AlignUp(height_, ctb) / ctb);
    if (idr) {
      VAEncSequenceParameterBufferHEVC s{};
      s.general_profile_idc = 1;
      s.general_level_idc = static_cast<uint8_t>(HevcLevel(width_, height_, config_.fps));
      s.general_tier_flag = 0;
      s.intra_period = static_cast<uint32_t>(intraPeriod_);
      s.intra_idr_period = static_cast<uint32_t>(intraPeriod_);
      s.ip_period = 1;
      s.bits_per_second = bitsPerSecond_ / 2 * 3;
      s.pic_width_in_luma_samples = static_cast<uint16_t>(width_);
      s.pic_height_in_luma_samples = static_cast<uint16_t>(height_);
      s.seq_fields.bits.chroma_format_idc = 1;
      s.seq_fields.bits.amp_enabled_flag = amp_ ? 1 : 0;
      s.seq_fields.bits.sample_adaptive_offset_enabled_flag = sao_ ? 1 : 0;
      s.seq_fields.bits.sps_temporal_mvp_enabled_flag = temporalMvp_ ? 1 : 0;
      s.seq_fields.bits.strong_intra_smoothing_enabled_flag = strongIntra_ ? 1 : 0;
      s.seq_fields.bits.low_delay_seq = 1;
      s.log2_min_luma_coding_block_size_minus3 = static_cast<uint8_t>(log2MinCbMinus3_);
      s.log2_diff_max_min_luma_coding_block_size = static_cast<uint8_t>(log2MaxCtbMinus3_ - log2MinCbMinus3_);
      s.log2_min_transform_block_size_minus2 = static_cast<uint8_t>(log2MinTbMinus2_);
      s.log2_diff_max_min_transform_block_size = static_cast<uint8_t>(log2MaxTbMinus2_ - log2MinTbMinus2_);
      s.max_transform_hierarchy_depth_inter = static_cast<uint8_t>(maxDepthInter_);
      s.max_transform_hierarchy_depth_intra = static_cast<uint8_t>(maxDepthIntra_);
      s.vui_parameters_present_flag = 0;
      b->seq.push_back(Param(VAEncSequenceParameterBufferType, s));
    }
    VAEncPictureParameterBufferHEVC p{};
    for (auto& r : p.reference_frames) {
      r.picture_id = VA_INVALID_SURFACE;
      r.flags = VA_PICTURE_HEVC_INVALID;
    }
    p.decoded_curr_pic.picture_id = recon_[cur_];
    p.decoded_curr_pic.pic_order_cnt = static_cast<int32_t>(frameInGop_);
    p.decoded_curr_pic.flags = 0;
    if (!idr) {
      p.reference_frames[0].picture_id = recon_[cur_ ^ 1];
      p.reference_frames[0].pic_order_cnt = static_cast<int32_t>(frameInGop_ - 1);
      p.reference_frames[0].flags = VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE;
    }
    p.coded_buf = coded_;
    p.collocated_ref_pic_index = (!idr && temporalMvp_) ? 0 : 0xFF;
    p.pic_init_qp = 26;
    p.num_ref_idx_l0_default_active_minus1 = 0;
    p.nal_unit_type = idr ? 19 : 1;  // IDR_W_RADL : TRAIL_R
    p.pic_fields.bits.idr_pic_flag = idr ? 1 : 0;
    p.pic_fields.bits.coding_type = idr ? 1 : 2;  // I : P
    p.pic_fields.bits.reference_pic_flag = 1;
    p.pic_fields.bits.cu_qp_delta_enabled_flag = cuQpDelta_ ? 1 : 0;
    p.pic_fields.bits.pps_loop_filter_across_slices_enabled_flag = 1;
    b->pic.push_back(Param(VAEncPictureParameterBufferType, p));

    VAEncSliceParameterBufferHEVC sl{};
    for (auto& r : sl.ref_pic_list0) {
      r.picture_id = VA_INVALID_SURFACE;
      r.flags = VA_PICTURE_HEVC_INVALID;
    }
    for (auto& r : sl.ref_pic_list1) {
      r.picture_id = VA_INVALID_SURFACE;
      r.flags = VA_PICTURE_HEVC_INVALID;
    }
    sl.slice_segment_address = 0;
    sl.num_ctu_in_slice = static_cast<uint32_t>(ctus);
    sl.slice_type = idr ? 2 : 1;  // I : P
    sl.slice_pic_parameter_set_id = 0;
    sl.num_ref_idx_l0_active_minus1 = 0;
    if (!idr) sl.ref_pic_list0[0] = p.reference_frames[0];
    sl.max_num_merge_cand = 5;
    if (packed_) {
      bits::HevcSequence hs;
      hs.levelIdc = HevcLevel(width_, height_, config_.fps);
      hs.width = width_;
      hs.height = height_;
      hs.log2MinCbMinus3 = log2MinCbMinus3_;
      hs.log2DiffMaxMinCb = log2MaxCtbMinus3_ - log2MinCbMinus3_;
      hs.log2MinTbMinus2 = log2MinTbMinus2_;
      hs.log2DiffMaxMinTb = log2MaxTbMinus2_ - log2MinTbMinus2_;
      hs.maxTransformDepthInter = maxDepthInter_;
      hs.maxTransformDepthIntra = maxDepthIntra_;
      hs.amp = amp_;
      hs.sao = sao_;
      hs.temporalMvp = temporalMvp_;
      hs.strongIntra = strongIntra_;
      hs.cuQpDelta = cuQpDelta_;
      hs.initQp = p.pic_init_qp;
      if (idr) PackedSequence({bits::HevcVps(hs), bits::HevcSps(hs), bits::HevcPps(hs)}, b);
      size_t n = 0;
      const bits::Bytes header = bits::HevcSliceHeader(hs, {idr, frameInGop_}, &n);
      PackedSlice(header, n, b);
    }
    sl.slice_fields.bits.last_slice_of_pic_flag = 1;
    sl.slice_fields.bits.slice_temporal_mvp_enabled_flag = temporalMvp_ ? 1 : 0;
    sl.slice_fields.bits.slice_sao_luma_flag = sao_ ? 1 : 0;
    sl.slice_fields.bits.slice_sao_chroma_flag = sao_ ? 1 : 0;
    sl.slice_fields.bits.slice_loop_filter_across_slices_enabled_flag = 1;
    sl.slice_fields.bits.collocated_from_l0_flag = 1;
    b->slice.push_back(Param(VAEncSliceParameterBufferType, sl));
  }

  // restore: the previous frame was a refine; its rate goes back to normal.
  bool EncodeSurface(VASurfaceID input, bool keyframe, bool refine, bool restore, EncodedPicture* out) {
    const bool idr = keyframe || refine || frameInGop_ == 0 || frameInGop_ >= static_cast<uint32_t>(intraPeriod_);
    if (idr) {
      frameInGop_ = 0;
      frameNum_ = 0;
      ++idrCount_;
    }
    Buffers parts;
    if (codec_ == Codec::kHevc) HevcParams(idr, &parts);
    else H264Params(idr, &parts);
    // The sequence, the rate (with every sequence, every change, and a
    // refine and the frame after it), the picture with the packed parameter
    // sets, then the packed slice header and the slice.
    std::vector<VABufferID> buffers = parts.seq;
    if (idr || refine || restore || rateChanged_ || first_) RateParams(refine, &buffers);
    buffers.insert(buffers.end(), parts.pic.begin(), parts.pic.end());
    buffers.insert(buffers.end(), parts.slice.begin(), parts.slice.end());
    rateChanged_ = false;
    first_ = false;
    bool ok = std::find(buffers.begin(), buffers.end(), VA_INVALID_ID) == buffers.end();
    ok = ok && vaBeginPicture(dpy_, encCtx_, input) == VA_STATUS_SUCCESS;
    ok = ok && vaRenderPicture(dpy_, encCtx_, buffers.data(), static_cast<int>(buffers.size())) == VA_STATUS_SUCCESS;
    ok = ok && vaEndPicture(dpy_, encCtx_) == VA_STATUS_SUCCESS;
    for (VABufferID b : buffers) {
      if (b != VA_INVALID_ID) vaDestroyBuffer(dpy_, b);
    }
    ok = ok && vaSyncSurface(dpy_, input) == VA_STATUS_SUCCESS;
    if (ok) {
      void* map = nullptr;
      ok = vaMapBuffer(dpy_, coded_, &map) == VA_STATUS_SUCCESS;
      for (auto* seg = static_cast<VACodedBufferSegment*>(ok ? map : nullptr); seg;
           seg = static_cast<VACodedBufferSegment*>(seg->next)) {
        const auto* bytes = static_cast<const uint8_t*>(seg->buf);
        out->annexB.insert(out->annexB.end(), bytes, bytes + seg->size);
      }
      if (map) vaUnmapBuffer(dpy_, coded_);
    }
    if (!ok || out->annexB.empty()) {
      // The next picture starts a new sequence.
      frameInGop_ = 0;
      out->annexB.clear();
      return false;
    }
    RewriteSpsVui(codec_, &out->annexB);
    out->keyframe = idr;
    cur_ ^= 1;
    ++frameInGop_;
    frameNum_ = (frameNum_ + 1) & 0xFF;
    return true;
  }

  EncoderConfig config_;
  std::string node_, vendor_;
  int fd_ = -1;
  VADisplay dpy_ = nullptr;
  VAProfile profile_ = VAProfileNone;
  VAEntrypoint entry_ = VAEntrypointEncSlice;
  Codec codec_ = Codec::kH264;
  uint32_t rcMode_ = 0;
  VAConfigID encCfg_ = VA_INVALID_ID, vppCfg_ = VA_INVALID_ID;
  VAContextID encCtx_ = VA_INVALID_ID, vppCtx_ = VA_INVALID_ID;
  VASurfaceID nv12_[2] = {VA_INVALID_SURFACE, VA_INVALID_SURFACE};
  VASurfaceID recon_[2] = {VA_INVALID_SURFACE, VA_INVALID_SURFACE};
  VASurfaceID upload_ = VA_INVALID_SURFACE;
  int uploadW_ = 0, uploadH_ = 0;
  PixelFormat uploadFormat_ = PixelFormat::kBGRx;
  VABufferID coded_ = VA_INVALID_ID;
  int width_ = 0, height_ = 0;
  int intraPeriod_ = 120;
  uint32_t bitsPerSecond_ = 0;
  bool rateChanged_ = false, first_ = true, refined_ = false;
  bool packed_ = false;  // our own parameter sets and slice headers
  int lastNv12_ = -1;
  int cur_ = 0;
  uint32_t frameInGop_ = 0, frameNum_ = 0, idrCount_ = 0;
  // HEVC tools and block sizes (the driver's, else common defaults:
  // 8x8 coding blocks in 32x32 trees, 4x4 to 32x32 transforms).
  bool amp_ = true, sao_ = false, temporalMvp_ = true, strongIntra_ = false, cuQpDelta_ = true;
  int log2MinCbMinus3_ = 0, log2MaxCtbMinus3_ = 2, log2MinTbMinus2_ = 0, log2MaxTbMinus2_ = 3;
  int maxDepthInter_ = 3, maxDepthIntra_ = 3;
};

}  // namespace

std::unique_ptr<VideoEncoder> MakeVaapiEncoder() { return std::make_unique<VaapiEncoder>(); }

}  // namespace shs
