import Foundation

/// A UDP peer: 4 or 16 address bytes and a port.
public struct ScreenUdpEndpoint: Equatable {
  public var ip: [UInt8]
  public var port: UInt16
  public init(ip: [UInt8], port: UInt16) {
    self.ip = ip
    self.port = port
  }
}

/// The session's UDP media socket (docs/screen-protocol.md › UDP media): it
/// sends datagrams and hands received ones to the closure it was opened with.
public protocol ScreenUdpLink: AnyObject {
  var port: UInt16 { get }
  func send(_ data: Data, to: ScreenUdpEndpoint)
  func close()
}

/// The real socket: bound to the ticket's address only (never the
/// wildcard), non-blocking, no fragmentation, DSCP 0 (the default; never
/// raised, so video never queues ahead of the SSH stream's input).
public final class ScreenSocketUdpLink: ScreenUdpLink {
  public let port: UInt16
  private let fd: Int32
  private let v6: Bool
  private let source: DispatchSourceRead
  private let lock = NSLock()
  private var closed = false
  /// IPV6_DONTFRAG from <netinet6/in6.h> (not exported to Swift).
  private static let ipv6DontFrag: Int32 = 62

  /// nil when the address is not a literal or no port of the range is free.
  public static func open(_ binding: ScreenUdpBinding,
                          deliver: @escaping (Data, ScreenUdpEndpoint) -> Void) -> ScreenSocketUdpLink? {
    guard let ip = binding.address, binding.portMin <= binding.portMax else { return nil }
    let v6 = ip.count == 16
    let first = binding.portMin, last = binding.portMin == 0 ? 0 : binding.portMax
    var port = UInt32(first)
    while port <= UInt32(last) {
      defer { port += 1 }
      let fd = socket(v6 ? AF_INET6 : AF_INET, SOCK_DGRAM, IPPROTO_UDP)
      guard fd >= 0 else { return nil }
      var on: Int32 = 1
      if v6 { setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &on, socklen_t(MemoryLayout<Int32>.size)) }
      guard Self.bind(fd, ip, UInt16(port)), let bound = Self.localPort(fd) else {
        Darwin.close(fd)
        continue
      }
      if v6 {
        setsockopt(fd, IPPROTO_IPV6, Self.ipv6DontFrag, &on, socklen_t(MemoryLayout<Int32>.size))
      } else {
        setsockopt(fd, IPPROTO_IP, IP_DONTFRAG, &on, socklen_t(MemoryLayout<Int32>.size))
      }
      setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, socklen_t(MemoryLayout<Int32>.size))
      _ = fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK)
      _ = fcntl(fd, F_SETFD, FD_CLOEXEC)
      return ScreenSocketUdpLink(fd: fd, v6: v6, port: bound, deliver: deliver)
    }
    return nil
  }

  private init(fd: Int32, v6: Bool, port: UInt16, deliver: @escaping (Data, ScreenUdpEndpoint) -> Void) {
    self.fd = fd
    self.v6 = v6
    self.port = port
    source = DispatchSource.makeReadSource(fileDescriptor: fd,
                                           queue: DispatchQueue(label: "shinphony.screen-host.udp"))
    source.setEventHandler { [fd] in
      var buf = [UInt8](repeating: 0, count: 2048)
      for _ in 0..<64 {
        var ss = sockaddr_storage()
        var len = socklen_t(MemoryLayout<sockaddr_storage>.size)
        let n = withUnsafeMutablePointer(to: &ss) {
          $0.withMemoryRebound(to: Darwin.sockaddr.self, capacity: 1) { recvfrom(fd, &buf, buf.count, 0, $0, &len) }
        }
        if n <= 0 { break }
        if let from = Self.endpoint(ss) { deliver(Data(buf[0..<n]), from) }
      }
    }
    source.setCancelHandler { [fd] in Darwin.close(fd) }
    source.resume()
  }

  deinit { close() }

  public func send(_ data: Data, to: ScreenUdpEndpoint) {
    lock.lock()
    defer { lock.unlock() }
    guard !closed, (to.ip.count == 16) == v6 else { return }
    var ss = Self.storage(to.ip, to.port)
    let len = socklen_t(v6 ? MemoryLayout<sockaddr_in6>.size : MemoryLayout<sockaddr_in>.size)
    // A full send buffer drops the datagram, as the network would.
    _ = data.withUnsafeBytes { bytes in
      withUnsafePointer(to: &ss) {
        $0.withMemoryRebound(to: Darwin.sockaddr.self, capacity: 1) {
          sendto(fd, bytes.baseAddress, bytes.count, 0, $0, len)
        }
      }
    }
  }

  public func close() {
    lock.lock()
    defer { lock.unlock() }
    guard !closed else { return }
    closed = true
    source.cancel()  // closes the descriptor
  }

  private static func storage(_ ip: [UInt8], _ port: UInt16) -> sockaddr_storage {
    var ss = sockaddr_storage()
    withUnsafeMutablePointer(to: &ss) { p in
      if ip.count == 4 {
        p.withMemoryRebound(to: sockaddr_in.self, capacity: 1) { a in
          a.pointee.sin_len = UInt8(MemoryLayout<sockaddr_in>.size)
          a.pointee.sin_family = sa_family_t(AF_INET)
          a.pointee.sin_port = port.bigEndian
          withUnsafeMutableBytes(of: &a.pointee.sin_addr) { $0.copyBytes(from: ip) }
        }
      } else {
        p.withMemoryRebound(to: sockaddr_in6.self, capacity: 1) { a in
          a.pointee.sin6_len = UInt8(MemoryLayout<sockaddr_in6>.size)
          a.pointee.sin6_family = sa_family_t(AF_INET6)
          a.pointee.sin6_port = port.bigEndian
          withUnsafeMutableBytes(of: &a.pointee.sin6_addr) { $0.copyBytes(from: ip) }
        }
      }
    }
    return ss
  }

  private static func bind(_ fd: Int32, _ ip: [UInt8], _ port: UInt16) -> Bool {
    var ss = storage(ip, port)
    let len = socklen_t(ip.count == 4 ? MemoryLayout<sockaddr_in>.size : MemoryLayout<sockaddr_in6>.size)
    return withUnsafePointer(to: &ss) {
      $0.withMemoryRebound(to: Darwin.sockaddr.self, capacity: 1) { Darwin.bind(fd, $0, len) == 0 }
    }
  }

  private static func localPort(_ fd: Int32) -> UInt16? {
    var ss = sockaddr_storage()
    var len = socklen_t(MemoryLayout<sockaddr_storage>.size)
    let ok = withUnsafeMutablePointer(to: &ss) {
      $0.withMemoryRebound(to: Darwin.sockaddr.self, capacity: 1) { getsockname(fd, $0, &len) == 0 }
    }
    guard ok, let e = endpoint(ss) else { return nil }
    return e.port
  }

  private static func endpoint(_ ss: sockaddr_storage) -> ScreenUdpEndpoint? {
    var ss = ss
    switch Int32(ss.ss_family) {
    case AF_INET:
      return withUnsafePointer(to: &ss) {
        $0.withMemoryRebound(to: sockaddr_in.self, capacity: 1) { a in
          var addr = a.pointee.sin_addr
          return ScreenUdpEndpoint(ip: withUnsafeBytes(of: &addr) { Array($0) }, port: UInt16(bigEndian: a.pointee.sin_port))
        }
      }
    case AF_INET6:
      return withUnsafePointer(to: &ss) {
        $0.withMemoryRebound(to: sockaddr_in6.self, capacity: 1) { a in
          var addr = a.pointee.sin6_addr
          return ScreenUdpEndpoint(ip: withUnsafeBytes(of: &addr) { Array($0) },
                                   port: UInt16(bigEndian: a.pointee.sin6_port))
        }
      }
    default:
      return nil
    }
  }
}
