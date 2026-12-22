import CoreImage
import CoreVideo
import Foundation
import ImageIO
import ShinphonyScreenHost
import UniformTypeIdentifiers

/// Where the time goes, averaged (µs): host capture→encoded, encoded→sent,
/// the client's RTT and decode time; whether low-latency rate control is on.
public struct ScreenHostTiming: Equatable, Sendable {
  public var captureToEncodedMicros: Int, encodedToSentMicros: Int, rttMillis: Int, decodeMicros: Int
  public var lowLatency: Bool
  /// Host totals: frames sent, changed pictures captured.
  public var framesSent: Int, pictures: Int
  public init(captureToEncodedMicros: Int, encodedToSentMicros: Int, rttMillis: Int, decodeMicros: Int,
              lowLatency: Bool, framesSent: Int = 0, pictures: Int = 0) {
    self.captureToEncodedMicros = captureToEncodedMicros; self.encodedToSentMicros = encodedToSentMicros
    self.rttMillis = rttMillis; self.decodeMicros = decodeMicros; self.lowLatency = lowLatency
    self.framesSent = framesSent; self.pictures = pictures
  }
}

public protocol ScreenHostClientDelegate: AnyObject {
  /// Bytes for the transport (the SSH forward).
  func screenHostClient(_ client: ScreenHostClientSession, output data: Data)
  /// "connecting", "connected" or "disconnected" (with a short reason).
  func screenHostClient(_ client: ScreenHostClientSession, status: String, message: String?)
  func screenHostClient(_ client: ScreenHostClientSession, resizedTo width: Int, height: Int)
  /// A decoded frame reached the texture buffer.
  func screenHostClient(_ client: ScreenHostClientSession, frameAtMicros: Int64)
  func screenHostClient(_ client: ScreenHostClientSession, probe argb: UInt32, atMicros: Int64)
  func screenHostClient(_ client: ScreenHostClientSession, clipboard text: String)
  /// The connect step now being waited on: `welcome`, then `firstFrame`.
  func screenHostClient(_ client: ScreenHostClientSession, stage: String)
  /// What the host reports about its encoder (bench sheet).
  func screenHostClient(_ client: ScreenHostClientSession, stats: ScreenHostStats)
  /// Host timing plus this client's RTT and decode time (bench sheet).
  func screenHostClient(_ client: ScreenHostClientSession, timing: ScreenHostTiming)
  /// The frames now show this part of the picture (full-picture pixels;
  /// width 0 = whole); told just before the first such frame.
  func screenHostClient(_ client: ScreenHostClientSession, regionX x: Int, y: Int, width: Int, height: Int)
  /// The Mac's text caret (full-picture pixels); [source] 1 Accessibility, 2 last click.
  func screenHostClient(_ client: ScreenHostClientSession, caretX x: Int, y: Int, width: Int, height: Int,
                        source: Int)
  /// The Mac pointer in video pixels.
  func screenHostClient(_ client: ScreenHostClientSession, cursorX x: Int, y: Int, visible: Bool)
  /// The Mac pointer's shape (also for a shape repeated by id): PNG, hotspot
  /// and size in video pixels.
  func screenHostClient(_ client: ScreenHostClientSession, cursorImage png: Data, hotX: Int, hotY: Int,
                        width: Int, height: Int)
}

public extension ScreenHostClientDelegate {
  func screenHostClient(_ client: ScreenHostClientSession, stage: String) {}
  func screenHostClient(_ client: ScreenHostClientSession, stats: ScreenHostStats) {}
  func screenHostClient(_ client: ScreenHostClientSession, timing: ScreenHostTiming) {}
  func screenHostClient(_ client: ScreenHostClientSession, regionX x: Int, y: Int, width: Int, height: Int) {}
  func screenHostClient(_ client: ScreenHostClientSession, caretX x: Int, y: Int, width: Int, height: Int,
                        source: Int) {}
  func screenHostClient(_ client: ScreenHostClientSession, cursorX x: Int, y: Int, visible: Bool) {}
  func screenHostClient(_ client: ScreenHostClientSession, cursorImage png: Data, hotX: Int, hotY: Int,
                        width: Int, height: Int) {}
}

/// Engine C client: Hello with the token, then decode video into the texture
/// buffer; input goes out as protocol messages (docs/screen-protocol.md).
public final class ScreenHostClientSession {
  public weak var delegate: ScreenHostClientDelegate?

  private let token: String
  private let maxWidth: Int, maxHeight: Int
  private let queue = DispatchQueue(label: "shinphony.screen-host.client")
  private let reader = ScreenHostReader()
  private let decoder = ScreenVideoDecoder()
  private let lock = NSLock()
  private var pixelBuffer: CVPixelBuffer?
  private var probe: (x: Int, y: Int)?
  private var connected = false
  private var closed = false
  private var waitingForKeyframe = true
  private var lastButtons = 0

  /// [helloSent]: the handoff port scan already sent Hello on this connection.
  public init(token: String, maxWidth: Int = 0, maxHeight: Int = 0, helloSent: Bool = false) {
    self.helloSent = helloSent
    self.token = token
    self.maxWidth = maxWidth
    self.maxHeight = maxHeight
  }

  private let helloSent: Bool
  /// Seconds between Pings once connected (the RTT goes to the host).
  public var pingInterval: TimeInterval = 1
  private var pingTimer: DispatchSourceTimer?
  /// Region told by the host, applied with the next decoded frame; the one in
  /// effect; the last whole picture behind it.
  private var pendingRegion: (Int, Int, Int, Int)?
  private var activeRegion = false
  private var backdrop: CVPixelBuffer?
  /// While paused the link stays silent: no pings either.
  private var paused = false
  private var rttMillis = 0
  private var decodeSum = 0, decodeCount = 0
  private static func nowMicros() -> UInt64 { DispatchTime.now().uptimeNanoseconds / 1000 }
  /// Cursor shapes by id, so a repeated shape costs the host only its id.
  private var cursorShapes: [UInt32: (Data, Int, Int, Int, Int)] = [:]

  public func start() {
    delegate?.screenHostClient(self, status: "connecting", message: nil)
    delegate?.screenHostClient(self, stage: "welcome")
    if helloSent { return }
    write(.hello(version: ScreenHostMessage.version, token: token, maxWidth: UInt16(clamping: maxWidth),
                 maxHeight: UInt16(clamping: maxHeight)))
  }

  public func input(_ data: Data) {
    queue.async { [self] in
      guard !isClosed else { return }
      do {
        for message in try reader.feed(data) { handle(message) }
      } catch {
        end("Disconnected")
      }
    }
  }

  public func inputClosed() {
    queue.async { [self] in end(connected ? "Disconnected" : "Screen host not reachable") }
  }

  // MARK: Input out

  public func pointer(x: Int, y: Int, buttons: Int) {
    write(.pointer(x: UInt16(clamping: x), y: UInt16(clamping: y), buttons: UInt8(truncatingIfNeeded: buttons)))
  }

  public func scroll(x: Int, y: Int, dx: Int, dy: Int) {
    write(.scroll(x: UInt16(clamping: x), y: UInt16(clamping: y), dx: Int16(clamping: dx), dy: Int16(clamping: dy)))
  }

  public func key(_ keysym: UInt32, down: Bool) { write(.key(keysym: keysym, down: down)) }

  public func sendClipboard(_ text: String) { write(.clipboard(text)) }

  /// B1: committed text to type on the Mac as Unicode.
  public func sendText(_ text: String) { write(.text(text)) }

  /// Quality limits for the host (0 = host default / no size limit).
  public func sendSettings(preset: Int, maxBitsPerSecond: Int, maxFps: Int, maxWidth: Int, maxHeight: Int) {
    write(.settings(preset: UInt8(clamping: preset), maxBitsPerSecond: UInt32(clamping: maxBitsPerSecond),
                    maxFps: UInt8(clamping: maxFps), maxWidth: UInt16(clamping: maxWidth),
                    maxHeight: UInt16(clamping: maxHeight)))
  }

  /// The viewer is hidden (app in the background, screen locked, covered).
  /// Zoomed in: ask for this part of the picture (width 0 = whole).
  public func requestRegion(x: Int, y: Int, width: Int, height: Int) {
    write(.regionRequest(x: UInt16(clamping: x), y: UInt16(clamping: y), width: UInt16(clamping: width),
                         height: UInt16(clamping: height)))
  }

  /// The keyboard is up (on) or down: the host reports the caret meanwhile.
  public func setCaretWatch(_ on: Bool) { write(.caretWatch(on)) }

  /// The last whole picture, shown behind the region while zoomed.
  public func copyBackdropBuffer() -> CVPixelBuffer? {
    lock.lock(); defer { lock.unlock() }
    return backdrop
  }

  public func pause() {
    queue.async { [self] in paused = true }
    write(.pause)
  }

  public func resume() {
    queue.async { [self] in paused = false }
    write(.resume)
  }

  public func setProbe(x: Int, y: Int) {
    lock.lock(); probe = (x, y); lock.unlock()
  }

  // MARK: Output

  public func copyPixelBuffer() -> CVPixelBuffer? {
    lock.lock(); defer { lock.unlock() }
    return pixelBuffer
  }

  public func snapshotPNG() -> Data? {
    guard let buffer = copyPixelBuffer() else { return nil }
    let image = CIImage(cvPixelBuffer: buffer)
    guard let cg = CIContext().createCGImage(image, from: image.extent) else { return nil }
    let data = NSMutableData()
    guard let dest = CGImageDestinationCreateWithData(data, UTType.png.identifier as CFString, 1, nil)
    else { return nil }
    CGImageDestinationAddImage(dest, cg, nil)
    return CGImageDestinationFinalize(dest) ? data as Data : nil
  }

  public func close() {
    lock.lock()
    let wasClosed = closed
    closed = true
    lock.unlock()
    guard !wasClosed else { return }
    queue.async { self.decoder.invalidate() }
  }

  // MARK: Private

  private var isClosed: Bool {
    lock.lock(); defer { lock.unlock() }
    return closed
  }

  private func write(_ message: ScreenHostMessage) {
    guard !isClosed else { return }
    delegate?.screenHostClient(self, output: message.encoded())
  }

  private func handle(_ message: ScreenHostMessage) {
    switch message {
    case let .welcome(_, width, height, _):
      if !connected {
        connected = true
        delegate?.screenHostClient(self, stage: "firstFrame")
        delegate?.screenHostClient(self, status: "connected", message: nil)
        startPinging()
      }
      delegate?.screenHostClient(self, resizedTo: Int(width), height: Int(height))
    case let .videoFormat(codec, sets):
      do {
        try decoder.configure(codec: codec, parameterSets: sets)
        waitingForKeyframe = true
      } catch {
        write(.keyframeRequest)
      }
    case let .videoFrame(_, keyframe, data), let .videoFrameSeq(_, keyframe, _, data):
      if waitingForKeyframe && !keyframe { return }
      let decodeStart = Self.nowMicros()
      let decoded = decoder.decode(data)
      decodeSum += Int(Self.nowMicros() &- decodeStart)
      decodeCount += 1
      guard let image = decoded else {
        waitingForKeyframe = true
        write(.keyframeRequest)
        return
      }
      waitingForKeyframe = false
      frameDecoded(image)
    case let .hostClipboard(text):
      delegate?.screenHostClient(self, clipboard: text)
    case let .stats(stats):
      delegate?.screenHostClient(self, stats: stats)
    case let .region(x, y, w, h):
      pendingRegion = (Int(x), Int(y), Int(w), Int(h))
    case let .caret(x, y, w, h, source):
      delegate?.screenHostClient(self, caretX: Int(x), y: Int(y), width: Int(w), height: Int(h),
                                 source: Int(source))
    case let .pong(sent):
      let rtt = max(1, Int((Self.nowMicros() &- sent) / 1000))
      rttMillis = rtt
      write(.network(rttMillis: UInt16(clamping: rtt)))
    case let .timing(encode, queued, rtt, lowLatency, framesSent, pictures):
      let decode = decodeCount > 0 ? decodeSum / decodeCount : 0
      decodeSum = 0; decodeCount = 0
      delegate?.screenHostClient(self, timing: ScreenHostTiming(
        captureToEncodedMicros: Int(encode), encodedToSentMicros: Int(queued), rttMillis: Int(rtt),
        decodeMicros: decode, lowLatency: lowLatency, framesSent: Int(framesSent), pictures: Int(pictures)))
    case let .cursor(x, y, visible):
      delegate?.screenHostClient(self, cursorX: Int(x), y: Int(y), visible: visible)
    case let .cursorImage(id, hotX, hotY, width, height, png):
      cursorShapes[id] = (png, Int(hotX), Int(hotY), Int(width), Int(height))
      delegate?.screenHostClient(self, cursorImage: png, hotX: Int(hotX), hotY: Int(hotY),
                                 width: Int(width), height: Int(height))
    case let .cursorShape(id):
      guard let s = cursorShapes[id] else { return }
      delegate?.screenHostClient(self, cursorImage: s.0, hotX: s.1, hotY: s.2, width: s.3, height: s.4)
    case let .bye(reason, detail):
      end(Self.message(for: reason, detail: detail))
    default:
      break
    }
  }

  /// On the queue: Ping every [pingInterval] once connected.
  private func startPinging() {
    guard pingTimer == nil else { return }
    let timer = DispatchSource.makeTimerSource(queue: queue)
    timer.schedule(deadline: .now() + pingInterval, repeating: pingInterval)
    timer.setEventHandler { [weak self] in
      guard let self, !self.isClosed else { self?.pingTimer?.cancel(); return }
      if self.paused { return }
      self.write(.ping(Self.nowMicros()))
    }
    timer.resume()
    pingTimer = timer
  }

  private func frameDecoded(_ image: CVPixelBuffer) {
    let at = Int64(DispatchTime.now().uptimeNanoseconds / 1000)
    if let p = pendingRegion {
      pendingRegion = nil
      lock.lock()
      if p.2 > 0 && !activeRegion { backdrop = pixelBuffer }
      if p.2 == 0 { backdrop = nil }
      lock.unlock()
      activeRegion = p.2 > 0
      delegate?.screenHostClient(self, regionX: p.0, y: p.1, width: p.2, height: p.3)
    }
    lock.lock()
    pixelBuffer = image
    let probe = self.probe
    lock.unlock()
    delegate?.screenHostClient(self, frameAtMicros: at)
    if let probe, let argb = Self.pixel(image, x: probe.x, y: probe.y) {
      delegate?.screenHostClient(self, probe: argb, atMicros: at)
    }
  }

  private func end(_ message: String) {
    lock.lock()
    let wasClosed = closed
    closed = true
    lock.unlock()
    guard !wasClosed else { return }
    decoder.invalidate()
    delegate?.screenHostClient(self, status: "disconnected", message: message)
  }

  /// A rebuilt or updated app can make macOS ask on the Mac's screen before
  /// capture starts; the host then gives up with this detail.
  static func message(for reason: ScreenHostByeReason, detail: String) -> String {
    if reason == .permissionMissing && detail == "screen capture did not start" {
      return "Confirm screen recording on the Mac, then connect again"
    }
    return message(for: reason)
  }

  static func message(for reason: ScreenHostByeReason) -> String {
    switch reason {
    case .auth: "Sign-in failed"
    case .busy: "Screen host is busy"
    case .permissionMissing: "Screen Recording is not allowed on the Mac"
    case .hostStopped: "Screen host stopped"
    case .protocolError: "Disconnected"
    }
  }

  /// 0xAARRGGBB of one pixel of a BGRA buffer.
  static func pixel(_ buffer: CVPixelBuffer, x: Int, y: Int) -> UInt32? {
    guard x >= 0, y >= 0, x < CVPixelBufferGetWidth(buffer), y < CVPixelBufferGetHeight(buffer) else { return nil }
    CVPixelBufferLockBaseAddress(buffer, .readOnly)
    defer { CVPixelBufferUnlockBaseAddress(buffer, .readOnly) }
    guard let base = CVPixelBufferGetBaseAddress(buffer) else { return nil }
    let p = base.advanced(by: y * CVPixelBufferGetBytesPerRow(buffer) + x * 4).assumingMemoryBound(to: UInt8.self)
    return 0xFF00_0000 | UInt32(p[2]) << 16 | UInt32(p[1]) << 8 | UInt32(p[0])
  }
}
