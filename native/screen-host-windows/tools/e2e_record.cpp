#include "e2e_record.h"

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <system_error>

namespace shs::e2e {

std::string JsonString(std::string_view s) {
  std::string out = "\"";
  for (unsigned char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char b[8];
          std::snprintf(b, sizeof b, "\\u%04x", c);
          out += b;
        } else {
          out += static_cast<char>(c);  // UTF-8 as is
        }
    }
  }
  return out + "\"";
}

namespace {

// A UTF-8 string as a path (std::filesystem::u8path is deprecated in C++20).
std::filesystem::path Utf8Path(const std::string& s) {
  return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

std::string Num(double v) {
  char b[32];
  if (std::fabs(v - std::round(v)) < 1e-9) std::snprintf(b, sizeof b, "%.0f", v);
  else std::snprintf(b, sizeof b, "%.2f", v);
  return b;
}

std::string Pt(Point p) { return "[" + Num(p.x) + "," + Num(p.y) + "]"; }

std::string Join(const std::vector<std::string>& v) {
  std::string out = "[";
  for (size_t i = 0; i < v.size(); ++i) out += (i ? "," : "") + v[i];
  return out + "]";
}

std::vector<std::string> Quoted(const std::vector<std::string>& v) {
  std::vector<std::string> out;
  for (const std::string& s : v) out.push_back(JsonString(s));
  return out;
}

}  // namespace

void PointerTracker::Press(int button, Point p) {
  down_ = true;
  button_ = button;
  from_ = p;
  steps_ = 0;
}

void PointerTracker::Motion(Point) {
  if (down_) ++steps_;
}

PointerResult PointerTracker::Release(int button, Point p) {
  PointerResult r;
  if (!down_ || button != button_) return r;
  down_ = false;
  r.button = button;
  r.from = from_;
  r.to = p;
  r.steps = steps_;
  const double d = std::hypot(p.x - from_.x, p.y - from_.y);
  r.kind = d < kDragPixels ? PointerResult::kClick : PointerResult::kDrag;
  return r;
}

Recorder::Recorder(std::string workDir) : dir_(std::move(workDir)) {
  std::error_code ec;
  std::filesystem::create_directories(Utf8Path(dir_), ec);
  ok_ = std::filesystem::is_directory(Utf8Path(dir_), ec);
  if (!ok_) return;
  std::filesystem::remove(Utf8Path(dir_ + "/ready.json"), ec);
  std::filesystem::remove(Utf8Path(dir_ + "/lost"), ec);
  std::ofstream(Utf8Path(dir_ + "/events.jsonl"), std::ios::trunc);
  ok_ = WriteAtomic("typed.txt", "");
  WriteStatus();
}

bool Recorder::WriteAtomic(const std::string& name, const std::string& body) {
  namespace fs = std::filesystem;
  const fs::path tmp = Utf8Path(dir_ + "/." + name + ".tmp");
  {
    std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(body.data(), static_cast<std::streamsize>(body.size()));
    if (!f) return false;
  }
  std::error_code ec;
  fs::rename(tmp, Utf8Path(dir_ + "/" + name), ec);  // replaces an existing file
  return !ec;
}

void Recorder::Append(const std::string& line) {
  std::ofstream f(Utf8Path(dir_ + "/events.jsonl"), std::ios::app | std::ios::binary);
  f << line << "\n";
}

void Recorder::Ready(const ReadyInfo& i) {
  std::string sw = "[";
  for (size_t k = 0; k < i.swatches.size(); ++k) {
    const Swatch& s = i.swatches[k];
    sw += std::string(k ? "," : "") + "{\"rgb\":" + JsonString(s.rgb) + ",\"rect\":[" + std::to_string(s.x) + "," +
          std::to_string(s.y) + "," + std::to_string(s.w) + "," + std::to_string(s.h) + "]}";
  }
  sw += "]";
  const std::string body =
      "{\"v\":1,\"pid\":" + std::to_string(i.pid) + ",\"mode\":" + JsonString(i.mode) +
      ",\"displayW\":" + std::to_string(i.displayW) + ",\"displayH\":" + std::to_string(i.displayH) +
      ",\"scale\":" + Num(i.scale) + ",\"windowRect\":[" + std::to_string(i.windowX) + "," + std::to_string(i.windowY) +
      "," + std::to_string(i.windowW) + "," + std::to_string(i.windowH) + "],\"targets\":{\"tl\":" + Pt(i.tl) +
      ",\"tr\":" + Pt(i.tr) + ",\"bl\":" + Pt(i.bl) + ",\"br\":" + Pt(i.br) + ",\"center\":" + Pt(i.center) +
      "},\"dragFrom\":" + Pt(i.dragFrom) + ",\"dragTo\":" + Pt(i.dragTo) + ",\"textBox\":" + Pt(i.textBox) +
      ",\"swatches\":" + sw + "}\n";
  WriteAtomic("ready.json", body);
  ready_ = true;
  WriteStatus();
}

void Recorder::Lost() {
  if (lost_) return;
  lost_ = true;
  WriteAtomic("lost", "");
  WriteStatus();
}

void Recorder::Frame() {
  ++frames_;
  // The frame count in status.json about once a second at 60 Hz.
  if (lastStatusFrame_ < 0 || frames_ - static_cast<uint64_t>(lastStatusFrame_) >= 60) WriteStatus();
}

void Recorder::Click(int64_t t, int button, Point p) {
  const std::string c = "{\"btn\":" + std::to_string(button) + ",\"x\":" + Num(p.x) + ",\"y\":" + Num(p.y) + "}";
  clicks_.push_back(c);
  Append("{\"tUs\":" + std::to_string(t) + ",\"kind\":\"click\",\"btn\":" + std::to_string(button) +
         ",\"x\":" + Num(p.x) + ",\"y\":" + Num(p.y) + "}");
  WriteStatus();
}

void Recorder::DragEnd(int64_t t, int button, Point from, Point to, int steps) {
  drags_.push_back("{\"btn\":" + std::to_string(button) + ",\"from\":" + Pt(from) + ",\"to\":" + Pt(to) +
                   ",\"steps\":" + std::to_string(steps) + "}");
  Append("{\"tUs\":" + std::to_string(t) + ",\"kind\":\"dragEnd\",\"btn\":" + std::to_string(button) +
         ",\"from\":" + Pt(from) + ",\"to\":" + Pt(to) + ",\"steps\":" + std::to_string(steps) + "}");
  WriteStatus();
}

void Recorder::Scroll(int64_t t, int dx, int dy) {
  ++scrolls_;
  scrollDx_ += dx;
  scrollDy_ += dy;
  Append("{\"tUs\":" + std::to_string(t) + ",\"kind\":\"scroll\",\"dx\":" + std::to_string(dx) +
         ",\"dy\":" + std::to_string(dy) + "}");
  WriteStatus();
}

void Recorder::Key(int64_t t, const std::string& sym, const std::vector<std::string>& held) {
  keys_.push_back(JsonString(sym));
  held_ = held;
  Append("{\"tUs\":" + std::to_string(t) + ",\"kind\":\"key\",\"sym\":" + JsonString(sym) +
         ",\"stuckMods\":" + Join(Quoted(held)) + "}");
  WriteStatus();
}

void Recorder::Typed(int64_t t, const std::string& text) {
  typed_ = text;
  WriteAtomic("typed.txt", text);
  Append("{\"tUs\":" + std::to_string(t) + ",\"kind\":\"text\",\"text\":" + JsonString(text) + "}");
  WriteStatus();
}

void Recorder::Clipboard(int64_t t, const std::string& text) {
  clipboard_ = text;
  Append("{\"tUs\":" + std::to_string(t) + ",\"kind\":\"clipboard\",\"text\":" + JsonString(text) + "}");
  WriteStatus();
}

std::string Recorder::StatusJson() const {
  return "{\"v\":1,\"ready\":" + std::string(ready_ ? "true" : "false") + ",\"lost\":" + (lost_ ? "true" : "false") +
         ",\"frames\":" + std::to_string(frames_) + ",\"clicks\":" + Join(clicks_) + ",\"drags\":" + Join(drags_) +
         ",\"scroll\":{\"events\":" + std::to_string(scrolls_) + ",\"dx\":" + std::to_string(scrollDx_) +
         ",\"dy\":" + std::to_string(scrollDy_) + "},\"keys\":" + Join(keys_) + ",\"typed\":" + JsonString(typed_) +
         ",\"clipboard\":" + JsonString(clipboard_) + ",\"heldModifiers\":" + Join(Quoted(held_)) + "}\n";
}

void Recorder::WriteStatus() {
  if (!ok_) return;
  lastStatusFrame_ = static_cast<int64_t>(frames_);
  WriteAtomic("status.json", StatusJson());
}

}  // namespace shs::e2e
