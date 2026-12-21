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

std::optional<Ticket> ParseTicket(std::string_view json, std::string_view nonce) {
  std::map<std::string, std::string> strings;
  std::map<std::string, long long> numbers;
  if (!TicketJson(json).Parse(&strings, &numbers)) return std::nullopt;
  if (strings.size() != 2 || numbers.size() != 1) return std::nullopt;
  auto v = numbers.find("v");
  auto token = strings.find("token");
  auto n = strings.find("nonce");
  if (v == numbers.end() || v->second != 1 || token == strings.end() || n == strings.end()) return std::nullopt;
  if (!IsLowerHex(token->second, 64) || !IsLowerHex(n->second, 16) || n->second != nonce) return std::nullopt;
  return Ticket{token->second, n->second};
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

void TokenGate::ArmToken(const std::string& token, int64_t nowMicros) {
  std::lock_guard<std::mutex> lock(mu_);
  Expire(nowMicros);
  armed_.push_back({token, nowMicros + kTicketLifetimeMicros});
}

TokenGate::ArmResult TokenGate::Arm(const std::string& token, const std::string& nonce, int64_t nowMicros) {
  if (!NoteNonce(nonce)) return ArmResult::kReplay;
  ArmToken(token, nowMicros);
  return ArmResult::kArmed;
}

bool TokenGate::Consume(std::string_view token, int64_t nowMicros) {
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
