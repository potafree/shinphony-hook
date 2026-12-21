// What the end-to-end target window (Sources/e2e_target) records for
// automated checks: the files in its work folder. The files and fields are the
// same as the Linux and Windows targets write:
//
//   ready.json    written once the window is shown, key and painting
//   lost          created when the window stops being key (the harness stops
//                 injecting then)
//   events.jsonl  one JSON object per line: click, dragEnd, scroll, key,
//                 text, clipboard (each with tUs, monotonic microseconds)
//   typed.txt     the text field's contents (rewritten atomically)
//   status.json   everything so far in one object (rewritten atomically)
//
// Coordinates are the window's content view in points, origin top-left;
// displayW/displayH are the display's points and scale its backing factor.
import Foundation

public enum E2EJSON {
  /// Quoted and escaped; UTF-8 stays as it is.
  public static func string(_ s: String) -> String {
    var out = "\""
    for u in s.unicodeScalars {
      switch u {
      case "\"": out += "\\\""
      case "\\": out += "\\\\"
      case "\n": out += "\\n"
      case "\r": out += "\\r"
      case "\t": out += "\\t"
      default:
        if u.value < 0x20 {
          out += String(format: "\\u%04x", u.value)
        } else {
          out.unicodeScalars.append(u)
        }
      }
    }
    return out + "\""
  }

  /// Whole numbers without a fraction, others with two decimals.
  public static func number(_ v: Double) -> String {
    abs(v - v.rounded()) < 1e-9 ? String(format: "%.0f", v) : String(format: "%.2f", v)
  }
}

public struct E2EPoint: Equatable {
  public var x: Double
  public var y: Double
  public init(x: Double = 0, y: Double = 0) {
    self.x = x
    self.y = y
  }
  var json: String { "[\(E2EJSON.number(x)),\(E2EJSON.number(y))]" }
}

public struct E2EPointerResult {
  public enum Kind { case none, click, drag }
  public var kind: Kind = .none
  public var button = 0
  public var from = E2EPoint()
  public var to = E2EPoint()
  public var steps = 0
}

/// A press and its release are a click when the pointer moved less than
/// `dragPixels`, else a drag.
public final class E2EPointerTracker {
  public static let dragPixels = 8.0
  private var down = false
  private var button = 0
  private var from = E2EPoint()
  private var steps = 0

  public init() {}

  public func press(button: Int, at p: E2EPoint) {
    down = true
    self.button = button
    from = p
    steps = 0
  }

  public func motion(to _: E2EPoint) {
    if down { steps += 1 }
  }

  public func release(button: Int, at p: E2EPoint) -> E2EPointerResult {
    var r = E2EPointerResult()
    guard down, button == self.button else { return r }
    down = false
    r.button = button
    r.from = from
    r.to = p
    r.steps = steps
    r.kind = ((p.x - from.x) * (p.x - from.x) + (p.y - from.y) * (p.y - from.y)).squareRoot() < Self.dragPixels
      ? .click : .drag
    return r
  }
}

public struct E2ESwatch {
  public var rgb: String
  public var x: Int
  public var y: Int
  public var w: Int
  public var h: Int
  public init(rgb: String, x: Int, y: Int, w: Int, h: Int) {
    self.rgb = rgb
    self.x = x
    self.y = y
    self.w = w
    self.h = h
  }
}

public struct E2EReadyInfo {
  public var pid: Int64 = 0
  public var displayW = 0
  public var displayH = 0
  public var scale = 1.0
  public var windowX = 0
  public var windowY = 0
  public var windowW = 0
  public var windowH = 0
  public var tl = E2EPoint(), tr = E2EPoint(), bl = E2EPoint(), br = E2EPoint(), center = E2EPoint()
  public var dragFrom = E2EPoint(), dragTo = E2EPoint(), textBox = E2EPoint()
  public var swatches: [E2ESwatch] = []
  public var mode = ""
  public init() {}
}

public final class E2ERecorder {
  private let dir: String
  public private(set) var ok = false
  private var isReady = false
  private var isLost = false
  public private(set) var frames: UInt64 = 0
  private var clicks: [String] = []
  private var drags: [String] = []
  private var keys: [String] = []
  private var scrolls = 0, scrollDx = 0, scrollDy = 0
  private var typedText = "", clipboardText = ""
  private var held: [String] = []
  private var lastStatusFrame: Int64 = -1

  public init(workDir: String) {
    dir = workDir
    let fm = FileManager.default
    try? fm.createDirectory(atPath: dir, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
    var isDir: ObjCBool = false
    ok = fm.fileExists(atPath: dir, isDirectory: &isDir) && isDir.boolValue
    guard ok else { return }
    try? fm.removeItem(atPath: dir + "/ready.json")
    try? fm.removeItem(atPath: dir + "/lost")
    fm.createFile(atPath: dir + "/events.jsonl", contents: Data())
    ok = writeAtomic("typed.txt", "")
    writeStatus()
  }

  private func writeAtomic(_ name: String, _ body: String) -> Bool {
    let tmp = dir + "/." + name + ".tmp"
    guard FileManager.default.createFile(atPath: tmp, contents: Data(body.utf8), attributes: [.posixPermissions: 0o600]) else {
      return false
    }
    return rename(tmp, dir + "/" + name) == 0
  }

  private func append(_ line: String) {
    guard let h = FileHandle(forWritingAtPath: dir + "/events.jsonl") else { return }
    h.seekToEndOfFile()
    h.write(Data((line + "\n").utf8))
    try? h.close()
  }

  public func ready(_ i: E2EReadyInfo) {
    let sw = i.swatches.map {
      "{\"rgb\":\(E2EJSON.string($0.rgb)),\"rect\":[\($0.x),\($0.y),\($0.w),\($0.h)]}"
    }.joined(separator: ",")
    let body =
      "{\"v\":1,\"pid\":\(i.pid),\"mode\":\(E2EJSON.string(i.mode)),\"displayW\":\(i.displayW),\"displayH\":\(i.displayH),"
      + "\"scale\":\(E2EJSON.number(i.scale)),\"windowRect\":[\(i.windowX),\(i.windowY),\(i.windowW),\(i.windowH)],"
      + "\"targets\":{\"tl\":\(i.tl.json),\"tr\":\(i.tr.json),\"bl\":\(i.bl.json),\"br\":\(i.br.json),\"center\":\(i.center.json)},"
      + "\"dragFrom\":\(i.dragFrom.json),\"dragTo\":\(i.dragTo.json),\"textBox\":\(i.textBox.json),\"swatches\":[\(sw)]}\n"
    _ = writeAtomic("ready.json", body)
    isReady = true
    writeStatus()
  }

  public func lost() {
    if isLost { return }
    isLost = true
    _ = writeAtomic("lost", "")
    writeStatus()
  }

  public func frame() {
    frames += 1
    // The frame count in status.json about once a second at 60 Hz.
    if lastStatusFrame < 0 || Int64(frames) - lastStatusFrame >= 60 { writeStatus() }
  }

  public func click(tUs: Int64, button: Int, at p: E2EPoint) {
    clicks.append("{\"btn\":\(button),\"x\":\(E2EJSON.number(p.x)),\"y\":\(E2EJSON.number(p.y))}")
    append("{\"tUs\":\(tUs),\"kind\":\"click\",\"btn\":\(button),\"x\":\(E2EJSON.number(p.x)),\"y\":\(E2EJSON.number(p.y))}")
    writeStatus()
  }

  public func dragEnd(tUs: Int64, button: Int, from: E2EPoint, to: E2EPoint, steps: Int) {
    drags.append("{\"btn\":\(button),\"from\":\(from.json),\"to\":\(to.json),\"steps\":\(steps)}")
    append("{\"tUs\":\(tUs),\"kind\":\"dragEnd\",\"btn\":\(button),\"from\":\(from.json),\"to\":\(to.json),\"steps\":\(steps)}")
    writeStatus()
  }

  public func scroll(tUs: Int64, dx: Int, dy: Int) {
    scrolls += 1
    scrollDx += dx
    scrollDy += dy
    append("{\"tUs\":\(tUs),\"kind\":\"scroll\",\"dx\":\(dx),\"dy\":\(dy)}")
    writeStatus()
  }

  /// sym: "Control+c" style; held: modifier keys still down after it.
  public func key(tUs: Int64, sym: String, held: [String]) {
    keys.append(E2EJSON.string(sym))
    self.held = held
    append("{\"tUs\":\(tUs),\"kind\":\"key\",\"sym\":\(E2EJSON.string(sym)),\"stuckMods\":\(Self.list(held.map(E2EJSON.string)))}")
    writeStatus()
  }

  public func typed(tUs: Int64, text: String) {
    typedText = text
    _ = writeAtomic("typed.txt", text)
    append("{\"tUs\":\(tUs),\"kind\":\"text\",\"text\":\(E2EJSON.string(text))}")
    writeStatus()
  }

  public func clipboard(tUs: Int64, text: String) {
    clipboardText = text
    append("{\"tUs\":\(tUs),\"kind\":\"clipboard\",\"text\":\(E2EJSON.string(text))}")
    writeStatus()
  }

  private static func list(_ items: [String]) -> String { "[" + items.joined(separator: ",") + "]" }

  public func statusJSON() -> String {
    "{\"v\":1,\"ready\":\(isReady),\"lost\":\(isLost),\"frames\":\(frames),\"clicks\":\(Self.list(clicks)),"
      + "\"drags\":\(Self.list(drags)),\"scroll\":{\"events\":\(scrolls),\"dx\":\(scrollDx),\"dy\":\(scrollDy)},"
      + "\"keys\":\(Self.list(keys)),\"typed\":\(E2EJSON.string(typedText)),\"clipboard\":\(E2EJSON.string(clipboardText)),"
      + "\"heldModifiers\":\(Self.list(held.map(E2EJSON.string)))}\n"
  }

  private func writeStatus() {
    guard ok else { return }
    lastStatusFrame = Int64(frames)
    _ = writeAtomic("status.json", statusJSON())
  }
}
