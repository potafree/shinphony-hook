#if os(macOS)
import Foundation
import Network

/// Engine C host: a loopback-only listener, one session at a time, a fresh
/// single-use token per session.
public final class ScreenHostServer {
  private let makeSource: () -> ScreenFrameSource
  private let sink: ScreenInputSink
  private let ports: ClosedRange<UInt16>
  private let makeCursor: () -> ScreenCursorSource?
  private let makeCaret: () -> ScreenCaretSource?
  private let inputBlocked: (() -> Bool)?
  private let queue = DispatchQueue(label: "shinphony.screen-host.server")
  private var listener: NWListener?
  private var armed: (token: String, expires: Date, udp: ScreenUdpBinding?)?
  private var nonces: [String] = []
  private var binding = 0
  private var session: (ScreenHostSession, NWConnection)?

  /// Loopback ports tried in order; the first free one is used.
  public static let defaultPorts: ClosedRange<UInt16> = 47310...47319
  /// Seconds an armed token stays valid while nobody connects.
  public var armTTL: TimeInterval = 60
  /// The bound port (0 until listening).
  public var listeningPort: Int { queue.sync { boundPort } }
  private var boundPort = 0

  /// Arms the client's [token] (single use) from a ticket handoff; false if the nonce was
  /// seen before.
  /// [udp]: the ticket's bindIp, for the session's UDP media socket.
  public func arm(token: String, nonce: String) -> Bool { arm(token: token, nonce: nonce, udp: nil) }

  public func arm(token: String, nonce: String, udp: ScreenUdpBinding?) -> Bool {
    queue.sync {
      guard !nonces.contains(nonce) else { return false }
      nonces.append(nonce)
      if nonces.count > 256 { nonces.removeFirst(nonces.count - 256) }
      armed = (token, Date().addingTimeInterval(armTTL), udpOverride ?? udp)
      return true
    }
  }

  /// The UDP media binding for every ticket instead of the ticket's own
  /// (loopback tests); nil: the ticket's.
  public var udpOverride: ScreenUdpBinding?

  /// Seconds a new connection has to send its Hello.
  public var helloTimeout: TimeInterval = 5
  /// Connections still waiting for their Hello; more get Bye(busy).
  public var maxPendingConnections = 4
  private var pending = 0
  /// Called on the server queue when the listener state or session changes.
  public var onStateChange: ((String) -> Void)?

  public init(makeSource: @escaping () -> ScreenFrameSource, sink: ScreenInputSink,
              ports: ClosedRange<UInt16> = ScreenHostServer.defaultPorts,
              makeCursor: @escaping () -> ScreenCursorSource? = { nil },
              makeCaret: @escaping () -> ScreenCaretSource? = { nil },
              inputBlocked: (() -> Bool)? = nil) {
    self.inputBlocked = inputBlocked
    self.makeCursor = makeCursor
    self.makeCaret = makeCaret
    self.makeSource = makeSource
    self.sink = sink
    self.ports = ports
  }

  public var boundHost: String { "127.0.0.1" }

  public var hasSession: Bool { queue.sync { session != nil } }

  public func start() {
    queue.async { [self] in
      guard listener == nil else { return }
      binding += 1
      bind(ports.lowerBound, generation: binding)
    }
  }

  /// On the server queue: listen on [port], or on the next one in the range
  /// when it is taken (no address reuse, so a port someone else holds fails).
  private func bind(_ port: UInt16, generation: Int) {
    let params = NWParameters.tcp
    params.requiredLocalEndpoint = .hostPort(host: .ipv4(.loopback), port: NWEndpoint.Port(rawValue: port)!)
    func next() {
      if port < ports.upperBound { bind(port + 1, generation: generation) } else { report("failed") }
    }
    guard let l = try? NWListener(using: params) else { return next() }
    l.newConnectionHandler = { [weak self] c in self?.accept(c) }
    l.stateUpdateHandler = { [weak self] state in
      guard let self, generation == self.binding, self.listener === l else { return }
      switch state {
      case .ready:
        self.boundPort = Int(port)
        self.report("listening")
      case .failed, .waiting:
        l.cancel()
        self.listener = nil
        if self.boundPort == 0 { next() } else { self.boundPort = 0; self.report("failed") }
      default:
        break
      }
    }
    listener = l
    l.start(queue: queue)
  }

  public func stop() {
    queue.sync {
      session?.0.stop(.hostStopped, "host stopped")
      session?.1.cancel()
      session = nil
      binding += 1
      listener?.cancel()
      listener = nil
      boundPort = 0
      armed = nil
      report("stopped")
    }
  }

  private var desktop = ScreenHostDesktopState.active

  /// The Mac was locked, switched to another user or came back: tells the
  /// connected session and every later one.
  public func setDesktop(_ state: ScreenHostDesktopState) {
    queue.async { [self] in
      desktop = state
      session?.0.setDesktop(state)
    }
  }

  /// Clipboard from the Mac to the connected client.
  public func sendClipboard(_ text: String) {
    queue.async { [self] in session?.0.sendClipboard(text) }
  }

  private func report(_ state: String) { onStateChange?(state) }

  private func accept(_ connection: NWConnection) {
    guard pending < maxPendingConnections else { return refuse(connection) }
    final class Box { weak var session: ScreenHostSession?; var accepted = false; var pending = true }
    let box = Box()
    pending += 1
    let s = ScreenHostSession(
      source: makeSource(), sink: sink,
      authorize: { [weak self] given in
        guard let self else { return .hostStopped }
        return self.queue.sync {
          guard let armed = self.armed, Date() < armed.expires, ScreenHostToken.matches(armed.token, given)
          else { return .auth }
          guard self.session == nil, let session = box.session else { return .busy }
          if let udp = armed.udp {
            // authorize runs on the session's queue, before Welcome.
            session.openUdp = { deliver in ScreenSocketUdpLink.open(udp, deliver: deliver) }
          }
          self.armed = nil
          box.accepted = true
          self.release(box.pending); box.pending = false
          self.session = (session, connection)
          self.report("session")
          return nil
        }
      },
      cursor: makeCursor(),
      caret: makeCaret(),
      send: { data, done in connection.send(content: data, completion: .contentProcessed { _ in done() }) })
    box.session = s
    s.inputBlockedProbe = inputBlocked
    s.setDesktop(desktop)
    s.onClose = { [weak self, weak connection] in
      self?.queue.async {
        self?.release(box.pending); box.pending = false
        if let current = self?.session, current.1 === connection { self?.session = nil; self?.report("idle") }
        connection?.send(content: nil, contentContext: .finalMessage, isComplete: true,
                         completion: .contentProcessed { [weak connection] _ in connection?.cancel() })
      }
    }
    connection.stateUpdateHandler = { state in
      switch state {
      case .failed, .cancelled: s.close()
      default: break
      }
    }
    connection.start(queue: queue)
    receive(connection, s)
    queue.asyncAfter(deadline: .now() + helloTimeout) {
      if !box.accepted { s.stop(.auth, "hello timeout") }
    }
  }

  /// On the server queue.
  private func release(_ counted: Bool) {
    if counted { pending -= 1 }
  }

  private func refuse(_ connection: NWConnection) {
    connection.start(queue: queue)
    connection.send(content: ScreenHostMessage.bye(reason: .busy, detail: "too many connections").encoded(),
                    contentContext: .finalMessage, isComplete: true,
                    completion: .contentProcessed { [weak connection] _ in connection?.cancel() })
  }

  private func receive(_ c: NWConnection, _ s: ScreenHostSession) {
    c.receive(minimumIncompleteLength: 1, maximumLength: 1 << 16) { [weak self] data, _, done, error in
      if let data, !data.isEmpty { s.receive(data) }
      if done || error != nil { s.close(); return }
      self?.receive(c, s)
    }
  }
}

/// X11 keysyms → macOS virtual key codes (US layout) for CGEvent.
public enum MacKeyMap {
  static let named: [UInt32: UInt16] = [
    0xff0d: 36, 0xff09: 48, 0xff1b: 53, 0xff08: 51, 0xffff: 117, 0xff50: 115, 0xff57: 119,
    0xff55: 116, 0xff56: 121, 0xff51: 123, 0xff53: 124, 0xff52: 126, 0xff54: 125, 0xff63: 114,
    0xffe1: 56, 0xffe2: 60, 0xffe3: 59, 0xffe4: 62, 0xffe7: 58, 0xffe8: 61, 0xffe9: 58, 0xffea: 61,
    0xffeb: 55, 0xffec: 54, 0xffed: 55, 0xffee: 54, 0xffe5: 57, 0x20: 49,
    0xffbe: 122, 0xffbf: 120, 0xffc0: 99, 0xffc1: 118, 0xffc2: 96, 0xffc3: 97, 0xffc4: 98, 0xffc5: 100,
    0xffc6: 101, 0xffc7: 109, 0xffc8: 103, 0xffc9: 111,
  ]
  static let letters: [UInt16] = [0, 11, 8, 2, 14, 3, 5, 4, 34, 38, 40, 37, 46, 45, 31, 35, 12, 15, 1, 17, 32, 9,
                                  13, 7, 16, 6]
  static let digits: [UInt16] = [29, 18, 19, 20, 21, 23, 22, 26, 28, 25]
  static let punctuation: [Character: UInt16] = [
    "-": 27, "=": 24, "[": 33, "]": 30, "\\": 42, ";": 41, "'": 39, ",": 43, ".": 47, "/": 44, "`": 50,
  ]

  /// Key code for named keys, letters, digits and US punctuation; nil means
  /// "send as text" ([character]).
  public static func keyCode(_ keysym: UInt32) -> UInt16? {
    if let code = named[keysym] { return code }
    switch keysym {
    case 0x61...0x7a: return letters[Int(keysym - 0x61)]
    case 0x41...0x5a: return letters[Int(keysym - 0x41)]
    case 0x30...0x39: return digits[Int(keysym - 0x30)]
    default:
      guard keysym < 0x80, let scalar = Unicode.Scalar(keysym) else { return nil }
      return punctuation[Character(scalar)]
    }
  }

  /// The character a non-key keysym stands for (Latin-1 or 0x01000000 + code point).
  public static func character(_ keysym: UInt32) -> String? {
    let value = keysym >= 0x0100_0000 ? keysym - 0x0100_0000 : keysym
    guard keysym < 0x100 || keysym >= 0x0100_0000, let scalar = Unicode.Scalar(value) else { return nil }
    return String(Character(scalar))
  }
}
#endif
