// The libei backend against a real EIS server in this process (libeis, MIT,
// test only): seat binding, resumed devices, the region of the stream,
// absolute motion, buttons, discrete scroll, keys, the server's keymap, and
// the devices taken away again (InputBlocked).
#include <libeis.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "check.h"
#include "screen_host/input_linux.h"

namespace {

class FakeEis {
 public:
  FakeEis() {
    ctx_ = eis_new(this);
    eis_setup_backend_fd(ctx_);
    clientFd_ = eis_backend_fd_add_client(ctx_);
    thread_ = std::thread([this] { Loop(); });
  }
  ~FakeEis() {
    stop_ = true;
    thread_.join();
    std::lock_guard<std::mutex> lock(mu_);
    for (eis_device* d : devices_) eis_device_unref(d);
    if (seat_) eis_seat_unref(seat_);
    eis_unref(ctx_);
  }
  int clientFd() const { return clientFd_; }
  std::vector<std::string> Events() {
    std::lock_guard<std::mutex> lock(mu_);
    return events_;
  }
  void Clear() {
    std::lock_guard<std::mutex> lock(mu_);
    events_.clear();
  }
  bool WaitFor(size_t n, int ms = 2000) {
    for (int i = 0; i < ms / 5; ++i) {
      if (Events().size() >= n) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return Events().size() >= n;
  }
  void RemoveDevices() {
    std::lock_guard<std::mutex> lock(mu_);
    for (eis_device* d : devices_) eis_device_remove(d);
  }

 private:
  void AddDevices() {
    // An absolute pointer with two regions (the stream is the second, by
    // its mapping id), and a keyboard with a German keymap.
    eis_device* p = eis_seat_new_device(seat_);
    eis_device_configure_name(p, "abs");
    eis_device_configure_type(p, EIS_DEVICE_TYPE_VIRTUAL);
    eis_device_configure_capability(p, EIS_DEVICE_CAP_POINTER_ABSOLUTE);
    eis_device_configure_capability(p, EIS_DEVICE_CAP_BUTTON);
    eis_device_configure_capability(p, EIS_DEVICE_CAP_SCROLL);
    for (auto [x, y, w, h, id] : {std::tuple{0u, 0u, 1920u, 1080u, "other"}, {1920u, 0u, 2560u, 1440u, "stream-7"}}) {
      eis_region* r = eis_device_new_region(p);
      eis_region_set_offset(r, x, y);
      eis_region_set_size(r, w, h);
      eis_region_set_mapping_id(r, id);
      eis_region_add(r);
      eis_region_unref(r);
    }
    eis_device_add(p);
    eis_device_resume(p);
    devices_.push_back(p);

    eis_device* k = eis_seat_new_device(seat_);
    eis_device_configure_name(k, "kbd");
    eis_device_configure_type(k, EIS_DEVICE_TYPE_VIRTUAL);
    eis_device_configure_capability(k, EIS_DEVICE_CAP_KEYBOARD);
    auto de = shs::XkbKeymap::FromNames("de");
    if (de) {
      const std::string text = de->AsString();
      const int fd = memfd_create("keymap", MFD_CLOEXEC);
      if (fd >= 0 && write(fd, text.c_str(), text.size() + 1) == static_cast<ssize_t>(text.size() + 1)) {
        eis_keymap* km = eis_device_new_keymap(k, EIS_KEYMAP_TYPE_XKB, fd, text.size() + 1);
        eis_keymap_add(km);
        eis_keymap_unref(km);
      }
      if (fd >= 0) close(fd);
    }
    eis_device_add(k);
    eis_device_resume(k);
    devices_.push_back(k);
  }

  void Handle(eis_event* ev) {
    char b[96];
    switch (eis_event_get_type(ev)) {
      case EIS_EVENT_CLIENT_CONNECT: {
        eis_client* c = eis_event_get_client(ev);
        eis_client_connect(c);
        seat_ = eis_client_new_seat(c, "seat0");
        for (eis_device_capability cap : {EIS_DEVICE_CAP_POINTER_ABSOLUTE, EIS_DEVICE_CAP_BUTTON, EIS_DEVICE_CAP_SCROLL,
                                          EIS_DEVICE_CAP_KEYBOARD}) {
          eis_seat_configure_capability(seat_, cap);
        }
        eis_seat_add(seat_);
        break;
      }
      case EIS_EVENT_SEAT_BIND:
        if (devices_.empty() && eis_event_seat_has_capability(ev, EIS_DEVICE_CAP_POINTER_ABSOLUTE) &&
            eis_event_seat_has_capability(ev, EIS_DEVICE_CAP_KEYBOARD)) {
          AddDevices();
        }
        break;
      case EIS_EVENT_DEVICE_START_EMULATING:
        events_.push_back(std::string("start ") + eis_device_get_name(eis_event_get_device(ev)));
        break;
      case EIS_EVENT_POINTER_MOTION_ABSOLUTE:
        std::snprintf(b, sizeof b, "abs %.0f %.0f", eis_event_pointer_get_absolute_x(ev),
                      eis_event_pointer_get_absolute_y(ev));
        events_.push_back(b);
        break;
      case EIS_EVENT_BUTTON_BUTTON:
        events_.push_back("button " + std::to_string(eis_event_button_get_button(ev)) +
                          (eis_event_button_get_is_press(ev) ? " down" : " up"));
        break;
      case EIS_EVENT_SCROLL_DISCRETE:
        events_.push_back("scroll " + std::to_string(eis_event_scroll_get_discrete_dx(ev)) + " " +
                          std::to_string(eis_event_scroll_get_discrete_dy(ev)));
        break;
      case EIS_EVENT_KEYBOARD_KEY:
        events_.push_back("key " + std::to_string(eis_event_keyboard_get_key(ev)) +
                          (eis_event_keyboard_get_key_is_press(ev) ? " down" : " up"));
        break;
      default:
        break;
    }
  }

  void Loop() {
    while (!stop_) {
      pollfd p{eis_get_fd(ctx_), POLLIN, 0};
      if (poll(&p, 1, 20) <= 0) continue;
      std::lock_guard<std::mutex> lock(mu_);
      eis_dispatch(ctx_);
      while (eis_event* ev = eis_get_event(ctx_)) {
        Handle(ev);
        eis_event_unref(ev);
      }
    }
  }

  eis* ctx_ = nullptr;
  int clientFd_ = -1;
  std::thread thread_;
  std::atomic<bool> stop_{false};
  std::mutex mu_;
  eis_seat* seat_ = nullptr;
  std::vector<eis_device*> devices_;
  std::vector<std::string> events_;
};

}  // namespace

TEST(EisBackendInjectsOnTheStreamsRegion) {
  FakeEis server;
  CHECK(server.clientFd() >= 0);
  std::string error;
  shs::EisTarget target{"stream-7", 1920, 0, 2560, 1440};
  auto b = shs::MakeEisBackend(server.clientFd(), target, 2000, &error);
  CHECK(b != nullptr);
  if (!b) {
    std::fprintf(stderr, "  libei: %s\n", error.c_str());
    return;
  }
  CHECK(std::string(b->name()) == "libei");
  CHECK(b->eis() == shs::EisState::kReady);
  CHECK(server.WaitFor(2));  // both devices start emulating
  server.Clear();
  b->MoveTo(0.5, 0.25);
  b->MoveTo(1.0, 1.0);  // stays inside the region
  b->Button(shs::kBtnLeft, true);
  b->Button(shs::kBtnLeft, false);
  b->Scroll(0, 3);
  b->Scroll(-1, 0);
  b->Key(30, true);
  b->Key(30, false);
  CHECK(server.WaitFor(8));
  CHECK((server.Events() == std::vector<std::string>{"abs 3200 360", "abs 4479 1439", "button 272 down",
                                                     "button 272 up", "scroll 0 360", "scroll -120 0", "key 30 down",
                                                     "key 30 up"}));
  // The server's keymap (German): z is on the Y key.
  const shs::XkbKeymap* km = b->keymap();
  CHECK(km != nullptr);
  if (km) {
    std::optional<shs::KeyStroke> z = km->LookupChar('z');
    CHECK(z && z->evdev == 21);
  }
  // The devices go away: input is blocked.
  server.RemoveDevices();
  bool revoked = false;
  for (int i = 0; i < 200 && !revoked; ++i) {
    revoked = b->eis() == shs::EisState::kRevoked;
    if (!revoked) std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  CHECK(revoked);
  b->Key(30, true);  // no device: nothing, no crash
}

TEST(EisBackendFindsTheRegionByItsRectangle) {
  FakeEis server;
  std::string error;
  shs::EisTarget target{"", 1920, 0, 2560, 1440};  // no mapping id (older portals)
  auto b = shs::MakeEisBackend(server.clientFd(), target, 2000, &error);
  CHECK(b != nullptr);
  if (!b) return;
  CHECK(server.WaitFor(2));
  server.Clear();
  b->MoveTo(0, 0);
  CHECK(server.WaitFor(1));
  CHECK((server.Events() == std::vector<std::string>{"abs 1920 0"}));
}
