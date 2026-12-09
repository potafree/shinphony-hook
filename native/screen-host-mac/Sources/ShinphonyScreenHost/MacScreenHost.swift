#if os(macOS)
import AppKit
import ApplicationServices
import CoreGraphics
import CoreMedia
import Foundation
import ScreenCaptureKit
import os

/// Screen host diagnostics (no content, no secrets).
let screenHostLog = Logger(subsystem: "net.potafree.shinphony.hook", category: "screen-host")

public enum MacScreenCaptureError: Error {
  case notAllowed
  case noDisplay
}

/// Screen Recording and Accessibility state. Requests only ever run from the
/// user's own action in the app (docs/screen-protocol.md › Host behaviour).
public enum MacScreenHostPermissions {
  /// The system calls behind the flags; tests replace them.
  public struct System {
    public var screenCapturePreflight: () -> Bool
    public var screenCaptureRequest: () -> Void
    public var postEventPreflight: () -> Bool
    public var postEventRequest: () -> Void

    public init(screenCapturePreflight: @escaping () -> Bool, screenCaptureRequest: @escaping () -> Void,
                postEventPreflight: @escaping () -> Bool, postEventRequest: @escaping () -> Void) {
      self.screenCapturePreflight = screenCapturePreflight
      self.screenCaptureRequest = screenCaptureRequest
      self.postEventPreflight = postEventPreflight
      self.postEventRequest = postEventRequest
    }

    public static let live = System(
      screenCapturePreflight: { CGPreflightScreenCaptureAccess() },
      screenCaptureRequest: { _ = CGRequestScreenCaptureAccess() },
      postEventPreflight: { CGPreflightPostEventAccess() },
      postEventRequest: { _ = CGRequestPostEventAccess() })
  }

  public static var system = System.live

  public static var screenRecording: Bool { system.screenCapturePreflight() }
  /// Posting CGEvents needs only post-event access, which a sandboxed app
  /// can request (it lands in Privacy › Accessibility); the AX trust prompt
  /// never shows for a sandboxed app.
  public static var accessibility: Bool { system.postEventPreflight() }

  public static func requestScreenRecording() { system.screenCaptureRequest() }

  public static func requestAccessibility() { system.postEventRequest() }
}

/// Input from the client as CGEvents on the host's main display. [post] is
/// injectable so tests never send events.
public final class CGEventInputSink: ScreenInputSink {
  /// Display rectangle in global points (top-left origin, as CGEvent uses).
  public var display: CGRect
  /// Size of the video the client sees, in pixels.
  public var videoSize: (width: Int, height: Int)
  private let post: (CGEvent) -> Void
  private let source = CGEventSource(stateID: .hidSystemState)
  private var buttons = 0
  private var location = CGPoint.zero
  private var flags: CGEventFlags = []
  private let now: () -> TimeInterval
  /// Click counting: AppKit reads the count from the event (mouseEventClickState),
  /// so the host counts like the HID system does. A down of the same button within
  /// NSEvent.doubleClickInterval and [clickDistance] points of the previous down is
  /// the next click; dragged and up events carry the count of their down.
  private var lastDown: (button: CGMouseButton, time: TimeInterval, at: CGPoint)?
  private var clicks: [CGMouseButton: Int64] = [:]
  static let clickDistance: CGFloat = 5

  /// [now] is a monotonic clock in seconds, injectable for tests.
  public init(display: CGRect, videoSize: (Int, Int), post: @escaping (CGEvent) -> Void = { $0.post(tap: .cghidEventTap) },
              now: @escaping () -> TimeInterval = { ProcessInfo.processInfo.systemUptime }) {
    self.display = display
    self.videoSize = videoSize
    self.post = post
    self.now = now
  }

  func point(x: Int, y: Int) -> CGPoint {
    let w = max(1, videoSize.width), h = max(1, videoSize.height)
    return CGPoint(x: display.minX + CGFloat(x) * display.width / CGFloat(w),
                   y: display.minY + CGFloat(y) * display.height / CGFloat(h))
  }

  public func pointer(x: Int, y: Int, buttons new: Int) {
    location = point(x: x, y: y)
    let changes: [(bit: Int, down: CGEventType, up: CGEventType, button: CGMouseButton)] = [
      (1, .leftMouseDown, .leftMouseUp, .left), (4, .rightMouseDown, .rightMouseUp, .right),
      (2, .otherMouseDown, .otherMouseUp, .center),
    ]
    var sent = false
    for c in changes where (buttons & c.bit) != (new & c.bit) {
      let down = new & c.bit != 0
      if down { countClick(c.button) }
      emitMouse(down ? c.down : c.up, c.button, clicks: clicks[c.button] ?? 1)
      sent = true
    }
    if !sent {
      let type: CGEventType = new & 1 != 0 ? .leftMouseDragged : new & 4 != 0 ? .rightMouseDragged : .mouseMoved
      let button: CGMouseButton = new & 1 != 0 ? .left : new & 4 != 0 ? .right : .left
      emitMouse(type, button, clicks: type == .mouseMoved ? 0 : clicks[button] ?? 1)
    }
    buttons = new
  }

  public func scroll(x: Int, y: Int, dx: Int, dy: Int) {
    guard let e = CGEvent(scrollWheelEvent2Source: source, units: .line, wheelCount: 2,
                          wheel1: Int32(-dy), wheel2: Int32(-dx), wheel3: 0) else { return }
    e.location = point(x: x, y: y)
    post(e)
  }

  public func key(keysym: UInt32, down: Bool) {
    if let flag = Self.modifierFlag(keysym) {
      if down { flags.insert(flag) } else { flags.remove(flag) }
    }
    if let code = MacKeyMap.keyCode(keysym) {
      guard let e = CGEvent(keyboardEventSource: source, virtualKey: code, keyDown: down) else { return }
      e.flags = flags
      post(e)
    } else if let text = MacKeyMap.character(keysym) {
      guard let e = CGEvent(keyboardEventSource: source, virtualKey: 0, keyDown: down) else { return }
      let units = Array(text.utf16)
      e.keyboardSetUnicodeString(stringLength: units.count, unicodeString: units)
      e.flags = flags
      post(e)
    }
  }

  public func text(_ text: String) {
    let units = Array(text.utf16)
    for down in [true, false] {
      guard let e = CGEvent(keyboardEventSource: source, virtualKey: 0, keyDown: down) else { return }
      e.keyboardSetUnicodeString(stringLength: units.count, unicodeString: units)
      e.flags = []
      post(e)
    }
  }

  public func clipboard(_ text: String) {
    DispatchQueue.main.async {
      NSPasteboard.general.clearContents()
      NSPasteboard.general.setString(text, forType: .string)
    }
  }

  private func countClick(_ button: CGMouseButton) {
    let t = now()
    if let last = lastDown, last.button == button, t - last.time <= NSEvent.doubleClickInterval,
       abs(location.x - last.at.x) <= Self.clickDistance, abs(location.y - last.at.y) <= Self.clickDistance {
      clicks[button] = (clicks[button] ?? 1) + 1
    } else {
      clicks[button] = 1
    }
    lastDown = (button, t, location)
  }

  private func emitMouse(_ type: CGEventType, _ button: CGMouseButton, clicks: Int64) {
    guard let e = CGEvent(mouseEventSource: source, mouseType: type, mouseCursorPosition: location,
                          mouseButton: button) else { return }
    e.flags = flags
    if type != .mouseMoved { e.setIntegerValueField(.mouseEventClickState, value: clicks) }
    post(e)
  }

  static func modifierFlag(_ keysym: UInt32) -> CGEventFlags? {
    switch keysym {
    case 0xffe1, 0xffe2: .maskShift
    case 0xffe3, 0xffe4: .maskControl
    case 0xffe7, 0xffe8, 0xffe9, 0xffea: .maskAlternate
    case 0xffeb, 0xffec, 0xffed, 0xffee: .maskCommand
    default: nil
    }
  }
}

/// The main display of this login session through ScreenCaptureKit, BGRA,
/// complete frames only, at most 30 fps, cursor included, sized in points
/// (not Retina pixels) and fitted to the client's request.
@available(macOS 12.3, *)
public final class ScreenCaptureSource: NSObject, ScreenFrameSource, SCStreamOutput {
  private var stream: SCStream?
  private var onFrame: ((CVPixelBuffer, UInt64) -> Void)?
  private let output = DispatchQueue(label: "shinphony.screen-host.capture")
  /// Told the display rectangle (global points) and the video size on start.
  public var onGeometry: ((CGRect, (Int, Int)) -> Void)?
  private let frameLock = NSLock()
  private var frame = CGRect.zero
  /// The captured display in global points (CGDisplayBounds, top-left origin).
  public var displayFrame: CGRect { frameLock.lock(); defer { frameLock.unlock() }; return frame }

  public func start(maxWidth: Int, maxHeight: Int, onFrame: @escaping (CVPixelBuffer, UInt64) -> Void) throws
    -> (width: Int, height: Int) {
    guard MacScreenHostPermissions.screenRecording else { throw MacScreenCaptureError.notAllowed }
    let wait = DispatchSemaphore(value: 0)
    var content: SCShareableContent?
    SCShareableContent.getExcludingDesktopWindows(false, onScreenWindowsOnly: true) { c, _ in
      content = c
      wait.signal()
    }
    wait.wait()
    let main = CGMainDisplayID()
    guard let display = content?.displays.first(where: { $0.displayID == main }) ?? content?.displays.first
    else { throw MacScreenCaptureError.noDisplay }
    let (width, height) = ScreenCaptureGeometry.size(points: (display.width, display.height),
                                                     max: (maxWidth, maxHeight))
    let config = SCStreamConfiguration()
    config.width = width
    config.height = height
    config.pixelFormat = kCVPixelFormatType_32BGRA
    config.minimumFrameInterval = CMTime(value: 1, timescale: 60)
    config.showsCursor = false
    config.queueDepth = 4
    let s = SCStream(filter: SCContentFilter(display: display, excludingWindows: []), configuration: config,
                     delegate: nil)
    try s.addStreamOutput(self, type: .screen, sampleHandlerQueue: output)
    self.onFrame = onFrame
    var failure: Error?
    s.startCapture { error in
      failure = error
      wait.signal()
    }
    wait.wait()
    if let failure { throw failure }
    stream = s
    current = (config, display)
    let bounds = CGDisplayBounds(display.displayID)
    frameLock.lock(); frame = bounds; frameLock.unlock()
    onGeometry?(bounds, (width, height))
    return (width, height)
  }

  public func stop() {
    onFrame = nil
    stream?.stopCapture { _ in }
    stream = nil
    current = nil
  }

  private var current: (SCStreamConfiguration, SCDisplay)?

  /// The display's width in device pixels (Retina: twice the points).
  public var nativeWidth: Int {
    guard let display = current?.1, let mode = CGDisplayCopyDisplayMode(display.displayID) else { return 0 }
    return mode.pixelWidth
  }

  /// Zoomed viewer: capture [unit] of the display (nil = all) at width x height.
  public func updateRegion(_ unit: CGRect?, width: Int, height: Int) throws {
    guard let stream, let (config, display) = current else { return }
    let w = Double(display.width), h = Double(display.height)
    config.sourceRect = unit.map { CGRect(x: $0.minX * w, y: $0.minY * h, width: $0.width * w, height: $0.height * h) }
      ?? CGRect(x: 0, y: 0, width: w, height: h)
    config.width = width
    config.height = height
    let wait = DispatchSemaphore(value: 0)
    var failure: Error?
    stream.updateConfiguration(config) { error in failure = error; wait.signal() }
    if wait.wait(timeout: .now() + 2) == .timedOut { throw MacScreenCaptureError.noDisplay }
    if let failure { throw failure }
  }

  public func stream(_ stream: SCStream, didOutputSampleBuffer sample: CMSampleBuffer, of type: SCStreamOutputType) {
    guard type == .screen, let buffer = sample.imageBuffer,
          let attachments = CMSampleBufferGetSampleAttachmentsArray(sample, createIfNecessary: false)
            as? [[SCStreamFrameInfo: Any]],
          let raw = attachments.first?[.status] as? Int, SCFrameStatus(rawValue: raw) == .complete
    else { return }
    onFrame?(buffer, UInt64(DispatchTime.now().uptimeNanoseconds / 1000))
  }
}
/// The Mac pointer for engine C: location from CGEvent (no permission needed),
/// shape from NSCursor.currentSystem read on the main thread every 100 ms and
/// cached, at most 64x64 pt, as a 2x PNG with a hash id.
public final class MacCursorSource: ScreenCursorSource {
  private let lock = NSLock()
  private var cached: ScreenCursorShape?
  private var timer: Timer?
  private var lastKey: String?
  static let maxPoints = 64.0

  public init() {
    DispatchQueue.main.async { [weak self] in
      guard let self else { return }
      self.refresh()
      self.timer = Timer.scheduledTimer(withTimeInterval: 0.1, repeats: true) { [weak self] _ in self?.refresh() }
    }
  }

  deinit { let t = timer; DispatchQueue.main.async { t?.invalidate() } }

  public func location() -> CGPoint? { CGEvent(source: nil)?.location }

  public func shape() -> ScreenCursorShape? { lock.lock(); defer { lock.unlock() }; return cached }

  /// On the main thread.
  private func refresh() {
    guard let cursor = NSCursor.currentSystem else { return }
    let image = cursor.image
    let hot = cursor.hotSpot
    let key = "\(ObjectIdentifier(image))-\(image.size)-\(hot)"
    guard key != lastKey else { return }
    lastKey = key
    guard let shape = Self.shape(image: image, hotSpot: hot) else { return }
    lock.lock(); cached = shape; lock.unlock()
  }

  static func shape(image: NSImage, hotSpot: NSPoint) -> ScreenCursorShape? {
    var size = image.size
    guard size.width > 0, size.height > 0 else { return nil }
    let fit = min(1, maxPoints / max(size.width, size.height))
    size = NSSize(width: size.width * fit, height: size.height * fit)
    let pw = Int((size.width * 2).rounded()), ph = Int((size.height * 2).rounded())
    guard let rep = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: pw, pixelsHigh: ph, bitsPerSample: 8,
                                     samplesPerPixel: 4, hasAlpha: true, isPlanar: false,
                                     colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0)
    else { return nil }
    rep.size = size
    NSGraphicsContext.saveGraphicsState()
    NSGraphicsContext.current = NSGraphicsContext(bitmapImageRep: rep)
    image.draw(in: NSRect(origin: .zero, size: size))
    NSGraphicsContext.restoreGraphicsState()
    guard let png = rep.representation(using: .png, properties: [:]) else { return nil }
    var hash: UInt32 = 2_166_136_261
    for byte in png { hash = (hash ^ UInt32(byte)) &* 16_777_619 }
    return ScreenCursorShape(id: hash, png: png, hotX: hotSpot.x * fit, hotY: hotSpot.y * fit,
                             width: size.width, height: size.height)
  }
}
/// A4: the focused text caret through Accessibility (needs the same
/// Accessibility grant as input). Nil when not allowed, no text has focus, or
/// the app does not answer within 100 ms.
public final class MacCaretSource: ScreenCaretSource {
  public init() {}
  private var logged: Set<String> = []

  /// The first time a step stops the lookup, say which (no content).
  private func stop(_ step: String, _ detail: String = "") -> CGRect? {
    if logged.insert(step).inserted {
      screenHostLog.info("caret lookup stopped at \(step, privacy: .public) \(detail, privacy: .public)")
    }
    return nil
  }

  public func caretRect() -> CGRect? {
    guard AXIsProcessTrusted() else { return stop("trust") }
    let system = AXUIElementCreateSystemWide()
    AXUIElementSetMessagingTimeout(system, 0.1)
    var focused: CFTypeRef?
    let focusError = AXUIElementCopyAttributeValue(system, kAXFocusedUIElementAttribute as CFString, &focused)
    guard focusError == .success, let focused, CFGetTypeID(focused) == AXUIElementGetTypeID() else {
      return stop("focused", "\(focusError.rawValue)")
    }
    let element = focused as! AXUIElement
    AXUIElementSetMessagingTimeout(element, 0.1)
    var range: CFTypeRef?
    let rangeError = AXUIElementCopyAttributeValue(element, kAXSelectedTextRangeAttribute as CFString, &range)
    guard rangeError == .success, let range else { return stop("range", "\(rangeError.rawValue)") }
    var bounds: CFTypeRef?
    guard AXUIElementCopyParameterizedAttributeValue(
      element, kAXBoundsForRangeParameterizedAttribute as CFString, range, &bounds) == .success,
      let bounds, CFGetTypeID(bounds) == AXValueGetTypeID() else { return nil }
    var rect = CGRect.zero
    guard AXValueGetValue(bounds as! AXValue, .cgRect, &rect), rect.height > 0 else { return nil }
    return rect.width < 2 ? CGRect(x: rect.minX, y: rect.minY, width: 2, height: rect.height) : rect
  }
}
#endif
