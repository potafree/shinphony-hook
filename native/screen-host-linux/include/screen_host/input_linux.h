// Engine C input on Linux (docs/screen-protocol.md Pointer 0x10, Scroll
// 0x11, Key 0x12, Clipboard 0x13, Text 0x14) through the portal's
// RemoteDesktop session.
//
// Primary path: ConnectToEIS (RemoteDesktop v2) and libei (MIT, sender
// context): absolute pointer on the device region mapped to the screen cast
// stream, buttons, discrete scroll, evdev key codes, with the keyboard's
// own XKB keymap. Fallback when ConnectToEIS or libei is not there: the
// portal's NotifyPointerMotionAbsolute / NotifyPointerButton /
// NotifyPointerAxisDiscrete / NotifyKeyboardKeycode / NotifyKeyboardKeysym
// (a keymap from layout names). xdg-desktop-portal refuses Notify* on a
// session once it handed out an EIS connection, so the fallback is chosen
// once, when the session's input starts.
//
// Key 0x12 carries X11 keysyms: the keymap's key for it, else (D-Bus) the
// keysym itself. Text 0x14 follows text_linux.h's tiers. Everything runs on
// one input thread, in order; a paste waits for the app to fetch the text.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include "screen_host/clipboard_linux.h"
#include "screen_host/desktop_state_linux.h"
#include "screen_host/keymap_linux.h"
#include "screen_host/session.h"
#include "screen_host/text_linux.h"

typedef struct _GDBusConnection GDBusConnection;

namespace shs {

class PortalSession;

// Where injected input goes: one RemoteDesktop session's devices.
class InputBackend {
 public:
  virtual ~InputBackend() = default;
  virtual const char* name() const = 0;
  // fx, fy: where on the captured stream, 0..1 of its width and height.
  virtual void MoveTo(double fx, double fy) = 0;
  virtual void Button(uint32_t evdevButton, bool down) = 0;
  // Wheel steps, engine C's directions (dy > 0 scrolls down, dx > 0 right).
  virtual void Scroll(int dx, int dy) = 0;
  virtual void Key(uint32_t evdev, bool down) = 0;
  // Keysym events (D-Bus only); false when there are none.
  virtual bool Keysym(uint32_t keysym, bool down) {
    (void)keysym;
    (void)down;
    return false;
  }
  virtual bool keysyms() const { return false; }
  // The keymap key codes are looked up in; may be null.
  virtual const XkbKeymap* keymap() const = 0;
  virtual uint32_t group() const { return 0; }
  virtual bool capsLock() const { return false; }
  virtual EisState eis() const { return EisState::kNone; }
};

// What a session's pipeline publishes for its input: the portal session of
// the running screen cast (none for synthetic frames), the video size the
// client's coordinates use, and the stream.
class InputLink {
 public:
  struct Snapshot {
    std::shared_ptr<PortalSession> portal;
    int videoW = 0, videoH = 0;    // the client's pointer coordinates
    int streamW = 0, streamH = 0;  // the PipeWire stream's pixels
    uint64_t generation = 0;
  };
  void Publish(std::shared_ptr<PortalSession> portal, int videoW, int videoH, int streamW, int streamH);
  Snapshot Get();

 private:
  std::mutex mu_;
  Snapshot s_;
};

// The backend, clipboard and granted devices for a snapshot.
struct InputParts {
  std::unique_ptr<InputBackend> backend;
  std::unique_ptr<PasteClipboard> clipboard;
  uint32_t devices = 0;  // the portal's grant (kPortalKeyboard | kPortalPointer ...)
  bool portal = false;   // a portal session: InputBlocked is reported for it
};
using InputConnector = std::function<InputParts(const InputLink::Snapshot&)>;

// The portal's: ConnectToEIS and libei (unless SHS_INPUT=portal), else
// Notify*; the portal's clipboard when Start enabled it. toClient: text
// another app copied (Clipboard 0x84).
InputConnector PortalInputConnector(std::function<void(std::string)> toClient);

class LinuxInput : public InputSink {
 public:
  static constexpr int kPasteWaitMs = 500;     // for the app to fetch a pasted run
  static constexpr int kGatherTextMs = 24;     // more characters for one paste
  static constexpr int kCheckMs = 250;         // InputBlocked
  // blocked: InputBlocked changes.
  LinuxInput(std::shared_ptr<InputLink> link, InputConnector connect, std::function<void(bool)> blocked = nullptr);
  ~LinuxInput() override;

  void Pointer(int x, int y, uint8_t buttons) override;
  void Scroll(int x, int y, int dx, int dy) override;
  void Key(uint32_t keysym, bool down) override;
  void Text(const std::string& utf8) override;
  void Clipboard(const std::string& utf8) override;
  void ReleaseAll() override;

  // Waits until everything queued so far was injected (tests).
  void Drain();
  // Characters dropped (no tier could type them).
  uint64_t dropped() const { return dropped_; }
  // The backend in use ("libei", "portal"), empty when none.
  std::string backendName();

 private:
  struct PointerOp { int x, y; uint8_t buttons; };
  struct ScrollOp { int x, y, dx, dy; };
  struct KeyOp { uint32_t keysym; bool down; };
  struct TextOp { std::string utf8; };
  struct ClipOp { std::string utf8; };
  struct ReleaseOp {};
  using Op = std::variant<PointerOp, ScrollOp, KeyOp, TextOp, ClipOp, ReleaseOp>;

  void Push(Op op);
  void Loop();
  void Refresh();  // a new snapshot: new parts
  void Run(Op& op, std::unique_lock<std::mutex>& lock);
  void Move(int x, int y);
  void DoKey(uint32_t keysym, bool down);
  void DoText(const std::string& first, std::unique_lock<std::mutex>& lock);
  void TypeRun(const std::string& run);
  void Release();
  void CheckBlocked();
  HeldKeys Held() const;
  std::vector<uint32_t> HeldShift() const;

  std::shared_ptr<InputLink> link_;
  InputConnector connect_;
  std::function<void(bool)> blocked_;

  std::mutex mu_;
  std::condition_variable cv_, idle_;
  std::deque<Op> queue_;
  bool busy_ = false, stop_ = false;
  std::thread thread_;

  // Input thread only.
  uint64_t generation_ = 0;
  InputParts parts_;
  int videoW_ = 0, videoH_ = 0;
  uint8_t buttons_ = 0;
  std::map<uint32_t, uint32_t> keysDown_;  // keysym -> evdev
  std::set<uint32_t> keysymsDown_;
  InputBlockedTracker tracker_;
  bool tracking_ = false;
  std::atomic<uint64_t> dropped_{0};
  std::string backendName_;  // under mu_
};

// The D-Bus fallback on a RemoteDesktop session (bus and session handle).
std::unique_ptr<InputBackend> MakePortalNotifyBackend(GDBusConnection* bus, const std::string& session,
                                                      uint32_t streamNode, int streamW, int streamH,
                                                      std::unique_ptr<XkbKeymap> keymap);

// libei on an fd from ConnectToEIS (taken over). Waits up to waitMs for the
// first devices; nullptr when libei cannot set up the connection. mappingId
// (the stream's mapping_id) picks the region; else the region at the
// stream's logical position, else the first.
struct EisTarget {
  std::string mappingId;
  int x = 0, y = 0, width = 0, height = 0;  // the stream's logical rectangle
};
std::unique_ptr<InputBackend> MakeEisBackend(int fd, const EisTarget& target, int waitMs, std::string* error);

}  // namespace shs
