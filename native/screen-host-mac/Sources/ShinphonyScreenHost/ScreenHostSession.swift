import CoreVideo
import Foundation

/// Where the host's pictures come from (ScreenCaptureKit on the Mac, fakes in tests).
public protocol ScreenFrameSource: AnyObject {
  /// Starts delivering BGRA frames (with a capture time in µs); returns the frame size.
  func start(maxWidth: Int, maxHeight: Int, onFrame: @escaping (CVPixelBuffer, UInt64) -> Void) throws
    -> (width: Int, height: Int)
  func stop()
  /// The captured display in global points (top-left origin); zero if unknown.
  var displayFrame: CGRect { get }
  /// The display's width in device pixels (0 if unknown).
  var nativeWidth: Int { get }
  /// Capture only [unit] (0-1 of the display; nil = all) at width x height.
  func updateRegion(_ unit: CGRect?, width: Int, height: Int) throws
}

public extension ScreenFrameSource {
  var displayFrame: CGRect { .zero }
  var nativeWidth: Int { 0 }
  func updateRegion(_ unit: CGRect?, width: Int, height: Int) throws {}
}

/// A cursor shape in points: PNG, hotspot and size; [id] hashes the pixels.
public struct ScreenCursorShape: Equatable {
  public var id: UInt32
  public var png: Data
  public var hotX: Double, hotY: Double, width: Double, height: Double
  public init(id: UInt32, png: Data, hotX: Double, hotY: Double, width: Double, height: Double) {
    self.id = id; self.png = png; self.hotX = hotX; self.hotY = hotY; self.width = width; self.height = height
  }
}

/// The Mac pointer (CGEvent location, NSCursor.currentSystem; fakes in tests).
public protocol ScreenCursorSource: AnyObject {
  /// Global display points, top-left origin.
  func location() -> CGPoint?
  func shape() -> ScreenCursorShape?
}

/// The focused text caret on the Mac (Accessibility; fakes in tests): its
/// rect in global display points (top-left origin), nil when unknown.
public protocol ScreenCaretSource: AnyObject {
  func caretRect() -> CGRect?
}

/// Where the client's input goes (CGEvent on the Mac, fakes in tests).
public protocol ScreenInputSink: AnyObject {
  func pointer(x: Int, y: Int, buttons: Int)
  func scroll(x: Int, y: Int, dx: Int, dy: Int)
  func key(keysym: UInt32, down: Bool)
  func clipboard(_ text: String)
  /// B1: type [text] as Unicode (no key codes, so the Mac's input source does
  /// not change it).
  func text(_ text: String)
}

public extension ScreenInputSink {
  func text(_ text: String) {}
}

/// B1: how text is typed: runs of at most 20 UTF-16 units (one CGEvent's
/// limit, never splitting a surrogate pair), with a line break as Return.
public enum ScreenTextTyping {
  public enum Piece: Equatable { case unicode(String), returnKey }

  /// CGEvent carries at most 20 UTF-16 units per key event; a character is
  /// never split, and line breaks become Return.
  public static let maxUnits = 20

  public static func pieces(_ text: String) -> [Piece] {
    var out: [Piece] = []
    var run = ""
    var units = 0
    func flush() {
      if !run.isEmpty { out.append(.unicode(run)) }
      run = ""
      units = 0
    }
    for ch in text {
      if ch == "\n" || ch == "\r" || ch == "\r\n" {
        flush()
        out.append(.returnKey)
        continue
      }
      let n = ch.utf16.count
      if units + n > maxUnits { flush() }
      run.append(ch)
      units += n
    }
    flush()
    return out
  }
}

/// One client connection on the host: Hello with the token first, then video
/// out and input in (docs/screen-protocol.md).
public final class ScreenHostSession {
  private let source: ScreenFrameSource
  private let sink: ScreenInputSink
  private let authorize: (String) -> ScreenHostByeReason?
  private let transport: (Data, @escaping () -> Void) -> Void
  private let rate: ScreenRateController
  private var inFlight = 0
  private let queue = DispatchQueue(label: "shinphony.screen-host.session")
  private let reader: ScreenHostReader = {
    let r = ScreenHostReader()
    r.maxPayload = ScreenHostMessage.maxPreAuthPayload
    return r
  }()
  private var encoder: ScreenVideoEncoder?
  private let cursor: ScreenCursorSource?
  /// A4: the focused text caret while the phone's keyboard is up.
  private let caret: ScreenCaretSource?
  private var caretWatch = false
  private var caretTimer: DispatchSourceTimer?
  private var lastCaret: ScreenHostMessage?
  private var lastClick: (Int, Int)?
  private var pointerButtons = 0
  private var cursorTimer: DispatchSourceTimer?
  private var cursorTicks = 0
  private var lastCursor: ScreenHostMessage?
  private var lastShape: UInt32?
  private var sentShapes: Set<UInt32> = []
  /// The newest picture and a counter of pictures, for the refine keyframe.
  private var latest: CVPixelBuffer?
  private var pictures = 0
  private var lastEncodedMicros: UInt64 = 0
  /// Seconds the capture may take to start before the session gives up.
  public var captureStartTimeout: TimeInterval = 10
  /// How long the picture must stay still before the refine keyframe.
  public var refineDelay: TimeInterval = 0.3
  private var videoSize = (width: 0, height: 0)
  /// What the encoder takes: the whole picture, or the zoomed region.
  private var encoderSize = (width: 0, height: 0)
  private var region: (Int, Int, Int, Int)?
  /// The last picture offered: ScreenCaptureKit reports a frame for a change
  /// anywhere on the display, so an identical picture is skipped.
  private var previous: CVPixelBuffer?
  /// Rows changed since the last refine (a refine needs at least 2 % of them),
  /// when it went out (at most one every 2 s), and the client's preset (none in
  /// Data saver). After a region change the new encoder's first still picture
  /// is refined at once, also in Data saver ([regionRefine]).
  private var changedRows: [Bool] = []
  private var changedCount = 0
  private var lastRefine: Date?
  private var regionRefine = false
  private var preset: UInt8 = 0
  static let refineMinRowShare = 0.02
  static let refineInterval: TimeInterval = 2

  /// On the session queue: [rows] changed (nil = the whole picture).
  private func markChanged(_ rows: [Int]?) {
    if changedRows.count != encoderSize.height {
      changedRows = Array(repeating: false, count: encoderSize.height)
      changedCount = 0
    }
    for y in rows ?? Array(0..<changedRows.count) where y < changedRows.count && !changedRows[y] {
      changedRows[y] = true
      changedCount += 1
    }
  }
  private var framesSent: UInt32 = 0, refinesSent: UInt32 = 0, videoBytes: UInt64 = 0
  private var lastStats: ScreenHostStats?
  private var rttMillis = 0
  private var lastTiming = Date.distantPast
  private var encodeSum = 0, encodeCount = 0, queueSum = 0, queueCount = 0
  private static func nowMicros() -> UInt64 { DispatchTime.now().uptimeNanoseconds / 1000 }
  /// What the client asked for (Hello, then Settings); capture generations.
  private var request = (width: 0, height: 0)
  private var capture = 0, encoderGeneration = 0
  private var paused = false
  private var statsTimer: DispatchSourceTimer?
  private var authenticated = false
  private var closed = false

  /// True while the system swallows injected input (on the Mac: Secure
  /// Input); polled every [inputBlockedInterval] once the client is accepted.
  public var inputBlockedProbe: (() -> Bool)?
  public var inputBlockedInterval: TimeInterval = 0.5
  private var inputBlockedTimer: DispatchSourceTimer?
  private var inputBlockedReported = false

  /// On the session queue: 0x8C on change, never 0 first, not while the
  /// desktop is not active (DesktopState covers that).
  private func checkInputBlocked() {
    guard authenticated, !closed, desktop == .active, let probe = inputBlockedProbe else { return }
    let blocked = probe()
    guard blocked != inputBlockedReported else { return }
    inputBlockedReported = blocked
    send(ScreenHostMessage.inputBlocked(blocked).encoded())
  }

  private func startInputBlockedPolling() {
    guard inputBlockedProbe != nil, inputBlockedTimer == nil else { return }
    let timer = DispatchSource.makeTimerSource(queue: queue)
    timer.schedule(deadline: .now(), repeating: inputBlockedInterval)
    timer.setEventHandler { [weak self] in self?.checkInputBlocked() }
    timer.resume()
    inputBlockedTimer = timer
  }

  /// Seconds the desktop may stay not active before the session ends.
  public var lockedTimeout: TimeInterval = 600
  private var desktop = ScreenHostDesktopState.active
  private var lockGeneration = 0
  /// Capture runs while the client has not paused and the desktop is active.
  private var capturing: Bool { !paused && desktop == .active }

  /// The Mac was locked, switched to another user or came back (0x8E).
  public func setDesktop(_ state: ScreenHostDesktopState) {
    queue.async { [self] in applyDesktop(state) }
  }

  /// On the session queue: no frames and no input while not active; back to
  /// active, DesktopState 0 then a keyframe; Bye after [lockedTimeout].
  private func applyDesktop(_ state: ScreenHostDesktopState) {
    guard state != desktop, !closed else { return }
    let wasActive = desktop == .active
    desktop = state
    guard authenticated else { return }
    send(ScreenHostMessage.desktopState(state).encoded())
    if state == .active {
      lockGeneration += 1
      encoder?.requestKeyframe()
      if !paused { startCapture() }
    } else if wasActive {
      if !paused { stopCapture() }
      startLockTimer()
    }
  }

  private func startLockTimer() {
    lockGeneration += 1
    let generation = lockGeneration
    queue.asyncAfter(deadline: .now() + lockedTimeout) { [weak self] in
      guard let self, generation == self.lockGeneration, self.desktop != .active else { return }
      self.bye(.hostStopped, "locked")
    }
  }

  /// On the session queue: capture stops; the next start begins afresh.
  private func stopCapture() {
    capture += 1
    previous = nil
    source.stop()
    latest = nil
    pictures += 1
  }

  /// Called once when the session ends (bye sent or input closed).
  public var onClose: (() -> Void)?

  /// [authorize] returns nil to accept the token, else why it is refused.
  /// [send] hands bytes to the transport and calls its completion once the
  /// transport has taken them off its queue; frames are paced on that.
  public init(source: ScreenFrameSource, sink: ScreenInputSink,
              authorize: @escaping (String) -> ScreenHostByeReason?,
              rate: ScreenRateController = ScreenRateController(),
              cursor: ScreenCursorSource? = nil,
              caret: ScreenCaretSource? = nil,
              send: @escaping (Data, @escaping () -> Void) -> Void) {
    self.source = source
    self.sink = sink
    self.authorize = authorize
    self.rate = rate
    self.cursor = cursor
    self.caret = caret
    self.transport = send
  }

  /// A transport that takes bytes at once (tests, in-process loopback).
  public convenience init(source: ScreenFrameSource, sink: ScreenInputSink,
                          authorize: @escaping (String) -> ScreenHostByeReason?,
                          cursor: ScreenCursorSource? = nil,
                          send: @escaping (Data) -> Void) {
    self.init(source: source, sink: sink, authorize: authorize, cursor: cursor,
              send: { data, done in send(data); done() })
  }

  /// On the session queue.
  private func send(_ data: Data) {
    inFlight += data.count
    let count = data.count
    transport(data) { [weak self] in self?.queue.async { self?.inFlight -= count } }
  }

  public func receive(_ data: Data) {
    queue.async { [self] in
      guard !closed else { return }
      do {
        for message in try reader.feed(data) { handle(message) }
      } catch {
        bye(.protocolError, "malformed message")
      }
    }
  }

  public func sendClipboard(_ text: String) {
    queue.async { [self] in
      if authenticated, !closed, desktop == .active { send(ScreenHostMessage.hostClipboard(text).encoded()) }
    }
  }

  public func close() {
    queue.async { [self] in finish() }
  }

  /// Ends the session telling the client why.
  public func stop(_ reason: ScreenHostByeReason, _ detail: String) {
    queue.async { [self] in bye(reason, detail) }
  }

  private func handle(_ message: ScreenHostMessage) {
    guard authenticated else {
      guard case let .hello(version, token, maxWidth, maxHeight) = message else {
        return bye(.protocolError, "hello expected")
      }
      guard version == ScreenHostMessage.version else { return bye(.protocolError, "version \(version)") }
      if let refused = authorize(token) {
        return bye(refused, refused == .busy ? "another viewer is connected" : "bad token")
      }
      authenticated = true
      send(ScreenHostMessage.accepted.encoded())
      reader.maxPayload = ScreenHostMessage.maxPayload
      startInputBlockedPolling()
      if desktop != .active {
        send(ScreenHostMessage.desktopState(desktop).encoded())
        startLockTimer()
      }
      startVideo(maxWidth: Int(maxWidth), maxHeight: Int(maxHeight))
      return
    }
    if desktop != .active {
      switch message {
      case .pointer, .scroll, .key, .clipboard, .text, .caretWatch, .regionRequest, .keyframeRequest: return
      default: break
      }
    }
    switch message {
    case let .pointer(x, y, buttons):
      if buttons & 1 != 0 && pointerButtons & 1 == 0 { lastClick = (Int(x), Int(y)) }
      pointerButtons = Int(buttons)
      sink.pointer(x: Int(x), y: Int(y), buttons: Int(buttons))
    case let .caretWatch(on):
      setCaretWatch(on)
    case let .scroll(x, y, dx, dy): sink.scroll(x: Int(x), y: Int(y), dx: Int(dx), dy: Int(dy))
    case let .key(keysym, down): sink.key(keysym: keysym, down: down)
    case let .clipboard(text): sink.clipboard(text)
    case let .text(text):
      for piece in ScreenTextTyping.pieces(text) {
        switch piece {
        case let .unicode(run): sink.text(run)
        case .returnKey:
          sink.key(keysym: 0xff0d, down: true)
          sink.key(keysym: 0xff0d, down: false)
        }
      }
    case .keyframeRequest: encoder?.requestKeyframe()
    case let .settings(p, bps, fps, w, h):
      preset = p
      apply(maxBitsPerSecond: Int(bps), maxFps: Int(fps), maxWidth: Int(w), maxHeight: Int(h))
    case let .network(rtt):
      rttMillis = Int(rtt)
      rate.setRoundTrip(millis: Int(rtt))
    case let .regionRequest(x, y, w, h):
      setRegion(x: Int(x), y: Int(y), width: Int(w), height: Int(h))
    case .pause: pause()
    case .resume: resume()
    case let .ping(t): send(ScreenHostMessage.pong(t).encoded())
    default: break
    }
  }

  private func startVideo(maxWidth: Int, maxHeight: Int) {
    request = (maxWidth, maxHeight)
    if capturing { startCapture() }
  }

  /// On the session queue: (re)starts capture at [request] off the session
  /// queue (ScreenCaptureKit can take long or, while macOS waits on the user,
  /// not finish); gives up after [captureStartTimeout] with
  /// Bye(permissionMissing) so the host is free.
  private func startCapture() {
    capture += 1
    let generation = capture
    var started = false
    let source = self.source
    let request = self.request
    queue.asyncAfter(deadline: .now() + captureStartTimeout) { [weak self] in
      guard let self, !started, generation == self.capture, !self.closed, self.capturing else { return }
      self.bye(.permissionMissing, "screen capture did not start")
    }
    DispatchQueue.global(qos: .userInitiated).async { [weak self] in
      let result = Result {
        try source.start(maxWidth: request.width, maxHeight: request.height) { [weak self] buffer, micros in
          self?.queue.async {
            guard let self, !self.closed, self.capturing, generation == self.capture, self.encoder != nil else { return }
            self.offer(buffer, captureMicros: micros)
          }
        }
      }
      guard let self else { if case .success = result { source.stop() }; return }
      self.queue.async {
        guard generation == self.capture else { return }
        guard !self.closed, self.capturing else { if case .success = result { source.stop() }; return }
        started = true
        switch result {
        case let .success(size): self.captureStarted(size)
        case .failure: self.bye(.permissionMissing, "screen capture unavailable")
        }
      }
    }
  }

  /// On the session queue: capture runs at [size]. A new size gets a new
  /// encoder and a new Welcome; the same size a keyframe.
  private func captureStarted(_ size: (width: Int, height: Int)) {
    latest = nil
    pictures += 1
    let hadRegion = region != nil
    region = nil
    if let encoder, size == videoSize, encoderSize == size {
      encoder.requestKeyframe()
      if hadRegion { send(ScreenHostMessage.region(x: 0, y: 0, width: 0, height: 0).encoded()) }
      return
    }
    let resized = size != videoSize
    guard makeEncoder(size) else { return }
    videoSize = size
    if resized {
      send(ScreenHostMessage.welcome(version: ScreenHostMessage.version, width: UInt16(size.width),
                                     height: UInt16(size.height), codec: encoder!.codec).encoded())
    } else if hadRegion {
      send(ScreenHostMessage.region(x: 0, y: 0, width: 0, height: 0).encoded())
    }
    sendStatsIfChanged()
    startCursorPolling()
    guard statsTimer == nil else { return }
    let timer = DispatchSource.makeTimerSource(queue: queue)
    timer.schedule(deadline: .now() + 1, repeating: 1)
    timer.setEventHandler { [weak self] in self?.sendStatsIfChanged() }
    timer.resume()
    statsTimer = timer
  }

  /// On the session queue: a new encoder at [size] (the old one's output is
  /// ignored from now on); false after a Bye.
  @discardableResult
  private func makeEncoder(_ size: (width: Int, height: Int)) -> Bool {
    encoder?.close()
    encoderGeneration += 1
    let current = encoderGeneration
    do {
      let encoder = try ScreenVideoEncoder(width: size.width, height: size.height) { [weak self] out in
        self?.queue.async {
          guard let self, current == self.encoderGeneration else { return }
          self.deliver(out)
        }
      }
      self.encoder = encoder
      encoderSize = size
      previous = nil
      encoder.setBitrate(rate.bitsPerSecond)
      return true
    } catch {
      bye(.permissionMissing, "screen capture unavailable")
      return false
    }
  }

  /// On the session queue: capture only the zoomed part (full-picture pixels)
  /// at the display's native density, capped by the client's size; width 0 =
  /// the whole picture again. Input and cursor stay in full-picture pixels.
  private func setRegion(x: Int, y: Int, width: Int, height: Int) {
    guard encoder != nil, capturing, videoSize.width > 0 else { return }
    if width == 0 {
      guard region != nil else { return }
      region = nil
      do { try source.updateRegion(nil, width: videoSize.width, height: videoSize.height) } catch { return }
      guard makeEncoder(videoSize) else { return }
      regionRefine = true
      send(ScreenHostMessage.region(x: 0, y: 0, width: 0, height: 0).encoded())
      return
    }
    let fw = Double(videoSize.width), fh = Double(videoSize.height)
    let rx = max(0, min(Double(x), fw - 2)), ry = max(0, min(Double(y), fh - 2))
    let rw = max(2, min(Double(width), fw - rx)), rh = max(2, min(Double(height), fh - ry))
    let native = source.nativeWidth > 0 ? Double(source.nativeWidth) / fw : 1
    let capW = Double(request.width > 0 ? request.width : 3840)
    let capH = Double(request.height > 0 ? request.height : 3840)
    let scale = min(native, capW / rw, capH / rh, 3840 / rw)
    let out = (width: max(2, Int(rw * scale) & ~1), height: max(2, Int(rh * scale) & ~1))
    let unit = CGRect(x: rx / fw, y: ry / fh, width: rw / fw, height: rh / fh)
    do { try source.updateRegion(unit, width: out.width, height: out.height) } catch { return }
    region = (Int(rx), Int(ry), Int(rw), Int(rh))
    latest = nil
    pictures += 1
    guard makeEncoder(out) else { return }
    regionRefine = true
    send(ScreenHostMessage.region(x: UInt16(rx), y: UInt16(ry), width: UInt16(rw), height: UInt16(rh)).encoded())
  }

  private func apply(maxBitsPerSecond: Int, maxFps: Int, maxWidth: Int, maxHeight: Int) {
    rate.configure(maxBitsPerSecond: maxBitsPerSecond, maxFps: maxFps)
    encoder?.setBitrate(rate.bitsPerSecond)
    guard (maxWidth, maxHeight) != request else { return }
    request = (maxWidth, maxHeight)
    guard capturing else { return }
    source.stop()
    startCapture()
  }

  private func pause() {
    guard !paused else { return }
    let wasCapturing = capturing
    paused = true
    if wasCapturing { stopCapture() }
  }

  private func resume() {
    guard paused else { return }
    paused = false
    if capturing { startCapture() }
  }

  /// On the session queue: encode [buffer] unless the rate says skip it.
  private func offer(_ buffer: CVPixelBuffer, captureMicros: UInt64) {
    guard let encoder, CVPixelBufferGetWidth(buffer) == encoderSize.width,
          CVPixelBufferGetHeight(buffer) == encoderSize.height else { return }
    if let previous {
      let rows = ScreenPixels.changedRows(previous, buffer)
      if rows.isEmpty { return }
      markChanged(rows)
    } else {
      markChanged(nil)
    }
    previous = buffer
    let before = rate.bitsPerSecond
    let admitted = rate.admit(atMicros: captureMicros, inFlightBytes: inFlight)
    if rate.bitsPerSecond != before { encoder.setBitrate(rate.bitsPerSecond) }
    if admitted {
      lastEncodedMicros = max(captureMicros, lastEncodedMicros + 1)
      encoder.encode(buffer, captureMicros: lastEncodedMicros)
    }
    latest = buffer
    pictures += 1
    scheduleRefine(pictures)
  }

  private func scheduleRefine(_ picture: Int) {
    queue.asyncAfter(deadline: .now() + refineDelay) { [weak self] in self?.refine(picture) }
  }

  /// On the session queue: the picture [picture] is still the newest, so send
  /// it once more as a sharp keyframe (waits while the link is behind). The
  /// first one after a region change skips the 2 s interval and Data saver.
  private func refine(_ picture: Int) {
    guard !closed, picture == pictures, let buffer = latest, let encoder else { return }
    guard preset != 2 || regionRefine else { latest = nil; return }
    guard !changedRows.isEmpty,
          Double(changedCount) / Double(changedRows.count) >= Self.refineMinRowShare
    else { latest = nil; return }
    if !regionRefine, let lastRefine {
      let wait = Self.refineInterval - Date().timeIntervalSince(lastRefine)
      if wait > 0 {
        queue.asyncAfter(deadline: .now() + wait) { [weak self] in self?.refine(picture) }
        return
      }
    }
    guard inFlight <= rate.budgetBytes else { return scheduleRefine(picture) }
    lastRefine = Date()
    regionRefine = false
    changedRows = Array(repeating: false, count: changedRows.count)
    changedCount = 0
    latest = nil
    lastEncodedMicros += 1
    refinesSent &+= 1
    encoder.encode(buffer, captureMicros: lastEncodedMicros, refine: true)
  }

  /// On the session queue: poll the caret at 10 Hz while watched.
  private func setCaretWatch(_ on: Bool) {
    #if os(macOS)
    screenHostLog.info("caret watch \(on ? "on" : "off", privacy: .public), source \(self.caret == nil ? "none" : "set", privacy: .public)")
    #endif
    caretWatch = on
    caretTimer?.cancel()
    caretTimer = nil
    lastCaret = nil
    guard on else { return }
    let timer = DispatchSource.makeTimerSource(queue: queue)
    timer.schedule(deadline: .now(), repeating: 0.1)
    timer.setEventHandler { [weak self] in self?.pollCaret() }
    timer.resume()
    caretTimer = timer
  }

  /// On the session queue: Caret when it moved (Accessibility, else the
  /// last click), in full-picture pixels.
  private func pollCaret() {
    guard caretWatch, !closed, capturing, videoSize.width > 0 else { return }
    let message: ScreenHostMessage
    let frame = source.displayFrame
    if let r = caret?.caretRect(), frame.width > 0, frame.height > 0 {
      let sx = Double(videoSize.width) / frame.width, sy = Double(videoSize.height) / frame.height
      func px(_ v: Double) -> UInt16 { UInt16(clamping: max(0, Int(v))) }
      message = .caret(x: px((r.minX - frame.minX) * sx), y: px((r.minY - frame.minY) * sy),
                       width: max(1, px(r.width * sx)), height: max(1, px(r.height * sy)), source: 1)
    } else if let (x, y) = lastClick {
      message = .caret(x: UInt16(clamping: max(0, x - 1)), y: UInt16(clamping: max(0, y - 8)), width: 2,
                       height: 16, source: 2)
    } else {
      return
    }
    guard message != lastCaret else { return }
    lastCaret = message
    send(message.encoded())
  }

  /// On the session queue: 60 Hz pointer polling while the session runs.
  private func startCursorPolling() {
    guard cursor != nil, cursorTimer == nil else { return }
    let timer = DispatchSource.makeTimerSource(queue: queue)
    timer.schedule(deadline: .now(), repeating: 1.0 / 60)
    timer.setEventHandler { [weak self] in self?.pollCursor() }
    timer.resume()
    cursorTimer = timer
  }

  /// On the session queue: Cursor when the pointer moved (video pixels);
  /// every 100 ms the shape, as an image the first time and by id after.
  private func pollCursor() {
    guard let cursor, !closed, capturing, encoder != nil else { return }
    let frame = source.displayFrame
    guard frame.width > 0, frame.height > 0, videoSize.width > 0 else { return }
    let sx = Double(videoSize.width) / frame.width, sy = Double(videoSize.height) / frame.height
    if cursorTicks % 6 == 0, let shape = cursor.shape(), shape.id != lastShape {
      lastShape = shape.id
      if sentShapes.contains(shape.id) {
        send(ScreenHostMessage.cursorShape(id: shape.id).encoded())
      } else {
        sentShapes.insert(shape.id)
        func px(_ v: Double, _ scale: Double) -> UInt16 { UInt16(clamping: Int(v * scale)) }
        send(ScreenHostMessage.cursorImage(
          id: shape.id, hotX: px(shape.hotX, sx), hotY: px(shape.hotY, sy),
          width: max(1, px(shape.width, sx)), height: max(1, px(shape.height, sy)), png: shape.png).encoded())
      }
    }
    cursorTicks += 1
    guard let p = cursor.location() else { return }
    let message: ScreenHostMessage
    if frame.contains(p) {
      let x = min(videoSize.width - 1, max(0, Int((p.x - frame.minX) * sx)))
      let y = min(videoSize.height - 1, max(0, Int((p.y - frame.minY) * sy)))
      message = .cursor(x: UInt16(x), y: UInt16(y), visible: true)
    } else {
      message = .cursor(x: 0, y: 0, visible: false)
    }
    guard message != lastCursor else { return }
    lastCursor = message
    send(message.encoded())
  }

  /// On the session queue: Stats when anything changed since the last ones.
  /// On the session queue: averages since the last Timing, when frames went out.
  private func sendTiming() {
    guard let encoder, !paused else { return }
    let now = Date()
    guard encodeCount > 0 || now.timeIntervalSince(lastTiming) >= 1.95 else { return }
    lastTiming = now
    let encode = encodeCount > 0 ? encodeSum / encodeCount : 0, queued = queueCount > 0 ? queueSum / queueCount : 0
    encodeSum = 0; encodeCount = 0; queueSum = 0; queueCount = 0
    send(ScreenHostMessage.timing(
      captureToEncodedMicros: UInt32(clamping: encode), encodedToSentMicros: UInt32(clamping: queued),
      rttMillis: UInt16(clamping: rttMillis), lowLatency: encoder.lowLatency, framesSent: framesSent,
      pictures: UInt32(truncatingIfNeeded: pictures)).encoded())
  }

  private func sendStatsIfChanged() {
    guard !closed, authenticated else { return }
    sendTiming()
    let stats = ScreenHostStats(
      targetBitsPerSecond: UInt32(clamping: rate.bitsPerSecond), width: UInt16(clamping: videoSize.width),
      height: UInt16(clamping: videoSize.height), refineMaxQP: UInt8(ScreenVideoEncoder.refineMaxQP),
      frames: framesSent, refines: refinesSent, bytes: videoBytes)
    guard stats != lastStats else { return }
    lastStats = stats
    send(ScreenHostMessage.stats(stats).encoded())
  }

  private func deliver(_ out: ScreenVideoEncoder.Output) {
    guard !closed, let encoder else { return }
    if let sets = out.parameterSets {
      send(ScreenHostMessage.videoFormat(codec: encoder.codec, parameterSets: sets).encoded())
    }
    let frame = ScreenHostMessage.videoFrame(captureMicros: out.captureMicros, keyframe: out.keyframe, data: out.data)
      .encoded()
    framesSent &+= 1
    videoBytes &+= UInt64(frame.count)
    let now = Self.nowMicros()
    if now > out.captureMicros { encodeSum += Int(now - out.captureMicros); encodeCount += 1 }
    inFlight += frame.count
    let count = frame.count
    transport(frame) { [weak self] in
      let sent = Self.nowMicros()
      self?.queue.async {
        guard let self else { return }
        self.inFlight -= count
        self.queueSum += Int(sent &- now); self.queueCount += 1
      }
    }
  }

  private func bye(_ reason: ScreenHostByeReason, _ detail: String) {
    guard !closed else { return }
    send(ScreenHostMessage.bye(reason: reason, detail: detail).encoded())
    finish()
  }

  private func finish() {
    guard !closed else { return }
    closed = true
    if authenticated && capturing { source.stop() }
    encoder?.close()
    encoder = nil
    latest = nil
    statsTimer?.cancel()
    statsTimer = nil
    inputBlockedTimer?.cancel()
    inputBlockedTimer = nil
    cursorTimer?.cancel()
    cursorTimer = nil
    caretTimer?.cancel()
    caretTimer = nil
    onClose?()
  }
}

/// Exact picture comparison with memcmp per row (fast in any build).
enum ScreenPixels {
  /// Rows that differ (all rows when the sizes differ); empty = identical.
  static func changedRows(_ a: CVPixelBuffer, _ b: CVPixelBuffer) -> [Int] {
    let h = CVPixelBufferGetHeight(b)
    if a === b { return [] }
    let w = CVPixelBufferGetWidth(a)
    guard w == CVPixelBufferGetWidth(b), h == CVPixelBufferGetHeight(a),
          CVPixelBufferGetPixelFormatType(a) == CVPixelBufferGetPixelFormatType(b) else { return Array(0..<h) }
    CVPixelBufferLockBaseAddress(a, .readOnly)
    CVPixelBufferLockBaseAddress(b, .readOnly)
    defer {
      CVPixelBufferUnlockBaseAddress(a, .readOnly)
      CVPixelBufferUnlockBaseAddress(b, .readOnly)
    }
    guard let pa = CVPixelBufferGetBaseAddress(a), let pb = CVPixelBufferGetBaseAddress(b) else { return Array(0..<h) }
    let ra = CVPixelBufferGetBytesPerRow(a), rb = CVPixelBufferGetBytesPerRow(b)
    let rowBytes = min(ra, rb, w * 4)
    return (0..<h).filter { memcmp(pa + $0 * ra, pb + $0 * rb, rowBytes) != 0 }
  }
}
