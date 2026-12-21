// What the end-to-end target window (e2e_target.cpp) records for automated
// checks: the files in its work folder. Portable C++20 (std::filesystem), so
// it builds and is tested on any platform; the Win32 window is only in
// e2e_target.cpp. The files and their fields are the same as the Linux and
// macOS targets write:
//
//   ready.json    written once the window is shown, focused and painting:
//                 {"v":1,"pid":..,"displayW":..,"displayH":..,"scale":..,
//                  "windowRect":[x,y,w,h],"targets":{"tl":[x,y],...},
//                  "dragFrom":[x,y],"dragTo":[x,y],"textBox":[x,y],
//                  "swatches":[{"rgb":"#ff0000","rect":[x,y,w,h]},...]}
//   lost          created when the window loses the focus (the harness stops
//                 injecting then)
//   events.jsonl  one JSON object per line: click, dragEnd, scroll, key,
//                 text, clipboard (each with tUs, monotonic microseconds)
//   typed.txt     the text field's contents (rewritten atomically)
//   status.json   everything so far in one object (rewritten atomically):
//                 frames painted, clicks, drags, scrolls, keys, the text,
//                 the clipboard, modifiers still held
//
// Coordinates are the window's client pixels. The Windows target is per-monitor
// DPI aware, so they are physical pixels (what the host captures and injects),
// and "scale" only tells the display's DPI / 96.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace shs::e2e {

std::string JsonString(std::string_view utf8);  // quoted and escaped

struct Point {
  double x = 0, y = 0;
};

struct PointerResult {
  enum Kind { kNone, kClick, kDrag };
  Kind kind = kNone;
  int button = 0;
  Point from, to;
  int steps = 0;  // motion events between press and release
};

// A press and its release are a click when the pointer moved less than
// kDragPixels, else a drag.
class PointerTracker {
 public:
  static constexpr double kDragPixels = 8;
  void Press(int button, Point p);
  void Motion(Point p);
  PointerResult Release(int button, Point p);

 private:
  bool down_ = false;
  int button_ = 0;
  Point from_;
  int steps_ = 0;
};

struct Swatch {
  std::string rgb;  // "#rrggbb"
  int x = 0, y = 0, w = 0, h = 0;
};

struct ReadyInfo {
  int64_t pid = 0;
  int displayW = 0, displayH = 0;
  double scale = 1;
  int windowX = 0, windowY = 0, windowW = 0, windowH = 0;
  Point tl, tr, bl, br, center, dragFrom, dragTo, textBox;
  std::vector<Swatch> swatches;
  std::string mode;
};

class Recorder {
 public:
  // false from ok() when the folder cannot be written.
  explicit Recorder(std::string workDir);
  bool ok() const { return ok_; }

  void Ready(const ReadyInfo& info);
  void Lost();
  void Frame();
  void Click(int64_t tUs, int button, Point p);
  void DragEnd(int64_t tUs, int button, Point from, Point to, int steps);
  void Scroll(int64_t tUs, int dx, int dy);
  // sym: "Control+c" style; held: modifier keys still down after it.
  void Key(int64_t tUs, const std::string& sym, const std::vector<std::string>& held);
  void Typed(int64_t tUs, const std::string& text);
  void Clipboard(int64_t tUs, const std::string& text);

  std::string StatusJson() const;
  uint64_t frames() const { return frames_; }

 private:
  void Append(const std::string& line);
  void WriteStatus();
  bool WriteAtomic(const std::string& name, const std::string& body);

  std::string dir_;
  bool ok_ = false;
  bool ready_ = false, lost_ = false;
  uint64_t frames_ = 0;
  std::vector<std::string> clicks_, drags_, keys_;
  int scrolls_ = 0, scrollDy_ = 0, scrollDx_ = 0;
  std::string typed_, clipboard_;
  std::vector<std::string> held_;
  int64_t lastStatusFrame_ = -1;
};

}  // namespace shs::e2e
