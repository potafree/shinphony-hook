// libei (MIT) sender context on the portal's ConnectToEIS fd: bind the
// seat's absolute pointer, button, scroll and keyboard capabilities, start
// emulating on every resumed device, and send events with a frame each.
// libei is not thread-safe: one mutex covers every call into it; a thread
// dispatches the connection.
#include <libei.h>
#include <poll.h>
#include <sys/mman.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "screen_host/input_linux.h"

namespace shs {

namespace {

constexpr int64_t kReadyGraceMs = 5000;  // no device by then: input is blocked

class EisBackend : public InputBackend {
 public:
  explicit EisBackend(EisTarget target) : target_(std::move(target)) { fallbackKeymap_ = XkbKeymap::FromNames(""); }

  ~EisBackend() override {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
    std::lock_guard<std::mutex> lock(mu_);
    for (Dev& d : devices_) {
      if (d.emulating) ei_device_stop_emulating(d.device);
      ei_device_unref(d.device);
    }
    devices_.clear();
    if (ei_) ei_unref(ei_);
  }

  bool Setup(int fd, std::string* error) {
    ei_ = ei_new_sender(this);
    if (!ei_) {
      *error = "libei: no context";
      return false;
    }
    ei_configure_name(ei_, "Shinphony Hook");
    const int r = ei_setup_backend_fd(ei_, fd);
    if (r < 0) {
      *error = std::string("libei: ") + std::strerror(-r);
      return false;
    }
    started_ = std::chrono::steady_clock::now();
    thread_ = std::thread([this] { Loop(); });
    return true;
  }

  // Waits for the first emulating pointer or keyboard device.
  void WaitReady(int ms) {
    std::unique_lock<std::mutex> lock(mu_);
    readyCv_.wait_for(lock, std::chrono::milliseconds(ms), [&] { return ReadyLocked() || disconnected_; });
  }

  const char* name() const override { return "libei"; }

  void MoveTo(double fx, double fy) override {
    std::lock_guard<std::mutex> lock(mu_);
    Dev* d = Find(EI_DEVICE_CAP_POINTER_ABSOLUTE, EI_DEVICE_CAP_POINTER_ABSOLUTE);
    if (!d) return;
    double rx = target_.x, ry = target_.y, rw = target_.width, rh = target_.height;
    if (ei_region* r = Region(d->device)) {
      rx = ei_region_get_x(r);
      ry = ei_region_get_y(r);
      rw = ei_region_get_width(r);
      rh = ei_region_get_height(r);
    }
    if (rw <= 0 || rh <= 0) return;
    const double x = rx + std::clamp(fx * rw, 0.0, rw - 1.0), y = ry + std::clamp(fy * rh, 0.0, rh - 1.0);
    ei_device_pointer_motion_absolute(d->device, x, y);
    ei_device_frame(d->device, ei_now(ei_));
  }

  void Button(uint32_t button, bool down) override {
    std::lock_guard<std::mutex> lock(mu_);
    Dev* d = Find(EI_DEVICE_CAP_BUTTON, EI_DEVICE_CAP_POINTER_ABSOLUTE);
    if (!d) return;
    ei_device_button_button(d->device, button, down);
    ei_device_frame(d->device, ei_now(ei_));
  }

  void Scroll(int dx, int dy) override {
    std::lock_guard<std::mutex> lock(mu_);
    Dev* d = Find(EI_DEVICE_CAP_SCROLL, EI_DEVICE_CAP_POINTER_ABSOLUTE);
    if (!d || (!dx && !dy)) return;
    // One wheel detent is 120; positive y scrolls down, positive x right.
    ei_device_scroll_discrete(d->device, dx * 120, dy * 120);
    ei_device_frame(d->device, ei_now(ei_));
  }

  void Key(uint32_t evdev, bool down) override {
    std::lock_guard<std::mutex> lock(mu_);
    Dev* d = Find(EI_DEVICE_CAP_KEYBOARD, EI_DEVICE_CAP_KEYBOARD);
    if (!d) return;
    ei_device_keyboard_key(d->device, evdev, down);
    ei_device_frame(d->device, ei_now(ei_));
  }

  const XkbKeymap* keymap() const override {
    const XkbKeymap* k = keymap_.load();
    return k ? k : fallbackKeymap_.get();
  }
  uint32_t group() const override { return group_; }
  bool capsLock() const override { return caps_; }

  EisState eis() const override {
    std::lock_guard<std::mutex> lock(mu_);
    if (disconnected_) return EisState::kRevoked;
    if (ReadyLocked()) return EisState::kReady;
    if (everReady_) return EisState::kRevoked;
    const auto waited = std::chrono::steady_clock::now() - started_;
    return waited > std::chrono::milliseconds(kReadyGraceMs) ? EisState::kRevoked : EisState::kWaiting;
  }

 private:
  struct Dev {
    ei_device* device = nullptr;
    bool emulating = false;
  };

  bool ReadyLocked() const {
    for (const Dev& d : devices_) {
      if (d.emulating && (ei_device_has_capability(d.device, EI_DEVICE_CAP_POINTER_ABSOLUTE) ||
                          ei_device_has_capability(d.device, EI_DEVICE_CAP_KEYBOARD))) {
        return true;
      }
    }
    return false;
  }

  // An emulating device with cap, one that also has prefer first.
  Dev* Find(ei_device_capability cap, ei_device_capability prefer) {
    Dev* any = nullptr;
    for (Dev& d : devices_) {
      if (!d.emulating || !ei_device_has_capability(d.device, cap)) continue;
      if (ei_device_has_capability(d.device, prefer)) return &d;
      if (!any) any = &d;
    }
    return any;
  }

  // The region of the stream: its mapping id, else its logical rectangle,
  // else the first.
  ei_region* Region(ei_device* device) {
    ei_region* first = nullptr;
    ei_region* rect = nullptr;
    for (size_t i = 0;; ++i) {
      ei_region* r = ei_device_get_region(device, i);
      if (!r) break;
      if (!first) first = r;
      const char* id = ei_region_get_mapping_id(r);
      if (!target_.mappingId.empty() && id && target_.mappingId == id) return r;
      if (!rect && target_.width > 0 && static_cast<int>(ei_region_get_x(r)) == target_.x &&
          static_cast<int>(ei_region_get_y(r)) == target_.y &&
          static_cast<int>(ei_region_get_width(r)) == target_.width &&
          static_cast<int>(ei_region_get_height(r)) == target_.height) {
        rect = r;
      }
    }
    return rect ? rect : first;
  }

  void LoadKeymap(ei_device* device) {
    ei_keymap* km = ei_device_keyboard_get_keymap(device);
    if (!km || ei_keymap_get_type(km) != EI_KEYMAP_TYPE_XKB) return;
    const size_t size = ei_keymap_get_size(km);
    const int fd = ei_keymap_get_fd(km);
    if (fd < 0 || size == 0 || size > (size_t{8} << 20)) return;
    void* p = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (p == MAP_FAILED) return;
    const auto* c = static_cast<const char*>(p);
    std::string text(c, strnlen(c, size));
    munmap(p, size);
    if (std::unique_ptr<XkbKeymap> k = XkbKeymap::FromString(text)) {
      keymaps_.push_back(std::move(k));  // older ones stay alive: the input thread may hold one
      keymap_ = keymaps_.back().get();
      if (const XkbKeymap* cur = keymap_.load()) capsMask_ = cur->capsLockMask();
    }
  }

  void Handle(ei_event* ev) {
    switch (ei_event_get_type(ev)) {
      case EI_EVENT_DISCONNECT:
        disconnected_ = true;
        break;
      case EI_EVENT_SEAT_ADDED: {
        ei_seat* seat = ei_event_get_seat(ev);
        std::vector<ei_device_capability> caps;
        for (ei_device_capability c : {EI_DEVICE_CAP_POINTER_ABSOLUTE, EI_DEVICE_CAP_BUTTON, EI_DEVICE_CAP_SCROLL,
                                       EI_DEVICE_CAP_KEYBOARD}) {
          if (ei_seat_has_capability(seat, c)) caps.push_back(c);
        }
        caps.resize(4, static_cast<ei_device_capability>(0));
        // A 0-terminated list: unused slots end it early.
        ei_seat_bind_capabilities(seat, caps[0], caps[1], caps[2], caps[3], nullptr);
        break;
      }
      case EI_EVENT_DEVICE_ADDED: {
        ei_device* d = ei_event_get_device(ev);
        devices_.push_back({ei_device_ref(d), false});
        if (ei_device_has_capability(d, EI_DEVICE_CAP_KEYBOARD)) LoadKeymap(d);
        break;
      }
      case EI_EVENT_DEVICE_REMOVED: {
        ei_device* d = ei_event_get_device(ev);
        for (auto it = devices_.begin(); it != devices_.end(); ++it) {
          if (it->device == d) {
            ei_device_unref(it->device);
            devices_.erase(it);
            break;
          }
        }
        break;
      }
      case EI_EVENT_DEVICE_PAUSED:
        for (Dev& d : devices_) {
          if (d.device == ei_event_get_device(ev)) d.emulating = false;
        }
        break;
      case EI_EVENT_DEVICE_RESUMED:
        for (Dev& d : devices_) {
          if (d.device == ei_event_get_device(ev) && !d.emulating) {
            ei_device_start_emulating(d.device, ++sequence_);
            d.emulating = true;
          }
        }
        if (ReadyLocked()) everReady_ = true;
        break;
      case EI_EVENT_KEYBOARD_MODIFIERS:
        caps_ = capsMask_ && (ei_event_keyboard_get_xkb_mods_locked(ev) & capsMask_);
        group_ = ei_event_keyboard_get_xkb_group(ev);
        break;
      default:
        break;
    }
  }

  void Loop() {
    while (!stop_) {
      pollfd p{ei_get_fd(ei_), POLLIN, 0};
      if (poll(&p, 1, 100) <= 0) continue;
      std::lock_guard<std::mutex> lock(mu_);
      ei_dispatch(ei_);
      while (ei_event* ev = ei_get_event(ei_)) {
        Handle(ev);
        ei_event_unref(ev);
      }
      readyCv_.notify_all();
      if (disconnected_) break;
    }
  }

  EisTarget target_;
  ei* ei_ = nullptr;
  mutable std::mutex mu_;
  std::condition_variable readyCv_;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::vector<Dev> devices_;
  uint32_t sequence_ = 0;
  bool disconnected_ = false, everReady_ = false;
  std::chrono::steady_clock::time_point started_;
  std::vector<std::unique_ptr<XkbKeymap>> keymaps_;
  std::atomic<const XkbKeymap*> keymap_{nullptr};
  std::unique_ptr<XkbKeymap> fallbackKeymap_;
  uint32_t capsMask_ = 0;
  std::atomic<bool> caps_{false};
  std::atomic<uint32_t> group_{0};
};

}  // namespace

std::unique_ptr<InputBackend> MakeEisBackend(int fd, const EisTarget& target, int waitMs, std::string* error) {
  std::string why;
  auto b = std::make_unique<EisBackend>(target);
  if (!b->Setup(fd, &why)) {
    if (error) *error = why;
    return nullptr;
  }
  b->WaitReady(waitMs);
  return b;
}

}  // namespace shs
