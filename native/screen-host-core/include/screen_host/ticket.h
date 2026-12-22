// Token handoff (docs/screen-host.md): tickets the CLI writes into
// <state>/screen-host/tickets, the host's acks, and the armed tokens.
#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace shs {

// Where a session may bind its UDP media socket (docs/screen-protocol.md ›
// UDP media). The CLI takes bindIp from SSH_CONNECTION (the address sshd
// accepted the session on) and leaves it out for loopback (a reverse tunnel
// such as frp or cloudflared, where UDP cannot follow). Empty: no UDP.
struct UdpBinding {
  std::string bindIp;                 // an IPv4 or IPv6 literal, no zone
  uint16_t portMin = 0, portMax = 0;  // 0, 0: an ephemeral port
  bool enabled() const { return !bindIp.empty(); }
  bool operator==(const UdpBinding&) const = default;
};

struct Ticket {
  std::string token;  // 64 lowercase hex
  std::string nonce;  // 16 lowercase hex
  UdpBinding udp;
};

enum class TicketAck { kOk, kHostOff, kPermissionMissing, kLocked };

bool IsLowerHex(std::string_view s, size_t length);
// "<16 hex>.json" -> the nonce.
std::optional<std::string> TicketNonce(std::string_view name);
// Names the handoff writes: tickets, acks and dot-prefixed temp files.
bool IsHandoffName(std::string_view name);
// {"v":1,"token":"<64 hex>","nonce":"<nonce>"} (any order, JSON whitespace),
// optionally with "bindIp":"<IPv4 or IPv6 literal>" and, with it, both
// "udpPortMin" and "udpPortMax" (1..65535, min <= max). Nothing else.
std::optional<Ticket> ParseTicket(std::string_view json, std::string_view nonce);

// An IPv4 dotted quad (four decimal octets, no leading zeros) or an IPv6
// literal (RFC 4291 text forms, "::" and an embedded IPv4 tail; no zone, no
// brackets) as network-order bytes: *len is 4 or 16.
bool ParseIpLiteral(std::string_view text, uint8_t out[16], size_t* len);
// 127.0.0.0/8, ::1 and ::ffff:127.0.0.0/104.
bool IsLoopbackIp(const uint8_t* ip, size_t len);
std::string AckJson(TicketAck ack);

constexpr int64_t kTicketLifetimeMicros = 60'000'000;

// Armed tokens: each works once, for 60 s; a nonce seen before is refused.
// Thread-safe.
class TokenGate {
 public:
  enum class ArmResult { kArmed, kReplay };
  // Records a nonce; false when it was seen before (replay). Every ticket's
  // nonce is noted, also when the ticket is refused.
  bool NoteNonce(const std::string& nonce);
  // Arms a token whose nonce was just noted, with the ticket's UDP binding.
  void ArmToken(const std::string& token, int64_t nowMicros, UdpBinding udp = {});
  // NoteNonce + ArmToken.
  ArmResult Arm(const std::string& token, const std::string& nonce, int64_t nowMicros, UdpBinding udp = {});
  // Constant-time comparison against every armed token; true uses it up and
  // hands back its UDP binding (when udp is not null).
  bool Consume(std::string_view token, int64_t nowMicros, UdpBinding* udp = nullptr);
  bool HasArmed(int64_t nowMicros);

 private:
  struct Armed {
    std::string token;
    int64_t expiresMicros;
    UdpBinding udp;
  };
  void Expire(int64_t nowMicros);
  std::mutex mu_;
  std::vector<Armed> armed_;
  std::set<std::string> nonces_;
};

#ifdef _WIN32
// Watches <stateDir>\screen-host\tickets. A ticket is opened without
// following reparse points, checked (a regular file with one link, owned by
// this user, an ACL granting nobody but this user, SYSTEM and Administrators,
// in a folder with the same rule), deleted, and only then handed over; the
// handler's answer is written atomically as <nonce>.ack (none = no ack).
// Tickets, acks and temp files older than 60 s are swept.
class TicketWatcher {
 public:
  using Handler = std::function<std::optional<TicketAck>(const Ticket&)>;
  TicketWatcher(std::wstring stateDir, Handler handler);
  ~TicketWatcher();
  TicketWatcher(const TicketWatcher&) = delete;
  TicketWatcher& operator=(const TicketWatcher&) = delete;

  // Creates the owner-only folders when missing, handles waiting tickets and
  // starts watching. False when the folder cannot be made or is not private.
  bool Start();
  void Stop();
  // Handles waiting tickets and sweeps old files now.
  void ScanNow();
  const std::wstring& directory() const { return dir_; }

 private:
  void Run();
  void Scan();
  void Take(const std::wstring& path, const std::string& nonce);
  void WriteAck(const std::string& nonce, TicketAck ack);

  std::wstring hostDir_, dir_;
  Handler handler_;
  std::mutex scanMu_;
  void* stopEvent_ = nullptr;
  void* thread_ = nullptr;
};
#endif

}  // namespace shs
