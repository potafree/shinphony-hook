#include "e2e_record.h"

namespace shs::e2e {

std::string JsonString(std::string_view) { return {}; }
void PointerTracker::Press(int, Point) {}
void PointerTracker::Motion(Point) {}
PointerResult PointerTracker::Release(int, Point) { return {}; }
Recorder::Recorder(std::string workDir) : dir_(std::move(workDir)) {}
bool Recorder::WriteAtomic(const std::string&, const std::string&) { return false; }
void Recorder::Append(const std::string&) {}
void Recorder::Ready(const ReadyInfo&) {}
void Recorder::Lost() {}
void Recorder::Frame() {}
void Recorder::Click(int64_t, int, Point) {}
void Recorder::DragEnd(int64_t, int, Point, Point, int) {}
void Recorder::Scroll(int64_t, int, int) {}
void Recorder::Key(int64_t, const std::string&, const std::vector<std::string>&) {}
void Recorder::Typed(int64_t, const std::string&) {}
void Recorder::Clipboard(int64_t, const std::string&) {}
std::string Recorder::StatusJson() const { return {}; }
void Recorder::WriteStatus() {}

}  // namespace shs::e2e
