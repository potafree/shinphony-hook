// The end-to-end target's recorder and command line: what it writes to its
// work folder for the harness to check. Same contract as the Linux and
// Windows targets (ready.json, events.jsonl, typed.txt, status.json).
import XCTest

@testable import ShinphonyE2ETarget

final class E2ERecorderTests: XCTestCase {
  private var dirs: [URL] = []

  private func tempDir() -> URL {
    let d = FileManager.default.temporaryDirectory.appendingPathComponent("shs-e2e-" + UUID().uuidString)
    dirs.append(d)
    return d
  }

  override func tearDown() {
    for d in dirs { try? FileManager.default.removeItem(at: d) }
    dirs = []
  }

  private func read(_ d: URL, _ name: String) -> String {
    (try? String(contentsOf: d.appendingPathComponent(name), encoding: .utf8)) ?? ""
  }

  private func exists(_ d: URL, _ name: String) -> Bool {
    FileManager.default.fileExists(atPath: d.appendingPathComponent(name).path)
  }

  func testJsonStringEscapes() {
    XCTAssertEqual(E2EJSON.string("a\"b\\c\n\u{01}"), "\"a\\\"b\\\\c\\n\\u0001\"")
    XCTAssertEqual(E2EJSON.string("é€😀"), "\"é€😀\"")
  }

  func testPointerTellsClicksFromDrags() {
    let p = E2EPointerTracker()
    p.press(button: 1, at: E2EPoint(x: 100, y: 100))
    p.motion(to: E2EPoint(x: 103, y: 101))
    var r = p.release(button: 1, at: E2EPoint(x: 104, y: 102))
    XCTAssertEqual(r.kind, .click)
    p.press(button: 1, at: E2EPoint(x: 100, y: 100))
    for i in 1...10 { p.motion(to: E2EPoint(x: 100 + Double(i) * 30, y: 100)) }
    r = p.release(button: 1, at: E2EPoint(x: 400, y: 100))
    XCTAssertEqual(r.kind, .drag)
    XCTAssertEqual(r.steps, 10)
    XCTAssertEqual(p.release(button: 1, at: E2EPoint(x: 0, y: 0)).kind, .none)
    p.press(button: 3, at: E2EPoint(x: 5, y: 5))
    XCTAssertEqual(p.release(button: 1, at: E2EPoint(x: 5, y: 5)).kind, .none)
    XCTAssertEqual(p.release(button: 3, at: E2EPoint(x: 5, y: 5)).kind, .click)
  }

  func testStartsCleanAndFailsOnAnUnwritableFolder() throws {
    let d = tempDir().appendingPathComponent("work")
    do {
      let r = E2ERecorder(workDir: d.path)
      XCTAssertTrue(r.ok)
      r.ready(E2EReadyInfo())
      r.lost()
      r.click(tUs: 1, button: 1, at: E2EPoint(x: 1, y: 1))
    }
    XCTAssertTrue(exists(d, "ready.json") && exists(d, "lost"))
    let again = E2ERecorder(workDir: d.path)
    XCTAssertTrue(again.ok)
    XCTAssertFalse(exists(d, "ready.json") || exists(d, "lost"))
    XCTAssertEqual(read(d, "events.jsonl"), "")
    XCTAssertEqual(read(d, "typed.txt"), "")
    XCTAssertTrue(read(d, "status.json").contains("\"ready\":false"))
    XCTAssertTrue(read(d, "status.json").contains("\"clicks\":[]"))

    let f = tempDir()
    try FileManager.default.createDirectory(at: f, withIntermediateDirectories: true)
    try "x".write(to: f.appendingPathComponent("file"), atomically: true, encoding: .utf8)
    XCTAssertFalse(E2ERecorder(workDir: f.appendingPathComponent("file/work").path).ok)
  }

  func testWritesReadyJson() {
    let d = tempDir()
    let r = E2ERecorder(workDir: d.path)
    var i = E2EReadyInfo()
    i.pid = 42
    i.mode = "fullscreen"
    i.displayW = 1920
    i.displayH = 1080
    i.scale = 2
    i.windowW = 1920
    i.windowH = 1080
    i.tl = E2EPoint(x: 40, y: 40)
    i.center = E2EPoint(x: 960, y: 540)
    i.dragFrom = E2EPoint(x: 300, y: 700)
    i.dragTo = E2EPoint(x: 900, y: 700)
    i.swatches = [E2ESwatch(rgb: "#ff0000", x: 10, y: 20, w: 30, h: 40), E2ESwatch(rgb: "#00ff00", x: 50, y: 20, w: 30, h: 40)]
    r.ready(i)
    let s = read(d, "ready.json")
    XCTAssertTrue(s.contains("\"v\":1,\"pid\":42"), s)
    XCTAssertTrue(s.contains("\"mode\":\"fullscreen\""))
    XCTAssertTrue(s.contains("\"displayW\":1920,\"displayH\":1080,\"scale\":2"))
    XCTAssertTrue(s.contains("\"windowRect\":[0,0,1920,1080]"))
    XCTAssertTrue(s.contains("\"tl\":[40,40]"))
    XCTAssertTrue(s.contains("\"center\":[960,540]"))
    XCTAssertTrue(s.contains("\"dragFrom\":[300,700],\"dragTo\":[900,700]"))
    XCTAssertTrue(s.contains("{\"rgb\":\"#00ff00\",\"rect\":[50,20,30,40]}"))
    XCTAssertTrue(read(d, "status.json").contains("\"ready\":true"))
  }

  func testRecordsInput() {
    let d = tempDir()
    let r = E2ERecorder(workDir: d.path)
    r.click(tUs: 10, button: 1, at: E2EPoint(x: 40, y: 40.5))
    r.dragEnd(tUs: 20, button: 1, from: E2EPoint(x: 300, y: 700), to: E2EPoint(x: 900, y: 700), steps: 12)
    r.scroll(tUs: 30, dx: 0, dy: -3)
    r.scroll(tUs: 31, dx: 1, dy: -2)
    r.key(tUs: 40, sym: "Control+c", held: ["Shift_L"])
    r.typed(tUs: 50, text: "héllo €")
    r.clipboard(tUs: 60, text: "from \"host\"")
    r.lost()
    let ev = read(d, "events.jsonl")
    XCTAssertEqual(ev.split(separator: "\n").count, 7)
    XCTAssertTrue(ev.contains("{\"tUs\":10,\"kind\":\"click\",\"btn\":1,\"x\":40,\"y\":40.50}"), ev)
    XCTAssertTrue(ev.contains("\"kind\":\"dragEnd\",\"btn\":1,\"from\":[300,700],\"to\":[900,700],\"steps\":12"))
    XCTAssertTrue(ev.contains("\"kind\":\"key\",\"sym\":\"Control+c\",\"stuckMods\":[\"Shift_L\"]"))
    XCTAssertTrue(ev.contains("\"kind\":\"text\",\"text\":\"héllo €\""))
    XCTAssertTrue(ev.contains("\"kind\":\"clipboard\",\"text\":\"from \\\"host\\\"\""))
    XCTAssertEqual(read(d, "typed.txt"), "héllo €")
    XCTAssertTrue(exists(d, "lost"))
    let s = read(d, "status.json")
    XCTAssertTrue(s.contains("\"lost\":true"))
    XCTAssertTrue(s.contains("\"clicks\":[{\"btn\":1,\"x\":40,\"y\":40.50}]"))
    XCTAssertTrue(s.contains("\"scroll\":{\"events\":2,\"dx\":1,\"dy\":-5}"))
    XCTAssertTrue(s.contains("\"keys\":[\"Control+c\"]"))
    XCTAssertTrue(s.contains("\"typed\":\"héllo €\""))
    XCTAssertTrue(s.contains("\"heldModifiers\":[\"Shift_L\"]"))
    XCTAssertEqual(r.statusJSON(), s)
  }

  func testCountsFrames() {
    let d = tempDir()
    let r = E2ERecorder(workDir: d.path)
    for _ in 0..<125 { r.frame() }
    XCTAssertEqual(r.frames, 125)
    XCTAssertTrue(read(d, "status.json").contains("\"frames\":120"))
    XCTAssertTrue(r.statusJSON().contains("\"frames\":125"))
  }

  func testCommandLine() {
    guard case .run(let o) = E2EOptions.parse(["--work-dir", "/w", "--windowed", "800x600", "--set-clipboard", "hi"]) else {
      return XCTFail("run")
    }
    XCTAssertEqual(o.workDir, "/w")
    XCTAssertEqual(o.windowW, 800)
    XCTAssertEqual(o.windowH, 600)
    XCTAssertEqual(o.setClipboard, "hi")
    guard case .run(let full) = E2EOptions.parse(["--work-dir", "/w"]) else { return XCTFail("run") }
    XCTAssertEqual(full.windowW, 0)
    guard case .help = E2EOptions.parse(["--help"]) else { return XCTFail("help") }
    XCTAssertTrue(E2EOptions.usage.hasPrefix("usage: e2e_target --work-dir"))
    for bad in [[], ["--windowed", "800x600"], ["--work-dir", "/w", "--windowed", "100x100"],
                ["--work-dir", "/w", "--windowed", "nope"], ["--work-dir", "/w", "--bogus"], ["--work-dir"]] {
      guard case .usage = E2EOptions.parse(bad) else { return XCTFail("usage for \(bad)") }
    }
  }
}
