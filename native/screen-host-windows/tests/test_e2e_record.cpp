// The end-to-end target's recorder (tools/e2e_record.h): what it writes to
// its work folder for the harness to check. Portable C++20 (std::filesystem),
// so it also runs where the Win32 target cannot.
#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>

#include "../tools/e2e_record.h"
#include "check.h"

using shs::e2e::Point;
using shs::e2e::PointerResult;
using shs::e2e::PointerTracker;
using shs::e2e::Recorder;
namespace fs = std::filesystem;

namespace {

class TempDir {
 public:
  TempDir() {
    static std::atomic<int> n{0};
    std::error_code ec;
    path_ = (fs::temp_directory_path(ec) / ("shs_e2e_rec_" + std::to_string(n++) + "_" +
                                           std::to_string(reinterpret_cast<uintptr_t>(this))))
                .string();
    fs::create_directories(path_, ec);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path_, ec);
  }
  const std::string& path() const { return path_; }

 private:
  std::string path_;
};

std::string ReadFile(const std::string& p) {
  std::ifstream f(p, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}

bool Exists(const std::string& p) {
  std::error_code ec;
  return fs::exists(p, ec);
}

size_t Count(const std::string& s, const std::string& what) {
  size_t n = 0;
  for (size_t at = s.find(what); at != std::string::npos; at = s.find(what, at + what.size())) ++n;
  return n;
}

}  // namespace

TEST(E2eJsonStringEscapes) {
  CHECK(shs::e2e::JsonString("a\"b\\c\n\x01") == "\"a\\\"b\\\\c\\n\\u0001\"");
  CHECK(shs::e2e::JsonString("é€😀") == "\"é€😀\"");
}

TEST(E2ePointerTellsClicksFromDrags) {
  PointerTracker p;
  p.Press(1, Point{100, 100});
  p.Motion(Point{103, 101});
  PointerResult r = p.Release(1, Point{104, 102});
  CHECK(r.kind == PointerResult::kClick);
  CHECK(r.button == 1 && r.from.x == 100 && r.to.x == 104);

  p.Press(1, Point{100, 100});
  for (int i = 1; i <= 10; ++i) p.Motion(Point{100.0 + i * 30, 100});
  r = p.Release(1, Point{400, 100});
  CHECK(r.kind == PointerResult::kDrag);
  CHECK(r.steps == 10 && r.from.x == 100 && r.to.x == 400);

  CHECK(p.Release(1, Point{0, 0}).kind == PointerResult::kNone);
  p.Press(3, Point{5, 5});
  CHECK(p.Release(1, Point{5, 5}).kind == PointerResult::kNone);
  CHECK(p.Release(3, Point{5, 5}).kind == PointerResult::kClick);
}

TEST(E2eRecorderStartsClean) {
  TempDir t;
  const std::string dir = t.path() + "/work";
  {
    Recorder r(dir);
    CHECK(r.ok());
    r.Ready(shs::e2e::ReadyInfo{});
    r.Lost();
    r.Click(1, 1, Point{1, 1});
  }
  CHECK(Exists(dir + "/ready.json") && Exists(dir + "/lost"));
  Recorder again(dir);
  CHECK(again.ok());
  CHECK(!Exists(dir + "/ready.json") && !Exists(dir + "/lost"));
  CHECK(ReadFile(dir + "/events.jsonl").empty());
  CHECK(ReadFile(dir + "/typed.txt").empty());
  const std::string s = ReadFile(dir + "/status.json");
  CHECK(s.find("\"ready\":false") != std::string::npos);
  CHECK(s.find("\"clicks\":[]") != std::string::npos);
}

TEST(E2eRecorderFailsOnAnUnwritableFolder) {
  TempDir t;
  { std::ofstream(t.path() + "/file") << "x"; }
  Recorder r(t.path() + "/file/work");
  CHECK(!r.ok());
}

TEST(E2eRecorderWritesReady) {
  TempDir t;
  Recorder r(t.path());
  shs::e2e::ReadyInfo i;
  i.pid = 42;
  i.mode = "fullscreen";
  i.displayW = 1920;
  i.displayH = 1080;
  i.scale = 2;
  i.windowW = 1920;
  i.windowH = 1080;
  i.tl = Point{40, 40};
  i.center = Point{960, 540};
  i.dragFrom = Point{300, 700};
  i.dragTo = Point{900, 700};
  i.swatches = {{"#ff0000", 10, 20, 30, 40}, {"#00ff00", 50, 20, 30, 40}};
  r.Ready(i);
  const std::string ready = ReadFile(t.path() + "/ready.json");
  CHECK(ready.find("\"v\":1,\"pid\":42") != std::string::npos);
  CHECK(ready.find("\"mode\":\"fullscreen\"") != std::string::npos);
  CHECK(ready.find("\"displayW\":1920,\"displayH\":1080,\"scale\":2") != std::string::npos);
  CHECK(ready.find("\"windowRect\":[0,0,1920,1080]") != std::string::npos);
  CHECK(ready.find("\"tl\":[40,40]") != std::string::npos);
  CHECK(ready.find("\"center\":[960,540]") != std::string::npos);
  CHECK(ready.find("\"dragFrom\":[300,700],\"dragTo\":[900,700]") != std::string::npos);
  CHECK(ready.find("{\"rgb\":\"#00ff00\",\"rect\":[50,20,30,40]}") != std::string::npos);
  CHECK(ReadFile(t.path() + "/status.json").find("\"ready\":true") != std::string::npos);
}

TEST(E2eRecorderRecordsInput) {
  TempDir t;
  Recorder r(t.path());
  r.Click(10, 1, Point{40, 40.5});
  r.DragEnd(20, 1, Point{300, 700}, Point{900, 700}, 12);
  r.Scroll(30, 0, -3);
  r.Scroll(31, 1, -2);
  r.Key(40, "Control+c", {"Shift_L"});
  r.Typed(50, "héllo €");
  r.Clipboard(60, "from \"host\"");
  r.Lost();

  const std::string ev = ReadFile(t.path() + "/events.jsonl");
  CHECK(Count(ev, "\n") == 7);
  CHECK(ev.find("{\"tUs\":10,\"kind\":\"click\",\"btn\":1,\"x\":40,\"y\":40.50}") != std::string::npos);
  CHECK(ev.find("\"kind\":\"dragEnd\",\"btn\":1,\"from\":[300,700],\"to\":[900,700],\"steps\":12") != std::string::npos);
  CHECK(ev.find("\"kind\":\"key\",\"sym\":\"Control+c\",\"stuckMods\":[\"Shift_L\"]") != std::string::npos);
  CHECK(ev.find("\"kind\":\"text\",\"text\":\"héllo €\"") != std::string::npos);
  CHECK(ev.find("\"kind\":\"clipboard\",\"text\":\"from \\\"host\\\"\"") != std::string::npos);

  CHECK(ReadFile(t.path() + "/typed.txt") == "héllo €");
  CHECK(Exists(t.path() + "/lost"));
  const std::string s = ReadFile(t.path() + "/status.json");
  CHECK(s.find("\"lost\":true") != std::string::npos);
  CHECK(s.find("\"clicks\":[{\"btn\":1,\"x\":40,\"y\":40.50}]") != std::string::npos);
  CHECK(s.find("\"scroll\":{\"events\":2,\"dx\":1,\"dy\":-5}") != std::string::npos);
  CHECK(s.find("\"keys\":[\"Control+c\"]") != std::string::npos);
  CHECK(s.find("\"typed\":\"héllo €\"") != std::string::npos);
  CHECK(s.find("\"heldModifiers\":[\"Shift_L\"]") != std::string::npos);
  CHECK(r.StatusJson() == s);
}

TEST(E2eRecorderCountsFrames) {
  TempDir t;
  Recorder r(t.path());
  for (int i = 0; i < 125; ++i) r.Frame();
  CHECK(r.frames() == 125);
  CHECK(ReadFile(t.path() + "/status.json").find("\"frames\":120") != std::string::npos);
  CHECK(r.StatusJson().find("\"frames\":125") != std::string::npos);
}
