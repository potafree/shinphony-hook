import ShsUdpCore
import ShsUdpTestClient
import XCTest
@testable import ShinphonyScreenHost

/// UDP media v1 on the macOS host (docs/screen-protocol.md › UDP media): the
/// wire messages, the ticket's binding, and ScreenHostSession driving the
/// shared C++ host (screen-host-core's shs_udp.h) over a fake socket.
final class ScreenHostUdpWireTests: XCTestCase {
  func testUdpControlMessagesHaveTheCoreBytes() throws {
    let secret = Data((0..<32).map { UInt8(0xC0 + $0) })
    let offer = ScreenHostMessage.udpOffer(udpVersion: 1, port: 47320, sessionId: 0x1112_1314_1516_1718,
                                           masterSecret: secret, maxUdpPayload: 1200, flags: 1)
    var payload = Data([0, 1, 0xB8, 0xD8, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18])
    payload.append(secret)
    payload.append(contentsOf: [0x04, 0xB0, 0x01])
    XCTAssertEqual(offer.encoded(), Data([0x90, 0, 0, 0, 47]) + payload)
    XCTAssertEqual(ScreenHostMessage.hostUdpDeactivate(sessionId: 0x1112_1314_1516_1718, lastDecodedFrameSeq: 7,
                                                       reason: 1).encoded(),
                   Data([0x91, 0, 0, 0, 13, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0, 0, 0, 7, 1]))
    XCTAssertEqual(ScreenHostMessage.videoFrameSeq(captureMicros: 0x10, keyframe: true, frameSeq: 0x0102_0304,
                                                   data: Data([0, 0, 0, 1, 0x26])).encoded(),
                   Data([0x83, 0, 0, 0, 18, 0, 0, 0, 0, 0, 0, 0, 0x10, 3, 1, 2, 3, 4, 0, 0, 0, 1, 0x26]))
    let client: [ScreenHostMessage] = [
      .udpActivate(sessionId: 0x0102_0304_0506_0708, generation: 2, probeNonce: 0x0909_0909_0909_0909,
                   pathToken: 0xA0B0_C0D0),
      .udpDeactivate(sessionId: 0x0102_0304_0506_0708, lastDecodedFrameSeq: 418, reason: 3),
      .tcpMediaFeedback(lastDecodedFrameSeq: 9, ackedVideoBytes: 65536, receivedKbps: 8000, owdGradientUs: -10),
    ]
    let bytes = client.reduce(into: Data()) { $0.append($1.encoded()) }
    XCTAssertEqual(bytes.prefix(27), Data([0x28, 0, 0, 0, 22, 1, 2, 3, 4, 5, 6, 7, 8, 0, 2, 9, 9, 9, 9, 9, 9, 9, 9,
                                           0xA0, 0xB0, 0xC0, 0xD0]))
    XCTAssertEqual(try ScreenHostReader().feed(bytes), client)
    // A frame with HAS_FRAME_SEQ reads back with its sequence number.
    let frame = ScreenHostMessage.videoFrameSeq(captureMicros: 5, keyframe: false, frameSeq: 9, data: Data([1]))
    XCTAssertEqual(try ScreenHostReader().feed(frame.encoded()), [frame])
    XCTAssertEqual(try ScreenHostReader().feed(offer.encoded()), [offer])
  }

  func testTheCoreHostIsLinked() {
    XCTAssertEqual(shs_udp_abi_version(), 2)
    var secret = [UInt8](repeating: 7, count: 32)
    let host = shs_udp_host_create(&secret, 42, nil)
    XCTAssertNotNil(host)
    var stats = shs_udp_stats()
    shs_udp_host_stats_get(host, &stats)
    XCTAssertEqual(stats.path_validated, 0)
    XCTAssertGreaterThan(stats.encoder_target_bps, 0)
    shs_udp_host_destroy(host)
  }

  func testTicketCarriesTheUdpBinding() throws {
    let dir = FileManager.default.temporaryDirectory.appendingPathComponent("udp-ticket-\(UUID().uuidString)")
    try FileManager.default.createDirectory(at: dir, withIntermediateDirectories: true)
    defer { try? FileManager.default.removeItem(at: dir) }
    let token = String(repeating: "ab", count: 32), nonce = "0123456789abcdef"
    func read(_ extra: String) throws -> ScreenHostTicket? {
      let url = dir.appendingPathComponent("\(nonce).json")
      try? FileManager.default.removeItem(at: url)
      try Data(#"{"v":1,"token":"\#(token)","nonce":"\#(nonce)"\#(extra)}"#.utf8).write(to: url)
      try FileManager.default.setAttributes([.posixPermissions: 0o600], ofItemAtPath: url.path)
      return ScreenHostTicketWatcher.readTicket(url.path, nonce: nonce)
    }
    XCTAssertEqual(try read("")?.udp, nil)
    XCTAssertEqual(try read(#","bindIp":"192.0.2.25""#)?.udp, ScreenUdpBinding(bindIp: "192.0.2.25"))
    XCTAssertEqual(try read(#","bindIp":"2001:db8::7","udpPortMin":47320,"udpPortMax":47329"#)?.udp,
                   ScreenUdpBinding(bindIp: "2001:db8::7", portMin: 47320, portMax: 47329))
    for bad in [#","bindIp":"example.invalid""#, #","bindIp":"fe80::1%en0""#, #","udpPortMin":1,"udpPortMax":2"#,
                #","bindIp":"192.0.2.1","udpPortMin":47330,"udpPortMax":47320"#, #","bindIp":"192.0.2.1","x":1"#] {
      XCTAssertNil(try read(bad), bad)
    }
  }
}

/// A socket that records what the session sends and lets the test deliver
/// datagrams.
final class FakeUdpLink: ScreenUdpLink {
  let port: UInt16
  private let lock = NSLock()
  private var _sent: [(Data, ScreenUdpEndpoint)] = []
  private(set) var closed = false
  var deliver: ((Data, ScreenUdpEndpoint) -> Void)?
  init(port: UInt16) { self.port = port }
  func send(_ data: Data, to: ScreenUdpEndpoint) { lock.lock(); _sent.append((data, to)); lock.unlock() }
  func close() { lock.lock(); closed = true; lock.unlock() }
  var sent: [(Data, ScreenUdpEndpoint)] { lock.lock(); defer { lock.unlock() }; return _sent }
  var videoDatagrams: Int {
    sent.filter { $0.0.count > 1 && ($0.0[1] & 0x0f == 3 || $0.0[1] & 0x0f == 4) }.count
  }
}

final class ScreenHostUdpSessionTests: XCTestCase {
  private var source: FakeFrameSource!
  private var host: ScreenHostSession!
  private var links: [FakeUdpLink] = []
  private let lock = NSLock()
  private var messages: [ScreenHostMessage] = []
  private let reader = ScreenHostReader()

  private func waitUntil(_ what: String, timeout: TimeInterval = 10, _ condition: () -> Bool) {
    let end = Date().addingTimeInterval(timeout)
    while !condition() {
      if Date() > end { XCTFail("timed out: \(what)"); return }
      RunLoop.current.run(until: Date().addingTimeInterval(0.01))
    }
  }

  private var received: [ScreenHostMessage] { lock.lock(); defer { lock.unlock() }; return messages }

  private func start(udp: Bool = true) {
    source = FakeFrameSource()
    host = ScreenHostSession(source: source, sink: FakeInputSink(), authorize: { $0 == "tok" ? nil : .auth },
                             send: { [unowned self] data in
                               lock.lock()
                               messages += (try? reader.feed(data)) ?? []
                               lock.unlock()
                             })
    if udp {
      host.openUdp = { [unowned self] deliver in
        let link = FakeUdpLink(port: UInt16(47320 + links.count))
        link.deliver = deliver
        links.append(link)
        return link
      }
    }
    host.receive(ScreenHostMessage.hello(version: 1, token: "tok", maxWidth: 0, maxHeight: 0).encoded())
  }

  override func tearDown() { host?.close() }

  private var offer: (port: UInt16, sessionId: UInt64, secret: [UInt8])? {
    for m in received {
      if case let .udpOffer(_, port, id, secret, _, _) = m { return (port, id, [UInt8](secret)) }
    }
    return nil
  }

  private var tcpFrames: [ScreenHostMessage] {
    received.filter {
      switch $0 {
      case .videoFrame, .videoFrameSeq: return true
      default: return false
      }
    }
  }

  func testNoSocketNoOfferAndPlainFrames() {
    start(udp: false)
    waitUntil("welcome") { received.contains { if case .welcome = $0 { true } else { false } } }
    source.push(r: 9, g: 9, b: 9)
    waitUntil("frame") { !tcpFrames.isEmpty }
    XCTAssertNil(offer)
    if case .videoFrame = tcpFrames[0] {} else { XCTFail("old VideoFrame expected: \(tcpFrames[0])") }
  }

  func testOfferAfterWelcomeProbeActivateAndVideoOverUdp() throws {
    start()
    waitUntil("offer") { offer != nil }
    let o = try XCTUnwrap(offer)
    let types = received.map { $0.encoded()[0] }
    XCTAssertEqual(Array(types.prefix(3)), [0x86, 0x80, 0x90], "Accepted, Welcome, UdpOffer")
    XCTAssertEqual(o.port, 47320)
    // The client speaks UDP: frames carry frame_seq.
    host.receive(ScreenHostMessage.tcpMediaFeedback(lastDecodedFrameSeq: 0, ackedVideoBytes: 0, receivedKbps: 0,
                                                    owdGradientUs: 0).encoded())
    source.push(r: 200, g: 0, b: 0)
    waitUntil("first frame over SSH") { !tcpFrames.isEmpty }
    guard case let .videoFrameSeq(_, _, seq, _) = tcpFrames[0] else { return XCTFail("\(tcpFrames[0])") }
    XCTAssertEqual(seq, 1)

    // Probe: exactly one PROBE_ACK of the same size, nothing else.
    var secret = o.secret
    let client = try XCTUnwrap(shs_test_client_create(&secret, o.sessionId))
    defer { shs_test_client_destroy(client) }
    var dg = [UInt8](repeating: 0, count: 1200)
    let n = shs_test_client_probe(client, 77, 1_000, &dg)
    let from = ScreenUdpEndpoint(ip: [192, 0, 2, 7], port: 50000)
    links[0].deliver?(Data(dg[0..<n]), from)
    waitUntil("probe ack") { links[0].sent.count == 1 }
    XCTAssertEqual(links[0].sent[0].0.count, n)
    XCTAssertEqual(links[0].sent[0].1, from)
    source.push(r: 0, g: 200, b: 0)
    waitUntil("second frame over SSH") { tcpFrames.count >= 2 }
    XCTAssertEqual(links[0].videoDatagrams, 0, "no video before the path token")
    var ack = [UInt8](links[0].sent[0].0)
    var token: UInt32 = 0
    XCTAssertEqual(shs_test_client_receive(client, &ack, ack.count, 2_000, &token), 1)

    host.receive(ScreenHostMessage.udpActivate(sessionId: o.sessionId, generation: 1, probeNonce: 77,
                                               pathToken: token).encoded())
    let framesOverTcp = tcpFrames.count
    for i in 0..<5 {
      source.push(r: UInt8(40 * i), g: 0, b: 200)
      RunLoop.current.run(until: Date().addingTimeInterval(0.05))
    }
    waitUntil("video over UDP") { links[0].videoDatagrams > 0 }
    XCTAssertEqual(tcpFrames.count, framesOverTcp, "frames go over UDP now")
    XCTAssertTrue(links[0].sent.allSatisfy { $0.1 == from })
    // Every datagram opens with the client's keys.
    for (data, _) in links[0].sent.dropFirst() {
      var d = [UInt8](data)
      XCTAssertGreaterThanOrEqual(shs_test_client_receive(client, &d, d.count, 3_000, &token), 2)
    }

    // The client goes back to SSH: frames come over SSH again, with the next seq.
    host.receive(ScreenHostMessage.udpDeactivate(sessionId: o.sessionId, lastDecodedFrameSeq: 0, reason: 4).encoded())
    source.push(r: 1, g: 2, b: 3)
    waitUntil("SSH again") { tcpFrames.count > framesOverTcp }
    guard case let .videoFrameSeq(_, key, next, _) = tcpFrames.last! else { return XCTFail() }
    XCTAssertGreaterThan(next, 3)
    XCTAssertTrue(key, "frames went missing: a recovery keyframe")

    // Pause closes the socket; Resume offers fresh keys on a new one.
    host.receive(ScreenHostMessage.pause.encoded())
    waitUntil("socket closed") { links[0].closed }
    host.receive(ScreenHostMessage.resume.encoded())
    waitUntil("second offer") { received.filter { if case .udpOffer = $0 { true } else { false } }.count == 2 }
    XCTAssertEqual(links.count, 2)
  }
}
