import XCTest
@testable import ShinphonyScreenHost
@testable import ShinphonyScreenClient

/// A region change (zoom, or back to the whole picture) gets a sharp refine
/// keyframe of the new encoder's first still picture at once: without the 2 s
/// refine interval, and in Data saver exactly one per region change.
final class ScreenRegionRefineTests: XCTestCase {
  private final class Wire {
    let lock = NSLock()
    let reader = ScreenHostReader()
    var frames: [(key: Bool, at: Date)] = []
    var refines: UInt32 = 0
    func feed(_ data: Data) {
      lock.lock(); defer { lock.unlock() }
      for message in (try? reader.feed(data)) ?? [] {
        switch message {
        case let .videoFrame(_, key, _): frames.append((key, Date()))
        case let .stats(st): refines = st.refines
        default: break
        }
      }
    }
    var snapshot: [(key: Bool, at: Date)] { lock.lock(); defer { lock.unlock() }; return frames }
    var refineCount: UInt32 { lock.lock(); defer { lock.unlock() }; return refines }
  }

  private func pump(_ s: Double) { RunLoop.current.run(until: Date().addingTimeInterval(s)) }

  private func start(preset: UInt8? = nil) -> (ScreenHostSession, FakeFrameSource, Wire) {
    let source = FakeFrameSource(width: 320, height: 200)
    let wire = Wire()
    let host = ScreenHostSession(source: source, sink: FakeInputSink(), authorize: { _ in nil },
                                 send: { wire.feed($0) })
    host.receive(ScreenHostMessage.hello(version: 1, token: "t", maxWidth: 0, maxHeight: 0).encoded())
    pump(0.2)
    if let preset {
      host.receive(ScreenHostMessage.settings(preset: preset, maxBitsPerSecond: 0, maxFps: 0, maxWidth: 0,
                                              maxHeight: 0).encoded())
      pump(0.1)
    }
    return (host, source, wire)
  }

  /// Asks for the region and pushes its first picture; returns when it asked.
  private func region(_ host: ScreenHostSession, _ source: FakeFrameSource,
                      _ r: (UInt16, UInt16, UInt16, UInt16), colour: UInt8) -> Date {
    let asked = Date()
    host.receive(ScreenHostMessage.regionRequest(x: r.0, y: r.1, width: r.2, height: r.3).encoded())
    pump(0.02)
    source.push(r: colour, g: 40, b: 40)
    return asked
  }

  /// The keyframes that arrived after [since], in seconds after it.
  private func keyframes(_ wire: Wire, after since: Date) -> [Double] {
    wire.snapshot.filter { $0.key && $0.at > since }.map { $0.at.timeIntervalSince(since) }
  }

  func testScreenHostRefinesTheNewRegionWithin500Ms() {
    let (host, source, wire) = start()
    source.push(r: 10, g: 20, b: 30)
    pump(0.6)
    XCTAssertEqual(wire.snapshot.map(\.key), [true, true], "first picture + its refine")
    let asked = region(host, source, (80, 50, 160, 100), colour: 200)
    pump(0.6)
    let keys = keyframes(wire, after: asked)
    print("region refine after \(keys.map { String(format: "%.3f", $0) }) s")
    XCTAssertEqual(keys.count, 2, "the region's first keyframe + its refine within 0.6 s: \(keys)")
    if keys.count == 2 { XCTAssertLessThanOrEqual(keys[1], 0.5, "refine at \(keys[1]) s") }
    pump(1.0)
    XCTAssertEqual(wire.refineCount, 2, "stats: the first refine + the region's")
    host.close()
  }

  func testScreenHostRefinesTheWholePictureAgainWithin500Ms() {
    let (host, source, wire) = start()
    source.push(r: 10, g: 20, b: 30)
    pump(0.6)
    _ = region(host, source, (80, 50, 160, 100), colour: 200)
    pump(0.6)
    let asked = region(host, source, (0, 0, 0, 0), colour: 90)
    pump(0.6)
    let keys = keyframes(wire, after: asked)
    print("whole-picture refine after \(keys.map { String(format: "%.3f", $0) }) s")
    XCTAssertEqual(keys.count, 2, "the whole picture's first keyframe + its refine: \(keys)")
    if keys.count == 2 { XCTAssertLessThanOrEqual(keys[1], 0.5, "refine at \(keys[1]) s") }
    host.close()
  }

  func testScreenHostRefinesTwoRegionChanges600MsApart() {
    let (host, source, wire) = start()
    source.push(r: 10, g: 20, b: 30)
    pump(0.6)
    let first = region(host, source, (80, 50, 160, 100), colour: 200)
    pump(0.6)
    let second = region(host, source, (0, 0, 160, 100), colour: 60)
    pump(0.6)
    let a = keyframes(wire, after: first).filter { $0 < second.timeIntervalSince(first) }
    let b = keyframes(wire, after: second)
    print("two changes: refines after \(a.map { String(format: "%.3f", $0) }) / \(b.map { String(format: "%.3f", $0) }) s")
    XCTAssertEqual(a.count, 2, "first change: keyframe + refine \(a)")
    XCTAssertEqual(b.count, 2, "second change: keyframe + refine \(b)")
    if a.count == 2 { XCTAssertLessThanOrEqual(a[1], 0.5) }
    if b.count == 2 { XCTAssertLessThanOrEqual(b[1], 0.5) }
    host.close()
  }

  func testScreenHostRefinesOncePerRegionChangeInDataSaver() {
    let (host, source, wire) = start(preset: 2)
    source.push(r: 10, g: 20, b: 30)
    pump(0.6)
    XCTAssertEqual(wire.snapshot.map(\.key), [true], "Data saver: no refine while still")
    let asked = region(host, source, (80, 50, 160, 100), colour: 200)
    pump(0.6)
    let keys = keyframes(wire, after: asked)
    XCTAssertEqual(keys.count, 2, "Data saver: the region's keyframe + one refine \(keys)")
    if keys.count == 2 { XCTAssertLessThanOrEqual(keys[1], 0.5) }
    let before = wire.snapshot.count
    source.push(r: 250, g: 40, b: 40)
    pump(2.6)
    XCTAssertEqual(wire.snapshot.dropFirst(before).map(\.key), [false], "later changes: no refine")
    let again = region(host, source, (0, 0, 0, 0), colour: 70)
    pump(0.6)
    XCTAssertEqual(keyframes(wire, after: again).count, 2, "the next region change: keyframe + one refine")
    let settled = wire.snapshot.count
    pump(2.5)
    XCTAssertEqual(wire.snapshot.count, settled, "still: nothing more")
    XCTAssertEqual(wire.refineCount, 2, "stats: one refine per region change")
    host.close()
  }
}
