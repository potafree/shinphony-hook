#include "screen_host/ticket.h"

#include <algorithm>
#include <map>

namespace shs {

bool IsLowerHex(std::string_view s, size_t length) {
  return s.size() == length &&
         std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

std::optional<std::string> TicketNonce(std::string_view name) {
  constexpr std::string_view kSuffix = ".json";
  if (name.size() != 16 + kSuffix.size() || name.substr(16) != kSuffix) return std::nullopt;
  if (!IsLowerHex(name.substr(0, 16), 16)) return std::nullopt;
  return std::string(name.substr(0, 16));
}

bool IsHandoffName(std::string_view name) {
  if (name.size() > 1 && name[0] == '.' && name.size() >= 4 && name.substr(name.size() - 4) == ".tmp") return true;
  for (std::string_view suffix : {std::string_view(".json"), std::string_view(".ack")}) {
    if (name.size() == 16 + suffix.size() && name.substr(16) == suffix) return IsLowerHex(name.substr(0, 16), 16);
  }
  return false;
}

namespace {

// A strict reader for the one ticket shape: an object of string keys whose
// values are plain strings (no escapes) or non-negative integers.
class TicketJson {
 public:
  explicit TicketJson(std::string_view s) : s_(s) {}

  bool Parse(std::map<std::string, std::string>* strings, std::map<std::string, long long>* numbers) {
    Space();
    if (!Eat('{')) return false;
    Space();
    if (Eat('}')) return Done();
    for (;;) {
      std::string key;
      if (!String(&key)) return false;
      if (strings->count(key) || numbers->count(key)) return false;  // repeated key
      Space();
      if (!Eat(':')) return false;
      Space();
      if (Peek() == '"') {
        std::string value;
        if (!String(&value)) return false;
        (*strings)[key] = value;
      } else {
        long long value = 0;
        if (!Integer(&value)) return false;
        (*numbers)[key] = value;
      }
      Space();
      if (Eat('}')) return Done();
      if (!Eat(',')) return false;
      Space();
    }
  }

 private:
  char Peek() const { return i_ < s_.size() ? s_[i_] : '\0'; }
  bool Eat(char c) {
    if (Peek() != c) return false;
    ++i_;
    return true;
  }
  void Space() {
    while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\t' || s_[i_] == '\n' || s_[i_] == '\r')) ++i_;
  }
  bool Done() {
    Space();
    return i_ == s_.size();
  }
  bool String(std::string* out) {
    if (!Eat('"')) return false;
    while (i_ < s_.size() && s_[i_] != '"') {
      const unsigned char c = static_cast<unsigned char>(s_[i_]);
      if (c == '\\' || c < 0x20) return false;
      out->push_back(static_cast<char>(c));
      ++i_;
    }
    return Eat('"');
  }
  bool Integer(long long* out) {
    const size_t start = i_;
    while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9' && i_ - start < 10) {
      *out = *out * 10 + (s_[i_] - '0');
      ++i_;
    }
    if (i_ == start) return false;
    if (s_[start] == '0' && i_ - start > 1) return false;  // no leading zeros
    const char next = Peek();
    return next != '.' && next != 'e' && next != 'E' && !(next >= '0' && next <= '9');
  }

  std::string_view s_;
  size_t i_ = 0;
};

}  // namespace

namespace {

// Four decimal octets 0..255, no leading zeros.
bool ParseIpv4(std::string_view s, uint8_t out[4]) {
  int part = 0;
  size_t i = 0;
  while (part < 4) {
    const size_t start = i;
    int v = 0;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9' && i - start < 3) v = v * 10 + (s[i++] - '0');
    if (i == start || v > 255 || (s[start] == '0' && i - start > 1)) return false;
    out[part++] = static_cast<uint8_t>(v);
    if (part < 4) {
      if (i >= s.size() || s[i] != '.') return false;
      ++i;
    }
  }
  return i == s.size();
}

int HexDigit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// RFC 4291 section 2.2: eight groups of 1-4 hex digits, one "::" for a run of
// zero groups, and a dotted IPv4 tail in place of the last two groups.
bool ParseIpv6(std::string_view s, uint8_t out[16]) {
  uint16_t groups[8] = {};
  int count = 0, gap = -1;
  size_t i = 0;
  if (s.size() >= 2 && s[0] == ':' && s[1] == ':') {
    gap = 0;
    i = 2;
    if (i == s.size()) {
      std::fill(out, out + 16, uint8_t{0});
      return true;
    }
  } else if (!s.empty() && s[0] == ':') {
    return false;
  }
  while (i < s.size()) {
    if (count == 8) return false;
    // An IPv4 tail: the rest has a dot.
    const size_t colon = s.find(':', i);
    const std::string_view piece = s.substr(i, colon == std::string_view::npos ? std::string_view::npos : colon - i);
    if (piece.find('.') != std::string_view::npos) {
      if (colon != std::string_view::npos || count > 6) return false;
      uint8_t v4[4];
      if (!ParseIpv4(piece, v4)) return false;
      groups[count++] = static_cast<uint16_t>(v4[0] << 8 | v4[1]);
      groups[count++] = static_cast<uint16_t>(v4[2] << 8 | v4[3]);
      i = s.size();
      break;
    }
    if (piece.empty() || piece.size() > 4) return false;
    uint16_t v = 0;
    for (char c : piece) {
      const int d = HexDigit(c);
      if (d < 0) return false;
      v = static_cast<uint16_t>(v << 4 | d);
    }
    groups[count++] = v;
    i += piece.size();
    if (i == s.size()) break;
    ++i;  // the colon
    if (i < s.size() && s[i] == ':') {
      if (gap >= 0) return false;  // a second "::"
      gap = count;
      ++i;
      if (i == s.size()) break;
    } else if (i == s.size()) {
      return false;  // a trailing single colon
    }
  }
  if (gap < 0 && count != 8) return false;
  if (gap >= 0 && count > 7) return false;
  uint16_t full[8] = {};
  if (gap < 0) {
    std::copy(groups, groups + 8, full);
  } else {
    std::copy(groups, groups + gap, full);
    std::copy(groups + gap, groups + count, full + 8 - (count - gap));
  }
  for (int k = 0; k < 8; ++k) {
    out[2 * k] = static_cast<uint8_t>(full[k] >> 8);
    out[2 * k + 1] = static_cast<uint8_t>(full[k]);
  }
  return true;
}

}  // namespace

bool ParseIpLiteral(std::string_view text, uint8_t out[16], size_t* len) {
  if (text.empty() || text.size() > 45) return false;
  if (text.find(':') == std::string_view::npos) {
    if (!ParseIpv4(text, out)) return false;
    *len = 4;
    return true;
  }
  if (!ParseIpv6(text, out)) return false;
  *len = 16;
  return true;
}

bool IsLoopbackIp(const uint8_t* ip, size_t len) {
  if (len == 4) return ip[0] == 127;
  if (len != 16) return false;
  static const uint8_t kMapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
  if (std::equal(kMapped, kMapped + 12, ip)) return ip[12] == 127;
  return std::all_of(ip, ip + 15, [](uint8_t b) { return b == 0; }) && ip[15] == 1;
}

std::optional<Ticket> ParseTicket(std::string_view json, std::string_view nonce) {
  std::map<std::string, std::string> strings;
  std::map<std::string, long long> numbers;
  if (!TicketJson(json).Parse(&strings, &numbers)) return std::nullopt;
  for (const auto& [k, v] : strings) {
    if (k != "token" && k != "nonce" && k != "bindIp") return std::nullopt;
  }
  for (const auto& [k, v] : numbers) {
    if (k != "v" && k != "udpPortMin" && k != "udpPortMax") return std::nullopt;
  }
  auto v = numbers.find("v");
  auto token = strings.find("token");
  auto n = strings.find("nonce");
  if (v == numbers.end() || v->second != 1 || token == strings.end() || n == strings.end()) return std::nullopt;
  if (!IsLowerHex(token->second, 64) || !IsLowerHex(n->second, 16) || n->second != nonce) return std::nullopt;
  Ticket t{token->second, n->second, {}};
  auto bind = strings.find("bindIp");
  auto lo = numbers.find("udpPortMin");
  auto hi = numbers.find("udpPortMax");
  if ((lo == numbers.end()) != (hi == numbers.end())) return std::nullopt;
  if (bind == strings.end()) {
    if (lo != numbers.end()) return std::nullopt;  // ports without an address
    return t;
  }
  uint8_t ip[16];
  size_t len = 0;
  if (!ParseIpLiteral(bind->second, ip, &len)) return std::nullopt;
  t.udp.bindIp = bind->second;
  if (lo != numbers.end()) {
    if (lo->second < 1 || hi->second > 65535 || lo->second > hi->second) return std::nullopt;
    t.udp.portMin = static_cast<uint16_t>(lo->second);
    t.udp.portMax = static_cast<uint16_t>(hi->second);
  }
  return t;
}

std::string AckJson(TicketAck ack) {
  switch (ack) {
    case TicketAck::kOk:
      return R"({"v":1,"ok":true})";
    case TicketAck::kHostOff:
      return R"({"v":1,"ok":false,"reason":"host-off"})";
    case TicketAck::kPermissionMissing:
      return R"({"v":1,"ok":false,"reason":"permission-missing"})";
    case TicketAck::kLocked:
      return R"({"v":1,"ok":false,"reason":"locked"})";
  }
  return {};
}

bool TokenGate::NoteNonce(const std::string& nonce) {
  std::lock_guard<std::mutex> lock(mu_);
  return nonces_.insert(nonce).second;
}

void TokenGate::ArmToken(const std::string& token, int64_t nowMicros, UdpBinding udp) {
  std::lock_guard<std::mutex> lock(mu_);
  Expire(nowMicros);
  armed_.push_back({token, nowMicros + kTicketLifetimeMicros, std::move(udp)});
}

TokenGate::ArmResult TokenGate::Arm(const std::string& token, const std::string& nonce, int64_t nowMicros,
                                    UdpBinding udp) {
  if (!NoteNonce(nonce)) return ArmResult::kReplay;
  ArmToken(token, nowMicros, std::move(udp));
  return ArmResult::kArmed;
}

bool TokenGate::Consume(std::string_view token, int64_t nowMicros, UdpBinding* udp) {
  std::lock_guard<std::mutex> lock(mu_);
  Expire(nowMicros);
  size_t match = armed_.size();
  for (size_t i = 0; i < armed_.size(); ++i) {
    const std::string& a = armed_[i].token;
    // Constant time over the armed token's length; the length is not secret.
    unsigned diff = a.size() != token.size() ? 1u : 0u;
    for (size_t k = 0; k < a.size(); ++k) {
      const char c = k < token.size() ? token[k] : '\0';
      diff |= static_cast<unsigned char>(a[k] ^ c);
    }
    if (diff == 0 && match == armed_.size()) match = i;
  }
  if (match == armed_.size()) return false;
  if (udp) *udp = armed_[match].udp;
  armed_.erase(armed_.begin() + static_cast<std::ptrdiff_t>(match));
  return true;
}

bool TokenGate::HasArmed(int64_t nowMicros) {
  std::lock_guard<std::mutex> lock(mu_);
  Expire(nowMicros);
  return !armed_.empty();
}

void TokenGate::Expire(int64_t nowMicros) {
  armed_.erase(std::remove_if(armed_.begin(), armed_.end(),
                              [&](const Armed& a) { return nowMicros > a.expiresMicros; }),
               armed_.end());
}

}  // namespace shs
