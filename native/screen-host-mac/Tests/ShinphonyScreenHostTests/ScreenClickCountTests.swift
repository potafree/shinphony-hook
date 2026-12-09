#if os(macOS)
import AppKit
import CoreGraphics
import XCTest
@testable import ShinphonyScreenHost

/// AppKit reads the click count from the event (mouseEventClickState), so the
/// host has to count clicks itself: a down within NSEvent.doubleClickInterval
/// and a few points of the previous down of the same button is the next click.
final class ScreenClickCountTests: XCTestCase {
  var posted: [CGEvent] = []
  var clock: TimeInterval = 1000
  var sink: CGEventInputSink!
  let interval = NSEvent.doubleClickInterval

  override func setUp() {
    posted = []
    clock = 1000
    // 1 video pixel = 1 display point, so distances below are in points.
    sink = CGEventInputSink(display: CGRect(x: 0, y: 0, width: 1440, height: 900), videoSize: (1440, 900),
                            post: { [unowned self] in posted.append($0) }, now: { [unowned self] in clock })
  }

  /// Click state of each posted event, as "type:count".
  private func states() -> [String] {
    posted.map { e -> String in
      let name: String
      switch e.type {
      case .leftMouseDown: name = "down"
      case .leftMouseUp: name = "up"
      case .leftMouseDragged: name = "drag"
      case .rightMouseDown: name = "rdown"
      case .rightMouseUp: name = "rup"
      default: name = "\(e.type.rawValue)"
      }
      return "\(name):\(e.getIntegerValueField(.mouseEventClickState))"
    }
  }

  private func tap(_ x: Int, _ y: Int, button: Int = 1) {
    sink.pointer(x: x, y: y, buttons: button)
    sink.pointer(x: x, y: y, buttons: 0)
  }

  func testSecondAndThirdTapWithinTheIntervalAtTheSamePointCountUp() {
    tap(100, 100)
    clock += interval / 2
    tap(100, 100)
    clock += interval / 2
    tap(101, 100)
    XCTAssertEqual(states(), ["down:1", "up:1", "down:2", "up:2", "down:3", "up:3"])
  }

  func testTapAfterTheIntervalIsASingleClick() {
    tap(100, 100)
    clock += interval + 0.01
    tap(100, 100)
    XCTAssertEqual(states(), ["down:1", "up:1", "down:1", "up:1"])
  }

  func testTapBeyondTheDistanceIsASingleClick() {
    tap(100, 100)
    clock += interval / 4
    tap(120, 100)
    XCTAssertEqual(states(), ["down:1", "up:1", "down:1", "up:1"])
  }

  func testDraggedAndUpCarryTheCountOfTheirDown() {
    tap(100, 100)
    clock += interval / 4
    sink.pointer(x: 100, y: 100, buttons: 1)
    clock += interval
    sink.pointer(x: 200, y: 100, buttons: 1)
    sink.pointer(x: 300, y: 120, buttons: 1)
    sink.pointer(x: 300, y: 120, buttons: 0)
    XCTAssertEqual(states(), ["down:1", "up:1", "down:2", "drag:2", "drag:2", "up:2"])
  }

  func testAnotherButtonStartsANewCount() {
    tap(100, 100)
    clock += interval / 4
    tap(100, 100, button: 4)
    XCTAssertEqual(states(), ["down:1", "up:1", "rdown:1", "rup:1"])
  }
}
#endif
