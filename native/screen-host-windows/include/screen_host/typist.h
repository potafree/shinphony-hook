// Types committed text one key event at a time, each once the app in front
// has read the one before.
//
// Why: an app that reads its keyboard input late (Windows 11 Notepad's
// RichEditD2DPT, Terminal) resolves every VK_PACKET it has not read yet to
// the newest packet injected, not the one the event carried. A fixed gap
// between characters does not keep it in step: at 8 ms per character
// " tierb ok" arrived as " bbbbb kk". So a Unicode unit goes down, the
// typist waits until the foreground thread has read it (the packet key is
// down in its key state), sends the up and waits until that is read too.
//
// Platform-free: the Windows injector supplies the ports (SendInput and
// GetKeyState(VK_PACKET) on the foreground thread); tests supply a model.
#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string_view>

namespace shs {

class Typist {
 public:
  struct Ports {
    // One Unicode key event for a UTF-16 unit.
    std::function<void(char16_t unit, bool down)> unicode;
    // Return, down and up (a scan code, not a packet).
    std::function<void()> returnKey;
    // Whether the foreground thread has the packet key down as of the last
    // key event it read; nullopt when that cannot be known (no foreground
    // window, a window of a higher integrity level).
    std::function<std::optional<bool>()> packetDown;
    // Microseconds, monotonic.
    std::function<int64_t()> now;
  };

  // How long one key event may wait for the app to read it.
  static constexpr int64_t kReadTimeoutMicros = 100'000;
  // After this many timeouts in a row the typist stops waiting for the rest
  // of its life (one session): the probe does not work here, and each key
  // would cost two timeouts. It then types as before, at the session's gap.
  static constexpr int kMaxTimeouts = 3;

  explicit Typist(Ports ports);

  // Queues UTF-8 text (line breaks as Return) and types what it can now.
  void Type(std::string_view utf8);
  // Types on; true once every queued key event was sent and read (or the
  // wait for it gave up).
  bool Done();
  // Sends the up still owed for a unit that is down and drops the rest.
  void Release();

  int timeouts() const { return timeouts_; }

 private:
  enum class Phase { kIdle, kDown, kUp };
  struct Step {
    bool isReturn = false;
    char16_t unit = 0;
  };
  bool Waiting() const { return timeouts_ < kMaxTimeouts; }

  Ports ports_;
  std::deque<Step> steps_;
  Phase phase_ = Phase::kIdle;
  char16_t unit_ = 0;
  int64_t deadline_ = 0;
  int timeouts_ = 0;
};

}  // namespace shs
