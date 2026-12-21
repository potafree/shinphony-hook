#include "screen_host/input_linux.h"

#include <gio/gio.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>

#include "screen_host/portal_linux.h"

namespace shs {

namespace {

constexpr const char* kBusName = "org.freedesktop.portal.Desktop";
constexpr const char* kObject = "/org/freedesktop/portal/desktop";
constexpr const char* kRemoteDesktop = "org.freedesktop.portal.RemoteDesktop";
constexpr uint32_t kKeysymV = 0x76;
constexpr int kPasteSettleMs = 30;  // the compositor takes the new selection before Ctrl+V

bool IsShiftKeysym(uint32_t k) { return k == 0xffe1 || k == 0xffe2; }

// Ctrl, Alt, Meta, Super, Hyper, AltGr (ISO_Level3_Shift), Mode_switch.
bool IsOtherModifier(uint32_t k) {
  return (k >= 0xffe3 && k <= 0xffe4) || (k >= 0xffe7 && k <= 0xffee) || k == 0xfe03 || k == 0xff7e;
}

// The D-Bus fallback: every event is an asynchronous call on the session
// bus (in order: one connection keeps the order of its messages).
class PortalNotify : public InputBackend {
 public:
  PortalNotify(GDBusConnection* bus, std::string session, uint32_t node, int w, int h, std::unique_ptr<XkbKeymap> km)
      : bus_(G_DBUS_CONNECTION(g_object_ref(bus))),
        session_(std::move(session)),
        node_(node),
        w_(w),
        h_(h),
        keymap_(std::move(km)) {}
  ~PortalNotify() override {
    g_dbus_connection_flush_sync(bus_, nullptr, nullptr);
    g_object_unref(bus_);
  }
  const char* name() const override { return "portal"; }
  void MoveTo(double fx, double fy) override {
    if (w_ <= 0 || h_ <= 0) return;
    const double x = std::clamp(fx * w_, 0.0, w_ - 1.0), y = std::clamp(fy * h_, 0.0, h_ - 1.0);
    Call("NotifyPointerMotionAbsolute", g_variant_new("(o@a{sv}udd)", session_.c_str(), Empty(), node_, x, y));
  }
  void Button(uint32_t button, bool down) override {
    Call("NotifyPointerButton", g_variant_new("(o@a{sv}iu)", session_.c_str(), Empty(), static_cast<gint32>(button),
                                              down ? 1u : 0u));
  }
  void Scroll(int dx, int dy) override {
    // axis 0 vertical, 1 horizontal; positive steps scroll down / right.
    if (dy) Call("NotifyPointerAxisDiscrete", g_variant_new("(o@a{sv}ui)", session_.c_str(), Empty(), 0u, dy));
    if (dx) Call("NotifyPointerAxisDiscrete", g_variant_new("(o@a{sv}ui)", session_.c_str(), Empty(), 1u, dx));
  }
  void Key(uint32_t evdev, bool down) override {
    Call("NotifyKeyboardKeycode", g_variant_new("(o@a{sv}iu)", session_.c_str(), Empty(), static_cast<gint32>(evdev),
                                                down ? 1u : 0u));
  }
  bool Keysym(uint32_t keysym, bool down) override {
    Call("NotifyKeyboardKeysym", g_variant_new("(o@a{sv}iu)", session_.c_str(), Empty(),
                                               static_cast<gint32>(keysym), down ? 1u : 0u));
    return true;
  }
  bool keysyms() const override { return true; }
  const XkbKeymap* keymap() const override { return keymap_.get(); }

 private:
  static GVariant* Empty() { return g_variant_new_array(G_VARIANT_TYPE("{sv}"), nullptr, 0); }
  void Call(const char* method, GVariant* args) {
    g_dbus_connection_call(bus_, kBusName, kObject, kRemoteDesktop, method, args, nullptr, G_DBUS_CALL_FLAGS_NONE, -1,
                           nullptr, nullptr, nullptr);
  }
  GDBusConnection* bus_;
  std::string session_;
  uint32_t node_;
  int w_, h_;
  std::unique_ptr<XkbKeymap> keymap_;
};

}  // namespace

std::unique_ptr<InputBackend> MakePortalNotifyBackend(GDBusConnection* bus, const std::string& session,
                                                      uint32_t streamNode, int streamW, int streamH,
                                                      std::unique_ptr<XkbKeymap> keymap) {
  if (!bus || session.empty()) return nullptr;
  return std::make_unique<PortalNotify>(bus, session, streamNode, streamW, streamH, std::move(keymap));
}

void InputLink::Publish(std::shared_ptr<PortalSession> portal, int videoW, int videoH, int streamW, int streamH) {
  std::lock_guard<std::mutex> lock(mu_);
  s_.portal = std::move(portal);
  s_.videoW = videoW;
  s_.videoH = videoH;
  s_.streamW = streamW;
  s_.streamH = streamH;
  ++s_.generation;
}

InputLink::Snapshot InputLink::Get() {
  std::lock_guard<std::mutex> lock(mu_);
  return s_;
}

InputConnector PortalInputConnector(std::function<void(std::string)> toClient) {
  return [toClient](const InputLink::Snapshot& s) {
    InputParts p;
    if (!s.portal || s.portal->streams().empty()) return p;
    p.portal = true;
    p.devices = s.portal->devices();
    if (s.portal->clipboard()) p.clipboard = PortalClipboard::Start(s.portal->connection(), s.portal->handle(), toClient);
    if ((p.devices & (kPortalKeyboard | kPortalPointer)) == 0) return p;
    const PortalStream& st = s.portal->streams().front();
    const char* env = std::getenv("SHS_INPUT");
    const bool eis = !(env && std::strcmp(env, "portal") == 0);
    std::string why;
    if (eis && s.portal->remoteDesktopVersion() >= 2) {
      const int fd = s.portal->ConnectToEIS(&why);
      if (fd >= 0) {
        EisTarget t{st.mappingId, st.x, st.y, st.width, st.height};
        p.backend = MakeEisBackend(fd, t, 1500, &why);
        // The portal takes no Notify* once it gave out EIS: no fallback now.
        return p;
      }
    }
    p.backend = MakePortalNotifyBackend(s.portal->connection(), s.portal->handle(), st.nodeId,
                                        st.width > 0 ? st.width : s.streamW, st.height > 0 ? st.height : s.streamH,
                                        XkbKeymap::FromNames(""));
    return p;
  };
}

LinuxInput::LinuxInput(std::shared_ptr<InputLink> link, InputConnector connect, std::function<void(bool)> blocked)
    : link_(std::move(link)), connect_(std::move(connect)), blocked_(std::move(blocked)) {
  thread_ = std::thread([this] { Loop(); });
}

LinuxInput::~LinuxInput() {
  {
    std::lock_guard<std::mutex> lock(mu_);
    stop_ = true;
  }
  cv_.notify_all();
  if (thread_.joinable()) thread_.join();
}

void LinuxInput::Push(Op op) {
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (stop_) return;
    queue_.push_back(std::move(op));
  }
  cv_.notify_all();
}

void LinuxInput::Pointer(int x, int y, uint8_t buttons) { Push(PointerOp{x, y, buttons}); }
void LinuxInput::Scroll(int x, int y, int dx, int dy) { Push(ScrollOp{x, y, dx, dy}); }
void LinuxInput::Key(uint32_t keysym, bool down) { Push(KeyOp{keysym, down}); }
void LinuxInput::Text(const std::string& utf8) { Push(TextOp{utf8}); }
void LinuxInput::Clipboard(const std::string& utf8) { Push(ClipOp{utf8}); }
void LinuxInput::ReleaseAll() { Push(ReleaseOp{}); }

void LinuxInput::Drain() {
  std::unique_lock<std::mutex> lock(mu_);
  idle_.wait(lock, [&] { return stop_ || (queue_.empty() && !busy_); });
}

std::string LinuxInput::backendName() {
  std::lock_guard<std::mutex> lock(mu_);
  return backendName_;
}

void LinuxInput::Loop() {
  std::unique_lock<std::mutex> lock(mu_);
  for (;;) {
    cv_.wait_for(lock, std::chrono::milliseconds(kCheckMs), [&] { return stop_ || !queue_.empty(); });
    if (stop_) break;
    if (queue_.empty()) {
      busy_ = true;
      lock.unlock();
      Refresh();
      CheckBlocked();
      lock.lock();
      busy_ = false;
      idle_.notify_all();
      continue;
    }
    Op op = std::move(queue_.front());
    queue_.pop_front();
    busy_ = true;
    Run(op, lock);
    busy_ = false;
    if (queue_.empty()) idle_.notify_all();
  }
  queue_.clear();
  lock.unlock();
  Release();  // nothing stays pressed after the session
  parts_ = InputParts{};
  idle_.notify_all();
}

void LinuxInput::Refresh() {
  const InputLink::Snapshot s = link_->Get();
  if (s.generation == generation_) return;
  generation_ = s.generation;
  videoW_ = s.videoW;
  videoH_ = s.videoH;
  if (parts_.backend || parts_.clipboard || parts_.portal) {
    Release();
    parts_ = InputParts{};
  }
  parts_ = connect_ ? connect_(s) : InputParts{};
  tracking_ = parts_.portal;
  tracker_ = InputBlockedTracker{};
  std::lock_guard<std::mutex> lock(mu_);
  backendName_ = parts_.backend ? parts_.backend->name() : "";
}

void LinuxInput::CheckBlocked() {
  if (!tracking_) return;
  const EisState eis = parts_.backend ? parts_.backend->eis() : EisState::kNone;
  if (std::optional<bool> b = tracker_.Update(parts_.devices, eis)) {
    if (blocked_) blocked_(*b);
  }
}

void LinuxInput::Run(Op& op, std::unique_lock<std::mutex>& lock) {
  if (auto* t = std::get_if<TextOp>(&op)) {
    lock.unlock();
    Refresh();
    lock.lock();
    DoText(t->utf8, lock);  // gathers more text under the lock, types without it
    lock.lock();
    return;
  }
  lock.unlock();
  Refresh();
  std::visit(
      [&](auto& o) {
        using T = std::decay_t<decltype(o)>;
        if constexpr (std::is_same_v<T, PointerOp>) {
          if (!parts_.backend) return;
          Move(o.x, o.y);
          static constexpr std::pair<uint8_t, uint32_t> kButtons[] = {{1, kBtnLeft}, {2, kBtnMiddle}, {4, kBtnRight}};
          for (const auto& [bit, code] : kButtons) {
            if ((o.buttons & bit) != (buttons_ & bit)) parts_.backend->Button(code, (o.buttons & bit) != 0);
          }
          buttons_ = o.buttons & 7;
        } else if constexpr (std::is_same_v<T, ScrollOp>) {
          if (!parts_.backend) return;
          Move(o.x, o.y);
          parts_.backend->Scroll(o.dx, o.dy);
        } else if constexpr (std::is_same_v<T, KeyOp>) {
          DoKey(o.keysym, o.down);
        } else if constexpr (std::is_same_v<T, ClipOp>) {
          if (parts_.clipboard) parts_.clipboard->SetFromClient(o.utf8);
        } else if constexpr (std::is_same_v<T, ReleaseOp>) {
          Release();
        }
      },
      op);
  CheckBlocked();
  lock.lock();
}

void LinuxInput::Move(int x, int y) {
  if (videoW_ <= 0 || videoH_ <= 0) return;
  const double fx = std::clamp(static_cast<double>(x) / videoW_, 0.0, 1.0);
  const double fy = std::clamp(static_cast<double>(y) / videoH_, 0.0, 1.0);
  parts_.backend->MoveTo(fx, fy);
}

HeldKeys LinuxInput::Held() const {
  HeldKeys h;
  for (const auto& [sym, code] : keysDown_) {
    if (IsShiftKeysym(sym)) h.shift = true;
    if (IsOtherModifier(sym)) h.other = true;
  }
  for (uint32_t sym : keysymsDown_) {
    if (IsShiftKeysym(sym)) h.shift = true;
    if (IsOtherModifier(sym)) h.other = true;
  }
  h.capsLock = parts_.backend && parts_.backend->capsLock();
  return h;
}

std::vector<uint32_t> LinuxInput::HeldShift() const {
  std::vector<uint32_t> out;
  for (const auto& [sym, code] : keysDown_) {
    if (IsShiftKeysym(sym)) out.push_back(code);
  }
  return out;
}

void LinuxInput::DoKey(uint32_t keysym, bool down) {
  InputBackend* b = parts_.backend.get();
  if (!b) return;
  if (!down) {
    if (auto it = keysDown_.find(keysym); it != keysDown_.end()) {
      b->Key(it->second, false);
      keysDown_.erase(it);
    } else if (keysymsDown_.erase(keysym)) {
      b->Keysym(keysym, false);
    }
    return;
  }
  std::optional<KeyStroke> k;
  if (const XkbKeymap* km = b->keymap()) k = km->Lookup(keysym, b->group());
  if (k) {
    b->Key(k->evdev, true);
    keysDown_[keysym] = k->evdev;
  } else if (b->keysyms()) {
    b->Keysym(keysym, true);
    keysymsDown_.insert(keysym);
  }
}

void LinuxInput::DoText(const std::string& first, std::unique_lock<std::mutex>& lock) {
  InputBackend* b = parts_.backend.get();
  const XkbKeymap* km = b ? b->keymap() : nullptr;
  const uint32_t group = b ? b->group() : 0;
  const CharLookup lookup = km ? CharLookup([km, group](uint32_t cp) { return km->LookupChar(cp, group); })
                               : CharLookup();
  const HeldKeys held = Held();
  const TextRoute r = RouteCharacter(first, lookup, held);
  if (r.kind == TextRoute::kNothing) {
    lock.unlock();
    return;
  }
  if (r.kind == TextRoute::kKey) {
    lock.unlock();
    if (!b) {
      ++dropped_;
      return;
    }
    for (const KeyEvent& e : TypedKeyEvents(r.key, HeldShift())) b->Key(e.evdev, e.down);
    return;
  }
  // Characters the keymap cannot type, with the ones right behind them.
  std::string run = r.utf8;
  size_t count = 1;
  const auto gatherUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(kGatherTextMs);
  for (;;) {
    if (queue_.empty()) {
      if (stop_ || !cv_.wait_until(lock, gatherUntil, [&] { return stop_ || !queue_.empty(); })) break;
      if (stop_) break;
    }
    auto* next = std::get_if<TextOp>(&queue_.front());
    if (!next) break;
    const TextRoute nr = RouteCharacter(next->utf8, lookup, held);
    if (nr.kind != TextRoute::kUnicode) break;
    run += nr.utf8;
    ++count;
    queue_.pop_front();
  }
  lock.unlock();
  switch (ChooseUnicodeTier(parts_.clipboard != nullptr && b != nullptr, b && b->keysyms(), held.other)) {
    case UnicodeTier::kPaste: {
      const uint64_t before = parts_.clipboard->BeginPaste(run);
      std::this_thread::sleep_for(std::chrono::milliseconds(kPasteSettleMs));
      const std::optional<KeyStroke> v = km ? km->Lookup(kKeysymV, group) : std::nullopt;
      for (const KeyEvent& e : PasteKeyEvents(v, HeldShift())) b->Key(e.evdev, e.down);
      parts_.clipboard->WaitServed(before, kPasteWaitMs);
      parts_.clipboard->EndPaste();
      break;
    }
    case UnicodeTier::kKeysym:
      for (uint32_t sym : RunKeysyms(run)) {
        b->Keysym(sym, true);
        b->Keysym(sym, false);
      }
      break;
    case UnicodeTier::kDrop:
      dropped_ += count;
      break;
  }
}

void LinuxInput::Release() {
  InputBackend* b = parts_.backend.get();
  if (b) {
    for (const auto& [sym, code] : keysDown_) b->Key(code, false);
    for (uint32_t sym : keysymsDown_) b->Keysym(sym, false);
    static constexpr std::pair<uint8_t, uint32_t> kButtons[] = {{1, kBtnLeft}, {2, kBtnMiddle}, {4, kBtnRight}};
    for (const auto& [bit, code] : kButtons) {
      if (buttons_ & bit) b->Button(code, false);
    }
  }
  keysDown_.clear();
  keysymsDown_.clear();
  buttons_ = 0;
}

}  // namespace shs
