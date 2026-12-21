// The end-to-end target's command line (the same on every platform):
//   e2e_target --work-dir DIR [--windowed WxH] [--set-clipboard TEXT]
import Foundation

public struct E2EOptions: Equatable {
  public var workDir = ""
  /// 0: fullscreen.
  public var windowW = 0
  public var windowH = 0
  public var setClipboard = ""

  public enum Parsed: Equatable {
    case run(E2EOptions)
    case help
    case usage(String)
  }

  public static let usage =
    "usage: e2e_target --work-dir DIR [--windowed WxH] [--set-clipboard TEXT]\n"
    + "  Fullscreen unless --windowed. Writes ready.json, lost, events.jsonl,\n"
    + "  typed.txt and status.json to DIR (created when missing).\n"

  public static func parse(_ args: [String]) -> Parsed {
    var o = E2EOptions()
    var i = 0
    while i < args.count {
      let a = args[i]
      let hasValue = i + 1 < args.count
      if a == "--help" || a == "-h" { return .help }
      if a == "--work-dir", hasValue {
        i += 1
        o.workDir = args[i]
      } else if a == "--windowed", hasValue {
        i += 1
        let parts = args[i].split(separator: "x", omittingEmptySubsequences: false)
        guard parts.count == 2, let w = Int(parts[0]), let h = Int(parts[1]), w >= 320, h >= 240 else {
          return .usage(usage)
        }
        o.windowW = w
        o.windowH = h
      } else if a == "--set-clipboard", hasValue {
        i += 1
        o.setClipboard = args[i]
      } else {
        return .usage(usage)
      }
      i += 1
    }
    return o.workDir.isEmpty ? .usage(usage) : .run(o)
  }
}
