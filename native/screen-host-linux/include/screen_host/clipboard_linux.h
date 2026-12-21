// The host's clipboard through org.freedesktop.portal.Clipboard (XDG desktop
// portal documentation: RequestClipboard before Start, then SetSelection +
// SelectionTransfer -> SelectionWrite / SelectionWriteDone to offer text,
// SelectionOwnerChanged -> SelectionRead to read another app's text).
//
// A client's Clipboard 0x13 becomes the host's clipboard; text another app
// copies goes to the client as Clipboard 0x84. An echo guard keeps text this
// host put there (a client's text, a paste, a restore) from going back: an
// app that takes the selection over with the same text (a clipboard manager
// such as Klipper) is not news. A paste (text_linux.h, tier 2) puts the run
// on the clipboard, waits for the app to fetch it, and restores what was
// there 150 ms later.
#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

typedef struct _GDBusConnection GDBusConnection;

namespace shs {

// What this host offers, best first.
const std::vector<std::string>& TextMimeTypes();
// The text type to read from what another app offers; empty when none.
std::string PickTextMime(const std::vector<std::string>& offered);

// A selection's bytes from a portal fd: up to max bytes (more: nullopt),
// within timeoutMs. The fd is not closed.
std::optional<std::string> ReadSelectionFd(int fd, size_t max, int timeoutMs);
bool WriteSelectionFd(int fd, const std::string& data, int timeoutMs);

class ClipboardGuard {
 public:
  static constexpr int64_t kOursMicros = 10'000'000;
  // Text this host put on the clipboard.
  void NoteOurs(const std::string& text, int64_t nowMicros);
  // Text another app put there: whether the client should get it.
  bool ShouldForward(const std::string& text, int64_t nowMicros);

 private:
  std::deque<std::pair<uint32_t, int64_t>> ours_;
  uint32_t last_ = 0;  // the text the client has (sent to it, or from it)
  bool haveLast_ = false;
};

// The clipboard logic apart from D-Bus (the portal wrapper and tests drive
// it). own: take the selection (SetSelection with TextMimeTypes()); the
// text to hand out is Offer(). toClient: Clipboard 0x84.
class ClipboardCore {
 public:
  static constexpr int64_t kRestoreMicros = 150'000;
  ClipboardCore(std::function<void()> own, std::function<void(std::string)> toClient);

  void SetFromClient(const std::string& text, int64_t nowMicros);
  // A paste: the run goes on the clipboard; what was there (when known) is
  // kept for the restore, also across pastes in a row.
  void BeginPaste(const std::string& run, int64_t nowMicros);
  // Ctrl+V went out (and the app fetched the run): restore kRestoreMicros later.
  void EndPaste(int64_t nowMicros);
  // Restores when due.
  void Poll(int64_t nowMicros);
  // Another app owns the selection now, with this text.
  void ReadFromOther(const std::string& text, int64_t nowMicros);

  std::string Offer();      // SelectionTransfer: what to write
  void Served();            // one transfer written
  uint64_t served();
  std::optional<std::string> known();  // the clipboard's text as far as this host knows

 private:
  std::function<void()> own_;
  std::function<void(std::string)> toClient_;
  std::mutex mu_;
  ClipboardGuard guard_;
  std::string offer_;
  std::optional<std::string> known_;
  bool pasting_ = false;           // a paste's run is on the clipboard
  std::optional<std::string> saved_;
  int64_t restoreAt_ = -1;
  uint64_t served_ = 0;
};

// What the input injector needs for tier 2 (and Clipboard 0x13).
class PasteClipboard {
 public:
  virtual ~PasteClipboard() = default;
  virtual void SetFromClient(const std::string& text) = 0;
  // Puts the run on the clipboard; the transfers served so far.
  virtual uint64_t BeginPaste(const std::string& run) = 0;
  // Waits until a transfer after `before` was served (the app fetched it).
  virtual bool WaitServed(uint64_t before, int timeoutMs) = 0;
  virtual void EndPaste() = 0;
};

// The portal's clipboard for one RemoteDesktop session (clipboard enabled
// at Start); its own thread runs the portal's signals.
class PortalClipboard : public PasteClipboard {
 public:
  static std::unique_ptr<PortalClipboard> Start(GDBusConnection* bus, const std::string& session,
                                                std::function<void(std::string)> toClient);
  ~PortalClipboard() override;
  void SetFromClient(const std::string& text) override;
  uint64_t BeginPaste(const std::string& run) override;
  bool WaitServed(uint64_t before, int timeoutMs) override;
  void EndPaste() override;

  struct Impl;

 private:
  PortalClipboard() = default;
  std::unique_ptr<Impl> impl_;
};

}  // namespace shs
