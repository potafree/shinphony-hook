#include "screen_host/udp_socket.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <thread>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <bcrypt.h>
#ifndef SIO_UDP_CONNRESET
// mstcpip.h defines it only for some _WIN32_WINNT settings (Winsock IOCTLs
// documentation: _WSAIOW(IOC_VENDOR, 12)).
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/random.h>
#endif
#endif

namespace shs::udp {

namespace {

#ifdef _WIN32
using Native = SOCKET;
const Native kInvalid = INVALID_SOCKET;
void CloseNative(Native s) { closesocket(s); }
void InitNet() {
  static const bool once = [] {
    WSADATA d;
    return WSAStartup(MAKEWORD(2, 2), &d) == 0;
  }();
  (void)once;
}
#else
using Native = int;
const Native kInvalid = -1;
void CloseNative(Native s) { close(s); }
void InitNet() {}
#endif

Native ToNative(uintptr_t h) { return static_cast<Native>(h); }

// Best effort: no fragmentation (datagrams are at most 1200 bytes, so a
// path with a smaller MTU drops them and the client falls back, instead of
// the fragments losing twice as often), and DSCP 0. Failures are ignored.
void Tune(Native s, bool v6) {
#ifdef _WIN32
  DWORD on = 1;
  if (v6) {
    setsockopt(s, IPPROTO_IPV6, IPV6_DONTFRAG, reinterpret_cast<const char*>(&on), sizeof on);
  } else {
    setsockopt(s, IPPROTO_IP, IP_DONTFRAGMENT, reinterpret_cast<const char*>(&on), sizeof on);
  }
  u_long nb = 1;
  ioctlsocket(s, FIONBIO, &nb);
  // A client that went away answers with ICMP port unreachable; without
  // this Windows fails the next recvfrom with WSAECONNRESET.
  BOOL off = FALSE;
  DWORD ret = 0;
  WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, nullptr, 0, &ret, nullptr, nullptr);
#else
  int on = 1;
  if (v6) {
#ifdef IPV6_DONTFRAG
    setsockopt(s, IPPROTO_IPV6, IPV6_DONTFRAG, &on, sizeof on);
#endif
  } else {
#if defined(IP_MTU_DISCOVER) && defined(IP_PMTUDISC_DO)
    int mode = IP_PMTUDISC_DO;
    setsockopt(s, IPPROTO_IP, IP_MTU_DISCOVER, &mode, sizeof mode);
#elif defined(IP_DONTFRAG)
    setsockopt(s, IPPROTO_IP, IP_DONTFRAG, &on, sizeof on);
#endif
  }
  (void)on;
  fcntl(s, F_SETFL, fcntl(s, F_GETFL) | O_NONBLOCK);
  fcntl(s, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
  setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
#endif
#endif
  // DSCP 0 (best effort) is the default; it is never raised (WMM AC_VI
  // would put video ahead of the SSH stream's input).
}

void ToSockaddr(const uint8_t* ip, size_t len, uint16_t port, sockaddr_storage* ss, socklen_t* ssLen) {
  std::memset(ss, 0, sizeof *ss);
  if (len == 4) {
    auto* a = reinterpret_cast<sockaddr_in*>(ss);
    a->sin_family = AF_INET;
    a->sin_port = htons(port);
    std::memcpy(&a->sin_addr, ip, 4);
    *ssLen = sizeof(sockaddr_in);
  } else {
    auto* a = reinterpret_cast<sockaddr_in6*>(ss);
    a->sin6_family = AF_INET6;
    a->sin6_port = htons(port);
    std::memcpy(&a->sin6_addr, ip, 16);
    *ssLen = sizeof(sockaddr_in6);
  }
}

bool FromSockaddr(const sockaddr_storage& ss, Endpoint* e) {
  *e = Endpoint{};
  if (ss.ss_family == AF_INET) {
    const auto* a = reinterpret_cast<const sockaddr_in*>(&ss);
    std::memcpy(e->ip.data(), &a->sin_addr, 4);
    e->ipLen = 4;
    e->port = ntohs(a->sin_port);
    return true;
  }
  if (ss.ss_family == AF_INET6) {
    const auto* a = reinterpret_cast<const sockaddr_in6*>(&ss);
    std::memcpy(e->ip.data(), &a->sin6_addr, 16);
    e->ipLen = 16;
    e->port = ntohs(a->sin6_port);
    return true;
  }
  return false;
}

}  // namespace

UdpSocket::~UdpSocket() { Close(); }

bool UdpSocket::Open(const uint8_t* ip, size_t ipLen, uint16_t portMin, uint16_t portMax) {
  Close();
  if (!ip || (ipLen != 4 && ipLen != 16)) return false;
  if (portMin > portMax) return false;
  InitNet();
  v6_ = ipLen == 16;
  const uint16_t first = portMin, last = portMin == 0 ? 0 : portMax;
  for (uint32_t port = first; port <= last; ++port) {
    const Native s = socket(v6_ ? AF_INET6 : AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == kInvalid) return false;
#ifdef _WIN32
    // Never share a port another program holds.
    BOOL excl = TRUE;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof excl);
#endif
    if (v6_) {
      int only = 1;  // the address is IPv6: no mapped IPv4 on this socket
      setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&only), sizeof only);
    }
    sockaddr_storage ss;
    socklen_t len = 0;
    ToSockaddr(ip, ipLen, static_cast<uint16_t>(port), &ss, &len);
    if (bind(s, reinterpret_cast<sockaddr*>(&ss), len) == 0) {
      sockaddr_storage bound;
      socklen_t blen = sizeof bound;
      Endpoint e;
      if (getsockname(s, reinterpret_cast<sockaddr*>(&bound), &blen) == 0 && FromSockaddr(bound, &e)) {
        Tune(s, v6_);
        h_ = static_cast<uintptr_t>(s);
        open_ = true;
        port_ = e.port;
        return true;
      }
    }
    CloseNative(s);
  }
  return false;
}

bool UdpSocket::SendTo(const Endpoint& to, const uint8_t* data, size_t size) {
  if (!open_ || (to.ipLen == 16) != v6_) return false;
  sockaddr_storage ss;
  socklen_t len = 0;
  ToSockaddr(to.ip.data(), to.ipLen, to.port, &ss, &len);
#ifdef _WIN32
  const int n = sendto(ToNative(h_), reinterpret_cast<const char*>(data), static_cast<int>(size), 0,
                       reinterpret_cast<sockaddr*>(&ss), len);
#else
  ssize_t n;
  do {
    n = sendto(ToNative(h_), data, size, 0, reinterpret_cast<sockaddr*>(&ss), len);
  } while (n < 0 && errno == EINTR);
#endif
  // A full send buffer drops the datagram, as the network would: FEC, NACKs
  // and the rate controller deal with it.
  return n == static_cast<decltype(n)>(size);
}

int UdpSocket::Recv(uint8_t* buf, size_t cap, Endpoint* from, int timeoutMs) {
  if (!open_) return -1;
  const Native s = ToNative(h_);
#ifdef _WIN32
  WSAPOLLFD p{s, POLLRDNORM, 0};
  const int r = WSAPoll(&p, 1, timeoutMs);
  if (r < 0) return -1;
  if (r == 0) return 0;
  sockaddr_storage ss;
  int len = sizeof ss;
  const int n = recvfrom(s, reinterpret_cast<char*>(buf), static_cast<int>(cap), 0, reinterpret_cast<sockaddr*>(&ss),
                         &len);
  if (n < 0) {
    const int e = WSAGetLastError();
    return e == WSAEWOULDBLOCK || e == WSAECONNRESET || e == WSAEMSGSIZE ? 0 : -1;
  }
#else
  pollfd p{s, POLLIN, 0};
  int r;
  do {
    r = poll(&p, 1, timeoutMs);
  } while (r < 0 && errno == EINTR);
  if (r < 0) return -1;
  if (r == 0) return 0;
  sockaddr_storage ss;
  socklen_t len = sizeof ss;
  const ssize_t n = recvfrom(s, buf, cap, 0, reinterpret_cast<sockaddr*>(&ss), &len);
  if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == ECONNREFUSED ? 0 : -1;
#endif
  if (n == 0) return 0;  // an empty datagram: nothing for us
  if (!FromSockaddr(ss, from)) return 0;
  return static_cast<int>(n);
}

void UdpSocket::Close() {
  if (!open_) return;
  CloseNative(ToNative(h_));
  open_ = false;
  port_ = 0;
}

namespace {

class ThreadLink : public UdpLink {
 public:
  explicit ThreadLink(DatagramHandler handler) : handler_(std::move(handler)) {}
  ~ThreadLink() override {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
    socket_.Close();
  }
  bool Open(const UdpBinding& b) {
    uint8_t ip[16];
    size_t len = 0;
    if (!ParseIpLiteral(b.bindIp, ip, &len)) return false;
    if (!socket_.Open(ip, len, b.portMin, b.portMax)) return false;
    thread_ = std::thread([this] { Run(); });
    return true;
  }
  uint16_t port() const override { return socket_.port(); }
  bool SendTo(const Endpoint& to, const uint8_t* data, size_t size) override {
    return socket_.SendTo(to, data, size);
  }

 private:
  void Run() {
    std::vector<uint8_t> buf(2048);
    while (!stop_) {
      Endpoint from;
      // Short waits so the destructor never waits long for the thread.
      const int n = socket_.Recv(buf.data(), buf.size(), &from, 50);
      if (n < 0) break;
      if (n == 0) continue;
      handler_(std::vector<uint8_t>(buf.begin(), buf.begin() + n), from);
    }
  }

  DatagramHandler handler_;
  UdpSocket socket_;
  std::atomic<bool> stop_{false};
  std::thread thread_;
};

}  // namespace

std::unique_ptr<UdpLink> OpenUdpLink(const UdpBinding& binding, DatagramHandler onDatagram) {
  if (!binding.enabled() || !onDatagram) return nullptr;
  auto link = std::make_unique<ThreadLink>(std::move(onDatagram));
  if (!link->Open(binding)) return nullptr;
  return link;
}

bool SecureRandom(uint8_t* out, size_t size) {
  if (size == 0) return true;
  if (!out) return false;
#ifdef _WIN32
  return BCRYPT_SUCCESS(BCryptGenRandom(nullptr, out, static_cast<ULONG>(size), BCRYPT_USE_SYSTEM_PREFERRED_RNG));
#elif defined(__APPLE__)
  arc4random_buf(out, size);
  return true;
#elif defined(__linux__)
  size_t got = 0;
  while (got < size) {
    const ssize_t n = getrandom(out + got, size - got, 0);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    got += static_cast<size_t>(n);
  }
  return true;
#else
  arc4random_buf(out, size);
  return true;
#endif
}

}  // namespace shs::udp
