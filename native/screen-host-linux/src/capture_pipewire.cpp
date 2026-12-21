#include "screen_host/capture_pipewire.h"

#include <linux/dma-buf.h>
#include <pipewire/pipewire.h>
#include <spa/buffer/meta.h>
#include <spa/param/buffers.h>
#include <spa/param/video/format-utils.h>
#include <spa/pod/builder.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>

#include "screen_host/clock.h"

namespace shs {

namespace {

constexpr uint64_t kModifierLinear = 0;  // DRM_FORMAT_MOD_LINEAR
constexpr int kDamageRects = 16;

size_t CursorMetaSize(int w, int h) {
  return sizeof(spa_meta_cursor) + sizeof(spa_meta_bitmap) + static_cast<size_t>(w) * h * 4;
}

bool ToPixelFormat(uint32_t spa, PixelFormat* out) {
  switch (spa) {
    case SPA_VIDEO_FORMAT_BGRx:
      *out = PixelFormat::kBGRx;
      return true;
    case SPA_VIDEO_FORMAT_BGRA:
      *out = PixelFormat::kBGRA;
      return true;
    case SPA_VIDEO_FORMAT_RGBx:
      *out = PixelFormat::kRGBx;
      return true;
    case SPA_VIDEO_FORMAT_RGBA:
      *out = PixelFormat::kRGBA;
      return true;
    default:
      return false;
  }
}

void PipeWireInitOnce() {
  static std::once_flag once;
  std::call_once(once, [] { pw_init(nullptr, nullptr); });
}

class PipeWireSource : public FrameSource {
 public:
  explicit PipeWireSource(const PipeWireOptions& o) : options_(o) {}
  ~PipeWireSource() override { Stop(); }

  bool Start(std::string* error) override {
    PipeWireInitOnce();
    loop_ = pw_thread_loop_new("shs-capture", nullptr);
    if (!loop_) return Fail(error, "pw_thread_loop_new failed");
    context_ = pw_context_new(pw_thread_loop_get_loop(loop_), nullptr, 0);
    if (!context_) return Fail(error, "pw_context_new failed");
    if (pw_thread_loop_start(loop_) < 0) return Fail(error, "pw_thread_loop_start failed");
    pw_thread_loop_lock(loop_);
    core_ = pw_context_connect_fd(context_, options_.fd, nullptr, 0);
    options_.fd = -1;  // the core owns it now
    if (!core_) {
      pw_thread_loop_unlock(loop_);
      return Fail(error, "pw_context_connect_fd failed");
    }
    stream_ = pw_stream_new(core_, "shinphony-screen",
                            pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture",
                                              PW_KEY_MEDIA_ROLE, "Screen", nullptr));
    if (!stream_) {
      pw_thread_loop_unlock(loop_);
      return Fail(error, "pw_stream_new failed");
    }
    static const pw_stream_events kEvents = [] {
      pw_stream_events e{};
      e.version = PW_VERSION_STREAM_EVENTS;
      e.state_changed = [](void* d, pw_stream_state, pw_stream_state state, const char*) {
        static_cast<PipeWireSource*>(d)->OnState(state);
      };
      e.param_changed = [](void* d, uint32_t id, const spa_pod* param) {
        static_cast<PipeWireSource*>(d)->OnParam(id, param);
      };
      e.process = [](void* d) { static_cast<PipeWireSource*>(d)->OnProcess(); };
      return e;
    }();
    pw_stream_add_listener(stream_, &listener_, &kEvents, this);
    uint8_t buffer[2048];
    spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof buffer);
    const spa_pod* params[2];
    int n = 0;
    if (options_.dmabuf) params[n++] = FormatPod(&b, true);
    params[n++] = FormatPod(&b, false);
    const int r = pw_stream_connect(stream_, PW_DIRECTION_INPUT, options_.nodeId,
                                    static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS),
                                    params, static_cast<uint32_t>(n));
    pw_thread_loop_unlock(loop_);
    if (r < 0) return Fail(error, "pw_stream_connect failed");
    std::unique_lock<std::mutex> lock(mu_);
    cv_.wait_for(lock, std::chrono::milliseconds(options_.startTimeoutMs), [&] { return width_ > 0 || ended_; });
    if (width_ <= 0) {
      lock.unlock();
      return Fail(error, ended_ ? "PipeWire stream ended" : "PipeWire stream did not start");
    }
    return true;
  }

  void Stop() override {
    if (loop_) {
      pw_thread_loop_lock(loop_);
      {
        std::lock_guard<std::mutex> lock(mu_);
        latest_ = using_ = nullptr;
      }
      if (stream_) {
        pw_stream_disconnect(stream_);
        pw_stream_destroy(stream_);
        stream_ = nullptr;
      }
      if (core_) {
        pw_core_disconnect(core_);
        core_ = nullptr;
      }
      pw_thread_loop_unlock(loop_);
      pw_thread_loop_stop(loop_);
    }
    if (context_) pw_context_destroy(context_);
    context_ = nullptr;
    if (loop_) pw_thread_loop_destroy(loop_);
    loop_ = nullptr;
    if (options_.fd >= 0) close(options_.fd);
    options_.fd = -1;
    Unmap();
  }

  bool Next(int timeoutMs, FrameInfo* info) override {
    std::unique_lock<std::mutex> lock(mu_);
    cv_.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] { return hasNew_ || ended_; });
    if (!hasNew_) return false;
    *info = std::move(pending_);
    pending_ = FrameInfo{};
    hasNew_ = false;
    damageUnknown_ = false;
    return true;
  }

  bool Acquire(Picture* p, bool cpu) override {
    std::lock_guard<std::mutex> lock(mu_);
    if (!latest_) return false;
    using_ = latest_;
    const spa_data& d = using_->buffer->datas[0];
    p->width = width_;
    p->height = height_;
    p->format = format_;
    p->stride = d.chunk->stride > 0 ? d.chunk->stride : width_ * 4;
    p->data = nullptr;
    p->dmabufFd = -1;
    if (d.type == SPA_DATA_DmaBuf) {
      p->dmabufFd = static_cast<int>(d.fd);
      p->offset = d.chunk->offset;
      p->modifier = modifier_;
      if (cpu) {
        if (modifier_ != kModifierLinear || !Map(d)) return false;
        p->data = static_cast<const uint8_t*>(mapped_) + d.chunk->offset;
      }
    } else if (d.data) {
      p->data = static_cast<const uint8_t*>(d.data) + d.chunk->offset;
    } else {
      return false;
    }
    return true;
  }

  void Release() override {
    if (!loop_) return;
    Unmap();
    pw_thread_loop_lock(loop_);
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (using_ && using_ != latest_ && stream_) pw_stream_queue_buffer(stream_, using_);
      using_ = nullptr;
    }
    pw_thread_loop_unlock(loop_);
  }

  int width() const override { return width_; }
  int height() const override { return height_; }
  bool ended() const override { return ended_; }

 private:
  bool Fail(std::string* error, const char* why) {
    if (error) *error = why;
    return false;
  }

  const spa_pod* FormatPod(spa_pod_builder* b, bool dmabuf) {
    spa_pod_frame f;
    spa_pod_builder_push_object(b, &f, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat);
    spa_rectangle def = SPA_RECTANGLE(1920, 1080), min = SPA_RECTANGLE(16, 16), max = SPA_RECTANGLE(8192, 8192);
    spa_fraction fdef = SPA_FRACTION(60, 1), fmin = SPA_FRACTION(0, 1), fmax = SPA_FRACTION(240, 1);
    spa_pod_builder_add(b, SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype,
                        SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format,
                        SPA_POD_CHOICE_ENUM_Id(5, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRA,
                                               SPA_VIDEO_FORMAT_RGBx, SPA_VIDEO_FORMAT_RGBA),
                        SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&def, &min, &max),
                        SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&fdef, &fmin, &fmax), 0);
    if (dmabuf) {
      // Linear only: VA-API imports it on any GPU, and the CPU can map it.
      spa_pod_builder_prop(b, SPA_FORMAT_VIDEO_modifier, SPA_POD_PROP_FLAG_MANDATORY);
      spa_pod_builder_long(b, static_cast<int64_t>(kModifierLinear));
    }
    return static_cast<const spa_pod*>(spa_pod_builder_pop(b, &f));
  }

  void OnState(pw_stream_state state) {
    if (state == PW_STREAM_STATE_ERROR || state == PW_STREAM_STATE_UNCONNECTED) {
      std::lock_guard<std::mutex> lock(mu_);
      ended_ = true;
      cv_.notify_all();
    }
  }

  void OnParam(uint32_t id, const spa_pod* param) {
    if (id != SPA_PARAM_Format || !param) return;
    spa_video_info_raw raw{};
    if (spa_format_video_raw_parse(param, &raw) < 0) return;
    PixelFormat pf;
    if (!ToPixelFormat(raw.format, &pf)) return;
    const bool dmabuf = spa_pod_find_prop(param, nullptr, SPA_FORMAT_VIDEO_modifier) != nullptr;
    uint8_t buffer[1024];
    spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof buffer);
    const spa_pod* params[4];
    const int dataTypes = dmabuf ? (1 << SPA_DATA_DmaBuf) : ((1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr));
    params[0] = static_cast<const spa_pod*>(spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8),
        SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(dataTypes)));
    params[1] = static_cast<const spa_pod*>(
        spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type,
                                   SPA_POD_Id(SPA_META_Header), SPA_PARAM_META_size, SPA_POD_Int(sizeof(spa_meta_header))));
    params[2] = static_cast<const spa_pod*>(spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_VideoDamage),
        SPA_PARAM_META_size,
        SPA_POD_CHOICE_RANGE_Int(static_cast<int>(sizeof(spa_meta_region) * kDamageRects),
                                 static_cast<int>(sizeof(spa_meta_region)),
                                 static_cast<int>(sizeof(spa_meta_region) * kDamageRects))));
    params[3] = static_cast<const spa_pod*>(spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Cursor),
        SPA_PARAM_META_size,
        SPA_POD_CHOICE_RANGE_Int(static_cast<int>(CursorMetaSize(64, 64)), static_cast<int>(CursorMetaSize(1, 1)),
                                 static_cast<int>(CursorMetaSize(256, 256)))));
    pw_stream_update_params(stream_, params, 4);
    std::lock_guard<std::mutex> lock(mu_);
    width_ = static_cast<int>(raw.size.width);
    height_ = static_cast<int>(raw.size.height);
    format_ = pf;
    dmabuf_ = dmabuf;
    modifier_ = dmabuf ? raw.modifier : 0;
    cv_.notify_all();
  }

  void OnProcess() {
    pw_buffer* newest = nullptr;
    while (pw_buffer* b = pw_stream_dequeue_buffer(stream_)) {
      Handle(b, &newest);
    }
    (void)newest;
  }

  // One dequeued buffer: cursor and damage into the pending info; a buffer
  // with a picture becomes the newest (the one before goes back unless the
  // pipeline holds it).
  void Handle(pw_buffer* pb, pw_buffer** newest) {
    spa_buffer* buf = pb->buffer;
    const int64_t now = NowMicros();
    bool picture = buf->n_datas > 0 && buf->datas[0].chunk && buf->datas[0].chunk->size > 0 &&
                   !(buf->datas[0].chunk->flags & SPA_CHUNK_FLAG_CORRUPTED);
    if (auto* h = static_cast<spa_meta_header*>(spa_buffer_find_meta_data(buf, SPA_META_Header, sizeof(spa_meta_header)))) {
      if (h->flags & SPA_META_HEADER_FLAG_CORRUPTED) picture = false;
    }
    std::lock_guard<std::mutex> lock(mu_);
    spa_meta* cm = spa_buffer_find_meta(buf, SPA_META_Cursor);
    if (auto* c = cm && cm->size >= sizeof(spa_meta_cursor) ? static_cast<spa_meta_cursor*>(cm->data) : nullptr) {
      const bool visible = spa_meta_cursor_is_valid(c);
      // A new shape comes with a bitmap (bitmap_offset), the position alone
      // without one.
      if (visible && c->bitmap_offset >= sizeof(spa_meta_cursor) &&
          c->bitmap_offset + sizeof(spa_meta_bitmap) <= cm->size) {
        const auto* bm = SPA_PTROFF(c, c->bitmap_offset, const spa_meta_bitmap);
        const size_t start = c->bitmap_offset + bm->offset;
        if (bm->size.width > 0 && bm->size.height > 0 && bm->offset >= sizeof(spa_meta_bitmap) && start < cm->size) {
          CursorBitmap shape = CursorFromSpa(bm->format, static_cast<int>(bm->size.width),
                                             static_cast<int>(bm->size.height), bm->stride,
                                             SPA_PTROFF(c, start, const uint8_t), cm->size - start);
          if (!shape.rgba.empty()) {
            pending_.cursorShapeUpdated = true;
            pending_.cursorShape = std::move(shape);
            pending_.cursorHotX = c->hotspot.x;
            pending_.cursorHotY = c->hotspot.y;
            hasNew_ = true;
          }
        }
      }
      if (visible != cursorVisible_ || (visible && (c->position.x != cursorX_ || c->position.y != cursorY_))) {
        cursorVisible_ = visible;
        if (visible) {
          cursorX_ = c->position.x;
          cursorY_ = c->position.y;
        }
        pending_.cursorUpdated = true;
        pending_.cursorVisible = cursorVisible_;
        pending_.cursorX = cursorX_;
        pending_.cursorY = cursorY_;
        hasNew_ = true;
      }
    }
    if (!picture) {
      pw_stream_queue_buffer(stream_, pb);
      if (hasNew_) cv_.notify_all();
      return;
    }
    if (spa_meta* m = spa_buffer_find_meta(buf, SPA_META_VideoDamage)) {
      spa_meta_region* r;
      bool any = false;
      spa_meta_for_each(r, m) {
        if (!spa_meta_region_is_valid(r)) break;
        pending_.damage.push_back({r->region.position.x, r->region.position.y,
                                   r->region.position.x + static_cast<int>(r->region.size.width),
                                   r->region.position.y + static_cast<int>(r->region.size.height)});
        any = true;
      }
      // No valid rectangle: the producer did not say; assume all changed.
      if (!any) damageUnknown_ = true;
    } else {
      damageUnknown_ = true;
    }
    pending_.damageKnown = !damageUnknown_;
    if (damageUnknown_) pending_.damage.clear();
    pending_.pictureChanged = true;
    pending_.captureMicros = now;
    if (latest_ && latest_ != using_) pw_stream_queue_buffer(stream_, latest_);
    latest_ = pb;
    *newest = pb;
    hasNew_ = true;
    cv_.notify_all();
  }

  bool Map(const spa_data& d) {
    Unmap();
    const size_t size = static_cast<size_t>(d.chunk->offset) + static_cast<size_t>(d.chunk->stride) * height_;
    void* p = mmap(nullptr, size, PROT_READ, MAP_SHARED, static_cast<int>(d.fd), 0);
    if (p == MAP_FAILED) return false;
    mapped_ = p;
    mappedSize_ = size;
    mappedFd_ = static_cast<int>(d.fd);
    dma_buf_sync sync{DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
    ioctl(mappedFd_, DMA_BUF_IOCTL_SYNC, &sync);
    return true;
  }

  void Unmap() {
    if (!mapped_) return;
    dma_buf_sync sync{DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ};
    ioctl(mappedFd_, DMA_BUF_IOCTL_SYNC, &sync);
    munmap(mapped_, mappedSize_);
    mapped_ = nullptr;
  }

  PipeWireOptions options_;
  pw_thread_loop* loop_ = nullptr;
  pw_context* context_ = nullptr;
  pw_core* core_ = nullptr;
  pw_stream* stream_ = nullptr;
  spa_hook listener_{};

  std::mutex mu_;
  std::condition_variable cv_;
  int width_ = 0, height_ = 0;
  PixelFormat format_ = PixelFormat::kBGRx;
  bool dmabuf_ = false;
  uint64_t modifier_ = 0;
  bool ended_ = false;
  pw_buffer* latest_ = nullptr;  // the newest buffer with a picture
  pw_buffer* using_ = nullptr;   // the one the pipeline holds (Acquire .. Release)
  FrameInfo pending_;
  bool hasNew_ = false;
  bool damageUnknown_ = false;
  bool cursorVisible_ = false;
  int cursorX_ = 0, cursorY_ = 0;
  void* mapped_ = nullptr;
  size_t mappedSize_ = 0;
  int mappedFd_ = -1;
};

}  // namespace

std::unique_ptr<FrameSource> MakePipeWireSource(const PipeWireOptions& options) {
  return std::make_unique<PipeWireSource>(options);
}

}  // namespace shs
