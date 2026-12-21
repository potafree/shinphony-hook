#include "probe_net.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <climits>
#include <mutex>

namespace shs::net {

namespace {

#ifdef _WIN32
constexpr Handle kBad = static_cast<Handle>(INVALID_SOCKET);
int PollOne(Handle h, short events, int timeoutMs) {
  WSAPOLLFD p{};
  p.fd = static_cast<SOCKET>(h);
  p.events = events;
  return WSAPoll(&p, 1, timeoutMs);
}
void CloseHandle_(Handle h) { closesocket(static_cast<SOCKET>(h)); }
void SetBlocking(Handle h, bool blocking) {
  u_long nb = blocking ? 0 : 1;
  ioctlsocket(static_cast<SOCKET>(h), FIONBIO, &nb);
}
bool InProgress() { return WSAGetLastError() == WSAEWOULDBLOCK; }
// select, not WSAPoll: older WSAPoll does not report a refused connect.
bool WaitConnected(Handle h, int timeoutMs) {
  fd_set w, e;
  FD_ZERO(&w);
  FD_ZERO(&e);
  FD_SET(static_cast<SOCKET>(h), &w);
  FD_SET(static_cast<SOCKET>(h), &e);
  timeval tv{timeoutMs / 1000, (timeoutMs % 1000) * 1000};
  return select(0, nullptr, &w, &e, &tv) > 0 && FD_ISSET(static_cast<SOCKET>(h), &w);
}
#else
constexpr Handle kBad = -1;
int PollOne(Handle h, short events, int timeoutMs) {
  pollfd p{};
  p.fd = h;
  p.events = events;
  int r;
  do {
    r = poll(&p, 1, timeoutMs);
  } while (r < 0 && errno == EINTR);
  return r;
}
void CloseHandle_(Handle h) { close(h); }
void SetBlocking(Handle h, bool blocking) {
  const int flags = fcntl(h, F_GETFL, 0);
  fcntl(h, F_SETFL, blocking ? (flags & ~O_NONBLOCK) : (flags | O_NONBLOCK));
}
bool InProgress() { return errno == EINPROGRESS; }
bool WaitConnected(Handle h, int timeoutMs) { return PollOne(h, POLLOUT, timeoutMs) > 0; }
#endif

Handle NewTcp() {
  const Handle h = static_cast<Handle>(socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
#if defined(__APPLE__)
  if (h != kBad) {
    int one = 1;  // a write to a closed peer returns EPIPE instead of a signal
    setsockopt(h, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
  }
#endif
  return h;
}

sockaddr_in Address(const std::string& ipv4, int port, bool* ok) {
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(static_cast<uint16_t>(port));
  *ok = port > 0 && port < 65536 && inet_pton(AF_INET, ipv4.c_str(), &a.sin_addr) == 1;
  return a;
}

}  // namespace

void Init() {
#ifdef _WIN32
  static std::once_flag once;
  std::call_once(once, [] {
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
  });
#endif
}

Socket& Socket::operator=(Socket&& o) noexcept {
  if (this != &o) {
    Close();
    h_ = o.h_;
    open_ = o.open_;
    o.open_ = false;
  }
  return *this;
}

Socket Socket::Connect(const std::string& ipv4, int port, int timeoutMs) {
  Init();
  bool ok = false;
  const sockaddr_in a = Address(ipv4, port, &ok);
  if (!ok) return Socket();
  const Handle h = NewTcp();
  if (h == kBad) return Socket();
  Socket s(h);
  SetBlocking(h, false);
  if (connect(h, reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0) {
    if (!InProgress() || !WaitConnected(h, timeoutMs)) return Socket();
    int err = 0;
    socklen_t len = sizeof err;
    if (getsockopt(h, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len) != 0 || err != 0) return Socket();
  }
  SetBlocking(h, true);
  int one = 1;
  setsockopt(h, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
  return s;
}

bool Socket::SendAll(const uint8_t* data, size_t size) {
  if (!open_) return false;
  while (size > 0) {
    const int chunk = static_cast<int>(size > INT_MAX ? INT_MAX : size);
#ifdef _WIN32
    const int n = send(static_cast<SOCKET>(h_), reinterpret_cast<const char*>(data), chunk, 0);
#elif defined(MSG_NOSIGNAL)
    const int n = static_cast<int>(send(h_, data, static_cast<size_t>(chunk), MSG_NOSIGNAL));
#else
    const int n = static_cast<int>(send(h_, data, static_cast<size_t>(chunk), 0));
#endif
    if (n <= 0) {
#ifndef _WIN32
      if (n < 0 && errno == EINTR) continue;
#endif
      return false;
    }
    data += n;
    size -= static_cast<size_t>(n);
  }
  return true;
}

int Socket::Recv(uint8_t* data, size_t size, int timeoutMs) {
  if (!open_) return -2;
  const int r = PollOne(h_, POLLIN, timeoutMs);
  if (r == 0) return -1;
  if (r < 0) return -2;
  const int chunk = static_cast<int>(size > INT_MAX ? INT_MAX : size);
#ifdef _WIN32
  const int n = recv(static_cast<SOCKET>(h_), reinterpret_cast<char*>(data), chunk, 0);
#else
  int n;
  do {
    n = static_cast<int>(recv(h_, data, static_cast<size_t>(chunk), 0));
  } while (n < 0 && errno == EINTR);
#endif
  return n < 0 ? -2 : n;
}

void Socket::ShutdownSend() {
#ifdef _WIN32
  if (open_) shutdown(static_cast<SOCKET>(h_), SD_SEND);
#else
  if (open_) shutdown(h_, SHUT_WR);
#endif
}

void Socket::Close() {
  if (open_) CloseHandle_(h_);
  open_ = false;
}

bool Listener::Listen(int port) {
  Init();
  Close();
  bool ok = false;
  sockaddr_in a = Address("127.0.0.1", port == 0 ? 1 : port, &ok);
  if (!ok) return false;
  if (port == 0) a.sin_port = 0;
  const Handle h = NewTcp();
  if (h == kBad) return false;
  h_ = h;
  open_ = true;
  if (bind(h, reinterpret_cast<const sockaddr*>(&a), sizeof a) != 0 || listen(h, 4) != 0) {
    Close();
    return false;
  }
  sockaddr_in bound{};
  socklen_t len = sizeof bound;
  if (getsockname(h, reinterpret_cast<sockaddr*>(&bound), &len) != 0) {
    Close();
    return false;
  }
  port_ = ntohs(bound.sin_port);
  return true;
}

Socket Listener::Accept(int timeoutMs) {
  if (!open_ || PollOne(h_, POLLIN, timeoutMs) <= 0) return Socket();
  const Handle c = static_cast<Handle>(accept(h_, nullptr, nullptr));
  if (c == kBad) return Socket();
#if defined(__APPLE__)
  int one = 1;
  setsockopt(c, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
  int nodelay = 1;
  setsockopt(c, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof nodelay);
  return Socket(c);
}

void Listener::Close() {
  if (open_) CloseHandle_(h_);
  open_ = false;
  port_ = 0;
}

}  // namespace shs::net
