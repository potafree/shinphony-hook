// SendInput for engine C input messages. Events go to a sink (SendInput by
// default) so tests can check them without touching the desktop.
#pragma once

#include <windows.h>

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "screen_host/input_map.h"
#include "screen_host/typist.h"

namespace shs {

class InputInjector {
 public:
  // Returns how many events were inserted (SendInput's contract).
  using Sink = std::function<UINT(std::vector<INPUT>&)>;
  // Whether the app in front has read a packet key down (Typist::Ports).
  using Probe = std::function<std::optional<bool>()>;

  InputInjector();
  // Without a probe, text is typed without waiting for the app.
  explicit InputInjector(Sink sink, Probe probe = {});

  // The captured display and the video size the client's coordinates use.
  void SetGeometry(const DisplayGeometry& display, int videoW, int videoH);

  void Pointer(int x, int y, uint8_t buttons);
  void Scroll(int x, int y, int dx, int dy);
  void Key(uint32_t keysym, bool down);
  // Types text one key event at a time (Typist); TextDone types on and is
  // true once the app read it all.
  void Text(const std::string& utf8);
  bool TextDone();
  // Releases buttons and keys still held (session end).
  void ReleaseAll();

  // False after the system refused events (secure desktop, a higher-integrity
  // window in front); true again after the next accepted event.
  bool lastAccepted() const { return lastAccepted_; }

 private:
  void Move(int x, int y, std::vector<INPUT>& out);
  void Send(std::vector<INPUT>& events);
  static INPUT ScanInput(uint16_t scan, bool extended, bool down);

  Sink sink_;
  Probe probe_;
  Typist typist_;
  DisplayGeometry display_{};
  int videoW_ = 0, videoH_ = 0;
  uint8_t buttons_ = 0;
  std::vector<std::pair<uint16_t, bool>> heldKeys_;  // scan, extended
  bool lastAccepted_ = true;
};

// Whether Windows drops this process's injected input now (UIPI): the
// foreground window belongs to a process at a higher integrity level, such
// as an administrator's.
bool ForegroundBlocksInjection();

// Whether the foreground window's thread has VK_PACKET down as of the last
// key event it read (GetKeyState through AttachThreadInput); nullopt when
// there is no foreground window or Windows refuses the attach (another
// desktop, a higher integrity level).
std::optional<bool> ForegroundPacketDown();

// Sets the clipboard to UTF-8 text as CF_UNICODETEXT.
bool SetClipboardText(const std::string& utf8);

}  // namespace shs
