import Foundation
import Security

/// Engine C wire format, v1: `u8 type`, `u32 length`, payload, big-endian.
/// docs/screen-protocol.md
public enum ScreenHostCodec: UInt8, Sendable {
  case hevc = 1
  case h264 = 2
}

/// 0x8E: the host's desktop. While it is not active the host sends no frames
/// and drops input; the heartbeat goes on.
public enum ScreenHostDesktopState: UInt8, Sendable {
  case active = 0, locked = 1, secure = 2
}

public enum ScreenHostByeReason: UInt8, Sendable {
  case auth = 1, busy = 2, hostStopped = 3, protocolError = 4, permissionMissing = 5
}

/// What the host is doing, for the client's bench sheet (never the token).
public struct ScreenHostStats: Equatable, Sendable {
  public var targetBitsPerSecond: UInt32
  public var width: UInt16
  public var height: UInt16
  /// QP cap of refine keyframes (0 = none).
  public var refineMaxQP: UInt8
  public var frames: UInt32
  public var refines: UInt32
  public var bytes: UInt64

  public init(targetBitsPerSecond: UInt32, width: UInt16, height: UInt16, refineMaxQP: UInt8,
              frames: UInt32, refines: UInt32, bytes: UInt64) {
    self.targetBitsPerSecond = targetBitsPerSecond
    self.width = width
    self.height = height
    self.refineMaxQP = refineMaxQP
    self.frames = frames
    self.refines = refines
    self.bytes = bytes
  }
}

public enum ScreenHostMessage: Equatable, Sendable {
  case hello(version: UInt16, token: String, maxWidth: UInt16, maxHeight: UInt16)
  case pointer(x: UInt16, y: UInt16, buttons: UInt8)
  case scroll(x: UInt16, y: UInt16, dx: Int16, dy: Int16)
  case key(keysym: UInt32, down: Bool)
  case clipboard(String)
  /// B1: committed text, typed as Unicode on the Mac (independent of its
  /// input source).
  case text(String)
  case keyframeRequest
  case ping(UInt64)
  /// Client limits: [preset] is informational (0 auto, 1 best, 2 data saver);
  /// 0 in a field means the host's default (bitrate, 30 fps) or no size limit.
  case settings(preset: UInt8, maxBitsPerSecond: UInt32, maxFps: UInt8, maxWidth: UInt16, maxHeight: UInt16)
  /// The viewer is not visible: the host stops capture until Resume.
  case pause
  case resume
  /// The client's measured round trip (Ping/Pong) in ms; the host sizes its
  /// send backlog from it.
  case network(rttMillis: UInt16)
  /// Zoomed viewer: send only this part of the picture (full-picture video
  /// pixels) at the display's native resolution; width 0 = the whole picture.
  case regionRequest(x: UInt16, y: UInt16, width: UInt16, height: UInt16)
  /// The phone's keyboard is up (on) or down: the host reports the caret.
  case caretWatch(Bool)
  case welcome(version: UInt16, width: UInt16, height: UInt16, codec: ScreenHostCodec)
  case pong(UInt64)
  /// Hello was accepted; Welcome follows once capture runs (the client's port
  /// scan needs an answer before that).
  case accepted
  case videoFormat(codec: ScreenHostCodec, parameterSets: [Data])
  case videoFrame(captureMicros: UInt64, keyframe: Bool, data: Data)
  case hostClipboard(String)
  case stats(ScreenHostStats)
  /// Pointer in video pixels; [visible] false when it is off the captured display.
  case cursor(x: UInt16, y: UInt16, visible: Bool)
  /// A cursor shape the client has not seen: [id] (hash), hotspot and size in
  /// video pixels, PNG.
  case cursorImage(id: UInt32, hotX: UInt16, hotY: UInt16, width: UInt16, height: UInt16, png: Data)
  /// A shape the client already has.
  case cursorShape(id: UInt32)
  /// Host timing averages since the last report (µs) and the RTT in use.
  /// Also a heartbeat every 2 s while idle (not paused): [framesSent] and
  /// [pictures] (changed pictures captured) are totals, so the client can tell
  /// a still screen from a slow network.
  /// The frames that follow show this part of the picture (width 0 = whole).
  case region(x: UInt16, y: UInt16, width: UInt16, height: UInt16)
  /// The text caret in full-picture pixels; [source] 1 = Accessibility,
  /// 2 = the last click (fallback), 0 = unknown (width 0).
  case caret(x: UInt16, y: UInt16, width: UInt16, height: UInt16, source: UInt8)
  case timing(captureToEncodedMicros: UInt32, encodedToSentMicros: UInt32, rttMillis: UInt16, lowLatency: Bool,
              framesSent: UInt32, pictures: UInt32)
  case desktopState(ScreenHostDesktopState)
  case inputBlocked(Bool)
  case bye(reason: ScreenHostByeReason, detail: String)

  // UDP media v1 (docs/screen-protocol.md › UDP media).
  /// 0x90: the host's media socket and the keys for this session (after
  /// Welcome and after Resume; only with a bound socket).
  case udpOffer(udpVersion: UInt16, port: UInt16, sessionId: UInt64, masterSecret: Data, maxUdpPayload: UInt16,
                flags: UInt8)
  /// 0x91: the host went back to SSH (no feedback for 600 ms).
  case hostUdpDeactivate(sessionId: UInt64, lastDecodedFrameSeq: UInt32, reason: UInt8)
  /// 0x83 with HAS_FRAME_SEQ: the frame's place in the one sequence shared
  /// by SSH and UDP. Only for a client that sent UDP control.
  case videoFrameSeq(captureMicros: UInt64, keyframe: Bool, frameSeq: UInt32, data: Data)
  /// 0x28: the client's echo of a PROBE_ACK; video may go to that address.
  case udpActivate(sessionId: UInt64, generation: UInt16, probeNonce: UInt64, pathToken: UInt32)
  /// 0x29: the client went back to SSH.
  case udpDeactivate(sessionId: UInt64, lastDecodedFrameSeq: UInt32, reason: UInt8)
  /// 0x2A: what the client decoded and received over SSH.
  case tcpMediaFeedback(lastDecodedFrameSeq: UInt32, ackedVideoBytes: UInt64, receivedKbps: UInt32,
                        owdGradientUs: Int32)

  public static let version: UInt16 = 1
  /// UdpOffer flags: frames carry frame_seq.
  public static let udpOfferFrameSeq: UInt8 = 0x01
  /// VideoFrame flags.
  public static let frameKeyframe: UInt8 = 0x01, frameHasSeq: UInt8 = 0x02
  public static let maxPayload = 16 << 20
  /// Largest message a client may send before its Hello is accepted.
  public static let maxPreAuthPayload = 4 << 10

  var type: UInt8 {
    switch self {
    case .hello: 0x01
    case .pointer: 0x10
    case .scroll: 0x11
    case .key: 0x12
    case .clipboard: 0x13
    case .text: 0x14
    case .keyframeRequest: 0x20
    case .ping: 0x21
    case .settings: 0x22
    case .pause: 0x23
    case .resume: 0x24
    case .network: 0x26
    case .regionRequest: 0x25
    case .caretWatch: 0x27
    case .welcome: 0x80
    case .pong: 0x81
    case .accepted: 0x86
    case .videoFormat: 0x82
    case .videoFrame: 0x83
    case .hostClipboard: 0x84
    case .stats: 0x85
    case .cursor: 0x87
    case .cursorImage: 0x88
    case .cursorShape: 0x89
    case .timing: 0x8A
    case .region: 0x8B
    case .caret: 0x8D
    case .desktopState: 0x8E
    case .inputBlocked: 0x8C
    case .bye: 0x8F
    case .udpOffer: 0x90
    case .hostUdpDeactivate: 0x91
    case .videoFrameSeq: 0x83
    case .udpActivate: 0x28
    case .udpDeactivate: 0x29
    case .tcpMediaFeedback: 0x2A
    }
  }

  public func encoded() -> Data {
    var p = Data()
    switch self {
    case let .hello(version, token, maxWidth, maxHeight):
      let t = Data(token.utf8)
      p.be(version); p.be(UInt16(t.count)); p.append(t); p.be(maxWidth); p.be(maxHeight)
    case let .pointer(x, y, buttons):
      p.be(x); p.be(y); p.append(buttons)
    case let .scroll(x, y, dx, dy):
      p.be(x); p.be(y); p.be(UInt16(bitPattern: dx)); p.be(UInt16(bitPattern: dy))
    case let .key(keysym, down):
      p.be(keysym); p.append(down ? 1 : 0)
    case let .clipboard(text), let .hostClipboard(text), let .text(text):
      p.append(Data(text.utf8))
    case .keyframeRequest, .accepted, .pause, .resume:
      break
    case let .settings(preset, maxBitsPerSecond, maxFps, maxWidth, maxHeight):
      p.append(preset); p.be(maxBitsPerSecond); p.append(maxFps); p.be(maxWidth); p.be(maxHeight)
    case let .ping(v), let .pong(v):
      p.be(v)
    case let .welcome(version, width, height, codec):
      p.be(version); p.be(width); p.be(height); p.append(codec.rawValue)
    case let .videoFormat(codec, sets):
      p.append(codec.rawValue); p.append(UInt8(sets.count))
      for s in sets { p.be(UInt16(s.count)); p.append(s) }
    case let .videoFrame(captureMicros, keyframe, data):
      p.be(captureMicros); p.append(keyframe ? 1 : 0); p.append(data)
    case let .cursor(x, y, visible):
      p.be(x); p.be(y); p.append(visible ? 1 : 0)
    case let .cursorImage(id, hotX, hotY, width, height, png):
      p.be(id); p.be(hotX); p.be(hotY); p.be(width); p.be(height); p.append(png)
    case let .cursorShape(id):
      p.be(id)
    case let .network(rtt):
      p.be(rtt)
    case let .regionRequest(x, y, w, h), let .region(x, y, w, h):
      p.be(x); p.be(y); p.be(w); p.be(h)
    case let .caretWatch(on):
      p.append(on ? 1 : 0)
    case let .desktopState(state):
      p.append(state.rawValue)
    case let .inputBlocked(on):
      p.append(on ? 1 : 0)
    case let .caret(x, y, w, h, source):
      p.be(x); p.be(y); p.be(w); p.be(h); p.append(source)
    case let .timing(encode, queue, rtt, lowLatency, framesSent, pictures):
      p.be(encode); p.be(queue); p.be(rtt); p.append(lowLatency ? 1 : 0); p.be(framesSent); p.be(pictures)
    case let .stats(st):
      p.be(st.targetBitsPerSecond); p.be(st.width); p.be(st.height); p.append(st.refineMaxQP)
      p.be(st.frames); p.be(st.refines); p.be(st.bytes)
    case let .bye(reason, detail):
      p.append(reason.rawValue); p.append(Data(detail.utf8))
    case let .udpOffer(version, port, sessionId, secret, maxPayload, flags):
      p.be(version); p.be(port); p.be(sessionId); p.append(secret); p.be(maxPayload); p.append(flags)
    case let .hostUdpDeactivate(sessionId, last, reason), let .udpDeactivate(sessionId, last, reason):
      p.be(sessionId); p.be(last); p.append(reason)
    case let .videoFrameSeq(captureMicros, keyframe, seq, data):
      p.be(captureMicros); p.append((keyframe ? Self.frameKeyframe : 0) | Self.frameHasSeq); p.be(seq); p.append(data)
    case let .udpActivate(sessionId, generation, nonce, token):
      p.be(sessionId); p.be(generation); p.be(nonce); p.be(token)
    case let .tcpMediaFeedback(last, acked, kbps, gradient):
      p.be(last); p.be(acked); p.be(kbps); p.be(UInt32(bitPattern: gradient))
    }
    var out = Data([type])
    out.be(UInt32(p.count))
    out.append(p)
    return out
  }

  /// nil for an unknown type (skipped); throws on a malformed payload.
  static func decode(type: UInt8, payload: Data) throws -> ScreenHostMessage? {
    var r = PayloadReader(payload)
    let m: ScreenHostMessage
    switch type {
    case 0x01:
      let version = try r.u16()
      let token = try r.string(Int(try r.u16()))
      m = .hello(version: version, token: token, maxWidth: try r.u16(), maxHeight: try r.u16())
    case 0x10: m = .pointer(x: try r.u16(), y: try r.u16(), buttons: try r.u8())
    case 0x11:
      m = .scroll(x: try r.u16(), y: try r.u16(), dx: Int16(bitPattern: try r.u16()),
                  dy: Int16(bitPattern: try r.u16()))
    case 0x12: m = .key(keysym: try r.u32(), down: try r.u8() != 0)
    case 0x13: m = .clipboard(try r.string(r.remaining))
    case 0x14: m = .text(try r.string(r.remaining))
    case 0x20: m = .keyframeRequest
    case 0x21: m = .ping(try r.u64())
    case 0x22:
      let preset = try r.u8(), bps = try r.u32(), fps = try r.u8()
      m = .settings(preset: preset, maxBitsPerSecond: bps, maxFps: fps, maxWidth: try r.u16(), maxHeight: try r.u16())
    case 0x23: m = .pause
    case 0x24: m = .resume
    case 0x80:
      let version = try r.u16(), width = try r.u16(), height = try r.u16()
      m = .welcome(version: version, width: width, height: height, codec: try r.codec())
    case 0x81: m = .pong(try r.u64())
    case 0x86: m = .accepted
    case 0x82:
      let codec = try r.codec()
      var sets: [Data] = []
      for _ in 0..<Int(try r.u8()) { sets.append(try r.bytes(Int(try r.u16()))) }
      m = .videoFormat(codec: codec, parameterSets: sets)
    case 0x83:
      let micros = try r.u64()
      let flags = try r.u8()
      let keyframe = flags & frameKeyframe != 0
      if flags & frameHasSeq != 0 {
        let seq = try r.u32()
        m = .videoFrameSeq(captureMicros: micros, keyframe: keyframe, frameSeq: seq, data: try r.bytes(r.remaining))
      } else {
        m = .videoFrame(captureMicros: micros, keyframe: keyframe, data: try r.bytes(r.remaining))
      }
    case 0x84: m = .hostClipboard(try r.string(r.remaining))
    case 0x87: m = .cursor(x: try r.u16(), y: try r.u16(), visible: try r.u8() != 0)
    case 0x88:
      let id = try r.u32(), hotX = try r.u16(), hotY = try r.u16(), w = try r.u16(), h = try r.u16()
      m = .cursorImage(id: id, hotX: hotX, hotY: hotY, width: w, height: h, png: try r.bytes(r.remaining))
    case 0x89: m = .cursorShape(id: try r.u32())
    case 0x26: m = .network(rttMillis: try r.u16())
    case 0x25: m = .regionRequest(x: try r.u16(), y: try r.u16(), width: try r.u16(), height: try r.u16())
    case 0x8B: m = .region(x: try r.u16(), y: try r.u16(), width: try r.u16(), height: try r.u16())
    case 0x27: m = .caretWatch(try r.u8() != 0)
    case 0x8D:
      let x = try r.u16(), y = try r.u16(), w = try r.u16(), h = try r.u16()
      m = .caret(x: x, y: y, width: w, height: h, source: try r.u8())
    case 0x8A:
      let encode = try r.u32(), queue = try r.u32(), rtt = try r.u16()
      let low = try r.u8() != 0
      m = .timing(captureToEncodedMicros: encode, encodedToSentMicros: queue, rttMillis: rtt, lowLatency: low,
                  framesSent: try r.u32(), pictures: try r.u32())
    case 0x85:
      let bps = try r.u32(), width = try r.u16(), height = try r.u16(), qp = try r.u8()
      m = .stats(ScreenHostStats(targetBitsPerSecond: bps, width: width, height: height, refineMaxQP: qp,
                                 frames: try r.u32(), refines: try r.u32(), bytes: try r.u64()))
    case 0x8C: m = .inputBlocked(try r.u8() != 0)
    case 0x8E:
      guard let state = ScreenHostDesktopState(rawValue: try r.u8()) else { throw ScreenHostProtocolError.malformed }
      m = .desktopState(state)
    case 0x8F:
      guard let reason = ScreenHostByeReason(rawValue: try r.u8()) else { throw ScreenHostProtocolError.malformed }
      m = .bye(reason: reason, detail: try r.string(r.remaining))
    case 0x90:
      let version = try r.u16(), port = try r.u16(), id = try r.u64(), secret = try r.bytes(32)
      m = .udpOffer(udpVersion: version, port: port, sessionId: id, masterSecret: secret, maxUdpPayload: try r.u16(),
                    flags: try r.u8())
    case 0x91, 0x29:
      let id = try r.u64(), last = try r.u32(), reason = try r.u8()
      m = type == 0x91 ? .hostUdpDeactivate(sessionId: id, lastDecodedFrameSeq: last, reason: reason)
        : .udpDeactivate(sessionId: id, lastDecodedFrameSeq: last, reason: reason)
    case 0x28:
      let id = try r.u64(), generation = try r.u16(), nonce = try r.u64()
      m = .udpActivate(sessionId: id, generation: generation, probeNonce: nonce, pathToken: try r.u32())
    case 0x2A:
      let last = try r.u32(), acked = try r.u64(), kbps = try r.u32()
      m = .tcpMediaFeedback(lastDecodedFrameSeq: last, ackedVideoBytes: acked, receivedKbps: kbps,
                            owdGradientUs: Int32(bitPattern: try r.u32()))
    default:
      return nil
    }
    guard r.remaining == 0 else { throw ScreenHostProtocolError.malformed }
    return m
  }
}

public enum ScreenHostProtocolError: Error, Equatable {
  case malformed
  case tooLarge
}

/// Incremental parser for a byte stream of messages.
public final class ScreenHostReader {
  private var buffer = Data()
  /// Largest payload accepted; the host lowers it until Hello is accepted.
  public var maxPayload = ScreenHostMessage.maxPayload

  public init() {}

  public func feed(_ data: Data) throws -> [ScreenHostMessage] {
    buffer.append(data)
    var out: [ScreenHostMessage] = []
    while buffer.count >= 5 {
      let b = buffer.startIndex
      let length = Int(UInt32(buffer[b + 1]) << 24 | UInt32(buffer[b + 2]) << 16
                         | UInt32(buffer[b + 3]) << 8 | UInt32(buffer[b + 4]))
      guard length <= maxPayload else { throw ScreenHostProtocolError.tooLarge }
      guard buffer.count >= 5 + length else { break }
      let type = buffer[b]
      let payload = Data(buffer[(b + 5)..<(b + 5 + length)])
      buffer = Data(buffer[(b + 5 + length)...])
      if let m = try ScreenHostMessage.decode(type: type, payload: payload) { out.append(m) }
    }
    return out
  }
}

/// Per-session token: 32 random bytes as hex, compared in constant time.
public enum ScreenHostToken {
  public static func make() -> String {
    var bytes = [UInt8](repeating: 0, count: 32)
    precondition(SecRandomCopyBytes(kSecRandomDefault, bytes.count, &bytes) == errSecSuccess)
    return bytes.map { String(format: "%02x", $0) }.joined()
  }

  public static func matches(_ expected: String, _ given: String) -> Bool {
    let a = Array(expected.utf8), b = Array(given.utf8)
    guard !a.isEmpty, a.count == b.count else { return false }
    var diff: UInt8 = 0
    for i in 0..<a.count { diff |= a[i] ^ b[i] }
    return diff == 0
  }
}

private struct PayloadReader {
  let data: Data
  var offset: Int

  init(_ data: Data) {
    self.data = data
    offset = data.startIndex
  }

  var remaining: Int { data.endIndex - offset }

  mutating func bytes(_ n: Int) throws -> Data {
    guard n >= 0, remaining >= n else { throw ScreenHostProtocolError.malformed }
    defer { offset += n }
    return Data(data[offset..<(offset + n)])
  }

  mutating func u8() throws -> UInt8 { try bytes(1).first! }
  mutating func u16() throws -> UInt16 { try bytes(2).reduce(0) { $0 << 8 | UInt16($1) } }
  mutating func u32() throws -> UInt32 { try bytes(4).reduce(0) { $0 << 8 | UInt32($1) } }
  mutating func u64() throws -> UInt64 { try bytes(8).reduce(0) { $0 << 8 | UInt64($1) } }

  mutating func string(_ n: Int) throws -> String {
    guard let s = String(data: try bytes(n), encoding: .utf8) else { throw ScreenHostProtocolError.malformed }
    return s
  }

  mutating func codec() throws -> ScreenHostCodec {
    guard let c = ScreenHostCodec(rawValue: try u8()) else { throw ScreenHostProtocolError.malformed }
    return c
  }
}

extension Data {
  mutating func be<T: FixedWidthInteger>(_ v: T) {
    Swift.withUnsafeBytes(of: v.bigEndian) { append(contentsOf: $0) }
  }
}
