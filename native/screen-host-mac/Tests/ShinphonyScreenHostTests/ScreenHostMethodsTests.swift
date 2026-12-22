import XCTest
@testable import ShinphonyScreenHost

/// The Hook App's method channel calls, without Flutter.
final class ScreenHostMethodsTests: XCTestCase {
  private final class Server: ScreenHostServing {
    var listeningPort = 0
    var onStateChange: ((String) -> Void)?
    var running = false
    func start() { running = true; listeningPort = 47312 }
    func stop() { running = false; listeningPort = 0 }
    func arm(token: String, nonce: String) -> Bool { true }
  }

  private var state: URL!
  private var defaults: UserDefaults!
  private let server = Server()
  private var asked: [String] = []

  override func setUpWithError() throws {
    state = FileManager.default.temporaryDirectory.appendingPathComponent("hook-state-\(UUID().uuidString)")
    try FileManager.default.createDirectory(at: state, withIntermediateDirectories: true)
    let suite = "shinphony.methods.\(UUID().uuidString)"
    defaults = try XCTUnwrap(UserDefaults(suiteName: suite))
    addTeardownBlock { [state, defaults] in
      try? FileManager.default.removeItem(at: state!)
      defaults?.removePersistentDomain(forName: suite)
    }
  }

  private func methods() -> (ScreenHostMethods, ScreenHostController) {
    let c = ScreenHostController(
      stateDirectory: state, defaults: defaults,
      environment: ScreenHostEnvironment(screenRecording: { true }, accessibility: { false }, locked: { false },
                                         makeServer: { [server] in server }))
    c.start()
    addTeardownBlock { c.shutdown() }
    let m = ScreenHostMethods(controller: c,
                              requestScreenRecording: { [unowned self] in asked.append("screen") },
                              requestAccessibility: { [unowned self] in asked.append("input") })
    return (m, c)
  }

  /// Every call answers with the host's status (the status.json schema), so
  /// the app's own view never needs the CLI for the host inside it.
  private func status(_ result: ScreenHostMethods.Result, file: StaticString = #filePath, line: UInt = #line)
    -> [String: Any] {
    guard case let .status(map) = result else {
      XCTFail("expected a status, got \(result)", file: file, line: line)
      return [:]
    }
    return map
  }

  func testSetEnabledSwitchesTheHostAndAnswersItsStatus() {
    let (m, c) = methods()
    var s = status(m.call("setEnabled", arguments: NSNumber(value: true)))
    XCTAssertTrue(c.enabled)
    XCTAssertTrue(server.running)
    XCTAssertEqual(s["enabled"] as? Bool, true)
    XCTAssertEqual(s["listening"] as? Bool, true)
    XCTAssertEqual(s["port"] as? Int, 47312)
    s = status(m.call("setEnabled", arguments: NSNumber(value: false)))
    XCTAssertFalse(c.enabled)
    XCTAssertFalse(server.running)
    XCTAssertEqual(s["enabled"] as? Bool, false)
    XCTAssertEqual(s["listening"] as? Bool, false)
    XCTAssertEqual(s["port"] as? Int, 0)
  }

  func testRefreshAnswersTheStatusFileSchema() throws {
    let (m, _) = methods()
    let s = status(m.call("refresh", arguments: nil))
    XCTAssertEqual(Set(s.keys), ["v", "pid", "startedAt", "enabled", "listening", "port", "permissions", "desktop",
                                  "session", "udp"])
    XCTAssertEqual(s["udp"] as? Int, 1, "takes a ticket's bindIp")
    XCTAssertEqual(s["v"] as? Int, 1)
    XCTAssertEqual(s["pid"] as? Int, Int(getpid()))
    XCTAssertEqual(s["permissions"] as? [String: Bool], ["screen": true, "input": false])
    XCTAssertEqual(s["desktop"] as? String, "active")
    let file = try JSONSerialization.jsonObject(
      with: Data(contentsOf: state.appendingPathComponent("screen-host/status.json"))) as? [String: Any]
    XCTAssertEqual(file.map { NSDictionary(dictionary: $0) }, NSDictionary(dictionary: s), "the same map as the file")
  }

  func testStatusIsAnsweredEvenWithoutAStateDir() throws {
    try FileManager.default.removeItem(at: state)
    let (m, _) = methods()
    let s = status(m.call("refresh", arguments: nil))
    XCTAssertEqual(s["v"] as? Int, 1, "the app still sees its own host when Hook is not installed")
  }

  func testSetEnabledNeedsABool() {
    let (m, c) = methods()
    XCTAssertEqual(m.call("setEnabled", arguments: nil), .badArguments)
    XCTAssertEqual(m.call("setEnabled", arguments: "yes"), .badArguments)
    XCTAssertEqual(m.call("setEnabled", arguments: ["on": true]), .badArguments, "one form: a plain bool")
    XCTAssertEqual(m.call("setEnabled", arguments: NSNumber(value: 1)), .badArguments)
    XCTAssertFalse(c.enabled)
  }

  func testRefreshRewritesTheStatus() throws {
    let (m, _) = methods()
    let file = state.appendingPathComponent("screen-host/status.json")
    try FileManager.default.removeItem(at: file)
    _ = status(m.call("refresh", arguments: nil))
    XCTAssertTrue(FileManager.default.fileExists(atPath: file.path))
  }

  func testPermissionRequestsOnlyOnTheirOwnCall() {
    let (m, _) = methods()
    _ = m.call("setEnabled", arguments: NSNumber(value: true))
    _ = m.call("refresh", arguments: nil)
    XCTAssertEqual(asked, [], "switching on never prompts")
    XCTAssertEqual(status(m.call("requestScreenRecording", arguments: nil))["v"] as? Int, 1)
    XCTAssertEqual(status(m.call("requestAccessibility", arguments: nil))["v"] as? Int, 1)
    XCTAssertEqual(asked, ["screen", "input"])
  }

  func testUnknownMethod() {
    let (m, _) = methods()
    XCTAssertEqual(m.call("arm", arguments: ["token": "x"]), .notImplemented)
  }

  func testStateDirectoryFromTheLaunchArgumentsComesFirst() {
    let home = URL(fileURLWithPath: "/Users/example")
    let env = ["SHINPHONY_HOOK_STATE_DIR": "/tmp/from-env"]
    func dir(_ args: [String], _ env: [String: String] = env) -> String {
      ScreenHostMethods.stateDirectory(arguments: args, environment: env, home: home).path
    }
    let app = "/Applications/Shinphony Hook.app/Contents/MacOS/Shinphony Hook"
    XCTAssertEqual(dir([app, "--background", "--state-dir", "/tmp/from args"]), "/tmp/from args")
    XCTAssertEqual(dir([app, "--state-dir=/tmp/inline"]), "/tmp/inline")
    XCTAssertEqual(dir([app, "--state-dir", "relative"]), "/tmp/from-env", "only an absolute path counts")
    XCTAssertEqual(dir([app, "--state-dir"]), "/tmp/from-env", "a missing value is ignored")
    XCTAssertEqual(dir([app]), "/tmp/from-env")
    XCTAssertEqual(dir([app], [:]), "/Users/example/.shinphony-agent")
    XCTAssertEqual(dir(["--state-dir", "/tmp/not-an-option"], [:]), "/Users/example/.shinphony-agent",
                   "the program path is never an option")
  }

  func testStateDirectoryIsTheCLIDefaultUnlessOverridden() {
    let home = URL(fileURLWithPath: "/Users/example")
    XCTAssertEqual(ScreenHostMethods.stateDirectory(environment: [:], home: home).path,
                   "/Users/example/.shinphony-agent")
    XCTAssertEqual(ScreenHostMethods.stateDirectory(environment: ["SHINPHONY_HOOK_STATE_DIR": "/tmp/hook-state"],
                                                    home: home).path, "/tmp/hook-state")
    XCTAssertEqual(ScreenHostMethods.stateDirectory(environment: ["SHINPHONY_HOOK_STATE_DIR": "relative"],
                                                    home: home).path,
                   "/Users/example/.shinphony-agent", "only an absolute override counts")
  }
}
