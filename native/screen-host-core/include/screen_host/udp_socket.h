// The UDP media socket of one session, on POSIX sockets and Winsock 2: a
// non-blocking datagram socket bound to the address the SSH session came in
// on (UdpBinding::bindIp), on an ephemeral port or the first free port of a
// configured range. DSCP stays 0 (best effort, the same Wi-Fi access
// category as the SSH stream, so video never jumps ahead of input), and
// don't-fragment is asked for where the platform has it (datagrams are at
// most 1200 bytes).
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "screen_host/ticket.h"
#include "screen_host/udp_session.h"

namespace shs::udp {

// The session's view of its socket: sending only. Datagrams that arrive are
// handed to the callback given to OpenUdpLink.
class UdpLink {
 public:
  virtual ~UdpLink() = default;
  virtual uint16_t port() const = 0;
  virtual bool SendTo(const Endpoint& to, const uint8_t* data, size_t size) = 0;
};

// Polled by its owner (the probe, tests).
class UdpSocket {
 public:
  UdpSocket() = default;
  ~UdpSocket();
  UdpSocket(const UdpSocket&) = delete;
  UdpSocket& operator=(const UdpSocket&) = delete;

  // Binds ip (4 or 16 bytes) on port 0 or the first free port of
  // [portMin, portMax]. False when the socket cannot be made or no port is free.
  bool Open(const uint8_t* ip, size_t ipLen, uint16_t portMin = 0, uint16_t portMax = 0);
  bool open() const { return open_; }
  uint16_t port() const { return port_; }
  bool SendTo(const Endpoint& to, const uint8_t* data, size_t size);
  // > 0 bytes received into buf (*from set), 0 nothing within timeoutMs
  // (0: do not wait), -1 error or closed.
  int Recv(uint8_t* buf, size_t cap, Endpoint* from, int timeoutMs);
  void Close();

 private:
  uintptr_t h_ = 0;
  bool open_ = false;
  bool v6_ = false;
  uint16_t port_ = 0;
};

using DatagramHandler = std::function<void(std::vector<uint8_t> data, Endpoint from)>;

// A socket bound as the binding says, with a thread that hands every
// datagram to onDatagram until the link is destroyed. Null when the binding
// has no address or nothing could be bound.
std::unique_ptr<UdpLink> OpenUdpLink(const UdpBinding& binding, DatagramHandler onDatagram);

// Cryptographically secure random bytes (arc4random_buf, getrandom,
// BCryptGenRandom). False when the system has none to give.
bool SecureRandom(uint8_t* out, size_t size);

}  // namespace shs::udp
