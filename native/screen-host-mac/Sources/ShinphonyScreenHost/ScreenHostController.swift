#if os(macOS)
import AppKit
import Carbon.HIToolbox
import CoreGraphics
import Foundation

/// The listener the controller drives; `ScreenHostServer` in the app, a fake
/// in tests.
public protocol ScreenHostServing: AnyObject {
  var listeningPort: Int { get }
  /// An authenticated client session is open.
  var hasSession: Bool { get }
  var onStateChange: ((String) -> Void)? { get set }
  func start()
  func stop()
  func arm(token: String, nonce: String) -> Bool
  /// With the ticket's UDP binding (bindIp); fakes may ignore it.
  func arm(token: String, nonce: String, udp: ScreenUdpBinding?) -> Bool
  /// The Mac's desktop for the session now and the ones to come (0x8E).
  func setDesktop(_ state: ScreenHostDesktopState)
}

public extension ScreenHostServing {
  func setDesktop(_ state: ScreenHostDesktopState) {}
  var hasSession: Bool { false }
  func arm(token: String, nonce: String, udp: ScreenUdpBinding?) -> Bool { arm(token: token, nonce: nonce) }
}

extension ScreenHostServer: ScreenHostServing {}

/// What the controller asks the system; tests replace every call.
public struct ScreenHostEnvironment {
  public var screenRecording: () -> Bool
  public var accessibility: () -> Bool
  public var locked: () -> Bool
  public var makeServer: () -> ScreenHostServing

  public init(screenRecording: @escaping () -> Bool, accessibility: @escaping () -> Bool,
              locked: @escaping () -> Bool, makeServer: @escaping () -> ScreenHostServing) {
    self.screenRecording = screenRecording
    self.accessibility = accessibility
    self.locked = locked
    self.makeServer = makeServer
  }

  /// The real Mac: TCC preflights (never a prompt), the session lock flag,
  /// and the engine C server on the main display.
  public static let live = ScreenHostEnvironment(
    screenRecording: { MacScreenHostPermissions.screenRecording },
    accessibility: { MacScreenHostPermissions.accessibility },
    locked: {
      let session = CGSessionCopyCurrentDictionary() as? [String: Any]
      let onConsole = (session?["kCGSSessionOnConsoleKey"] as? Bool) ?? true
      return ((session?["CGSSessionScreenIsLocked"] as? Bool) ?? false) || !onConsole
    },
    makeServer: {
      let sink = CGEventInputSink(display: .zero, videoSize: (0, 0))
      return ScreenHostServer(
        makeSource: {
          let source = ScreenCaptureSource()
          source.onGeometry = { rect, size in sink.display = rect; sink.videoSize = size }
          return source
        }, sink: sink, makeCursor: { MacCursorSource() }, makeCaret: { MacCaretSource() },
        inputBlocked: { IsSecureEventInputEnabled() })
    })
}

/// `<state>/screen-host/status.json`, read by `shinphony-hook screen status`.
public struct ScreenHostStatusFile {
  public let url: URL

  public init(stateDirectory: URL) {
    url = stateDirectory.appendingPathComponent("screen-host/status.json")
  }

  /// Rewrites the file atomically, owner-only.
  func write(_ fields: [String: Any]) {
    guard let data = try? JSONSerialization.data(withJSONObject: fields, options: [.sortedKeys]) else { return }
    let dir = url.deletingLastPathComponent().path
    mkdir(dir, 0o700)
    let temp = dir + "/.status.json.tmp"
    unlink(temp)
    let fd = open(temp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0o600)
    guard fd >= 0 else { return }
    let written = data.withUnsafeBytes { Darwin.write(fd, $0.baseAddress, $0.count) }
    close(fd)
    if written != data.count || rename(temp, url.path) != 0 { unlink(temp) }
  }

  func remove() { unlink(url.path) }

  /// The kernel's start time of `pid` in unix ms, the value the CLI compares
  /// against to tell this process from a reused pid.
  public static func processStartMillis(pid: pid_t) -> Int64? {
    guard pid > 0 else { return nil }
    var info = kinfo_proc()
    var size = MemoryLayout<kinfo_proc>.stride
    var mib: [Int32] = [CTL_KERN, KERN_PROC, KERN_PROC_PID, pid]
    guard sysctl(&mib, u_int(mib.count), &info, &size, nil, 0) == 0, size > 0 else { return nil }
    let start = info.kp_proc.p_un.__p_starttime
    return Int64(start.tv_sec) * 1000 + Int64(start.tv_usec) / 1000
  }
}

/// The Hook App's screen host: the user's switch (remembered), the listener,
/// the ticket answers and the status file. Never asks for a permission; the
/// app's permission guide does that from the user's own action.
public final class ScreenHostController {
  private let environment: ScreenHostEnvironment
  private let autostart: ScreenHostAutostart
  private let status: ScreenHostStatusFile
  private let startedAt: Int64
  private let lock = NSRecursiveLock()
  private let statusQueue = DispatchQueue(label: "shinphony.screen-host.status")
  private var watcher: ScreenHostTicketWatcher!
  private var server: ScreenHostServing?
  private var running = false
  private var observers: [NSObjectProtocol] = []
  private var workspaceObservers: [NSObjectProtocol] = []

  /// Called after every status change (any thread), for the app's UI.
  public var onChange: (() -> Void)?

  /// `stateDirectory` is the Hook state dir the CLI reports; the user's switch
  /// lives there. `defaults` only holds an older build's switch, moved into
  /// the default state dir once.
  public init(stateDirectory: URL, defaults: UserDefaults? = .standard,
              home: URL = FileManager.default.homeDirectoryForCurrentUser,
              environment: ScreenHostEnvironment = .live) {
    self.environment = environment
    autostart = ScreenHostAutostart(stateDirectory: stateDirectory, legacyDefaults: defaults, home: home,
                                    screenRecordingAllowed: environment.screenRecording)
    status = ScreenHostStatusFile(stateDirectory: stateDirectory)
    startedAt = ScreenHostStatusFile.processStartMillis(pid: getpid())
      ?? Int64(Date().timeIntervalSince1970 * 1000)
    watcher = ScreenHostTicketWatcher(stateDirectory: stateDirectory) { [weak self] ticket in
      self?.handle(ticket)
    }
  }

  public var enabled: Bool { autostart.enabled }

  /// At app launch: brings the listener back when the user left it on and
  /// Screen Recording is allowed, then takes tickets.
  public func start() {
    lock.lock()
    running = true
    autostart.restore { startServer() }
    lock.unlock()
    watcher.start()
    let center = DistributedNotificationCenter.default()
    for name in ["com.apple.screenIsLocked", "com.apple.screenIsUnlocked"] {
      observers.append(center.addObserver(forName: Notification.Name(name), object: nil, queue: nil) {
        [weak self] _ in self?.refresh()
      })
    }
    let workspace = NSWorkspace.shared.notificationCenter
    for name in [NSWorkspace.sessionDidResignActiveNotification, NSWorkspace.sessionDidBecomeActiveNotification] {
      workspaceObservers.append(workspace.addObserver(forName: name, object: nil, queue: nil) {
        [weak self] _ in self?.refresh()
      })
    }
    refresh()
  }

  /// At app quit: no listener, no tickets, no status left behind.
  public func shutdown() {
    observers.forEach(DistributedNotificationCenter.default().removeObserver)
    observers = []
    workspaceObservers.forEach(NSWorkspace.shared.notificationCenter.removeObserver)
    workspaceObservers = []
    watcher.stop()
    lock.lock()
    running = false
    server?.stop()
    server = nil
    status.remove()
    lock.unlock()
  }

  /// The user's switch in the app.
  public func setEnabled(_ on: Bool) {
    lock.lock()
    autostart.remember(on: on)
    if on {
      startServer()
    } else {
      server?.stop()
      server = nil
    }
    lock.unlock()
    refresh()
  }

  /// Rewrites the status (permissions or the lock state may have changed)
  /// and returns it: the status.json schema, also when no state dir exists,
  /// so the app's own view reads its host from here and not from the CLI.
  @discardableResult
  public func refresh() -> [String: Any] {
    lock.lock()
    defer { lock.unlock() }
    let locked = environment.locked()
    server?.setDesktop(locked ? .locked : .active)
    let port = server?.listeningPort ?? 0
    let fields: [String: Any] = [
      "v": 1,
      "udp": 1,  // takes a ticket's bindIp (UDP media v1)
      "pid": Int(getpid()),
      "startedAt": startedAt,
      "enabled": autostart.enabled,
      "listening": port > 0,
      "port": port,
      "permissions": ["screen": environment.screenRecording(), "input": environment.accessibility()],
      "desktop": locked ? "locked" : "active",
      "session": server?.hasSession ?? false,
    ]
    guard running else { return fields }
    status.write(fields)
    onChange?()
    return fields
  }

  /// The answer to a ticket: refused while the switch is off, Screen
  /// Recording is missing or the desktop is locked; nil (no ack) for a
  /// replayed nonce.
  public func handle(_ ticket: ScreenHostTicket) -> ScreenHostTicketAck? {
    lock.lock()
    defer { lock.unlock() }
    guard autostart.enabled else { return .refused(.hostOff) }
    guard environment.screenRecording() else { return .refused(.permissionMissing) }
    guard !environment.locked() else { return .refused(.locked) }
    startServer()
    return server?.arm(token: ticket.token, nonce: ticket.nonce, udp: ticket.udp) == true ? .ok : nil
  }

  private func startServer() {
    guard server == nil else { return }
    let s = environment.makeServer()
    s.onStateChange = { [weak self] _ in
      self?.statusQueue.async { self?.refresh() }
    }
    server = s
    s.start()
  }
}
#endif
