// Small blocking TCP helpers over POSIX sockets and Winsock 2, IPv4 only:
// what the probe and its tests' mock host need.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace shs::net {

#ifdef _WIN32
using Handle = uintptr_t;  // SOCKET
#else
using Handle = int;
#endif

// Winsock needs WSAStartup before any socket call; no-op elsewhere. Safe to
// call more than once.
void Init();

class Socket {
 public:
  Socket() = default;
  explicit Socket(Handle h) : h_(h), open_(true) {}
  ~Socket() { Close(); }
  Socket(Socket&& o) noexcept { *this = static_cast<Socket&&>(o); }
  Socket& operator=(Socket&& o) noexcept;
  Socket(const Socket&) = delete;
  Socket& operator=(const Socket&) = delete;

  // Connects to an IPv4 address within the timeout; sets TCP_NODELAY.
  static Socket Connect(const std::string& ipv4, int port, int timeoutMs);

  bool valid() const { return open_; }
  // Sends all of it; false on error.
  bool SendAll(const uint8_t* data, size_t size);
  // > 0 bytes read, 0 the peer closed, -1 nothing within the timeout, -2 error.
  int Recv(uint8_t* data, size_t size, int timeoutMs);
  // No more sends (FIN); receiving still works.
  void ShutdownSend();
  void Close();

 private:
  Handle h_{};
  bool open_ = false;
};

// A listener on 127.0.0.1 (port 0: any free port).
class Listener {
 public:
  Listener() = default;
  ~Listener() { Close(); }
  Listener(const Listener&) = delete;
  Listener& operator=(const Listener&) = delete;

  bool Listen(int port);
  int port() const { return port_; }
  // An accepted connection, or an invalid socket after the timeout.
  Socket Accept(int timeoutMs);
  void Close();

 private:
  Handle h_{};
  bool open_ = false;
  int port_ = 0;
};

}  // namespace shs::net
