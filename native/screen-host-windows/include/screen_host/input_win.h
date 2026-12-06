// SendInput for engine C input messages. Events go to a sink (SendInput by
// default) so tests can check them without touching the desktop.
#pragma once

#include <windows.h>

#include <functional>
#include <string>
#include <vector>

#include "screen_host/input_map.h"

namespace shs {

class InputInjector {
 public:
  // Returns how many events were inserted (SendInput's contract).
  using Sink = std::function<UINT(std::vector<INPUT>&)>;
  // The keyboard text is typed with, read once per Text (CharacterKeys).
  struct TextKeyboard {
    LayoutLookup layout;  // empty: everything as Unicode
    bool capsLock = false;
  };
  using KeyboardSource = std::function<TextKeyboard()>;

  InputInjector();
  // Without a keyboard source, text goes as Unicode.
  explicit InputInjector(Sink sink, KeyboardSource keyboard = {});

  // The captured display and the video size the client's coordinates use.
  void SetGeometry(const DisplayGeometry& display, int videoW, int videoH);

  void Pointer(int x, int y, uint8_t buttons);
  void Scroll(int x, int y, int dx, int dy);
  void Key(uint32_t keysym, bool down);
  void Text(const std::string& utf8);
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
  KeyboardSource keyboard_;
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

// The foreground window's keyboard layout (VkKeyScanExW / MapVirtualKeyExW)
// and Caps Lock. No layout when an IME there is open in its native mode (its
// keys would go into a composition) or cannot be asked.
InputInjector::TextKeyboard ForegroundKeyboard();

// Sets the clipboard to UTF-8 text as CF_UNICODETEXT.
bool SetClipboardText(const std::string& utf8);

}  // namespace shs
