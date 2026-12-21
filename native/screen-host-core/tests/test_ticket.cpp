#include <string>

#include "check.h"
#include "screen_host/ticket.h"

namespace {

const std::string kToken(64, 'a');
const std::string kNonce = "0123456789abcdef";

TEST(TicketNames) {
  CHECK(shs::TicketNonce("0123456789abcdef.json") == std::optional<std::string>("0123456789abcdef"));
  CHECK(!shs::TicketNonce("0123456789ABCDEF.json"));  // upper case
  CHECK(!shs::TicketNonce("0123456789abcde.json"));   // 15 hex
  CHECK(!shs::TicketNonce(".0123456789abcdef.json"));
  CHECK(!shs::TicketNonce("0123456789abcdef.ack"));
  CHECK(!shs::TicketNonce("0123456789abcdef.json.tmp"));
  CHECK(shs::IsHandoffName("0123456789abcdef.json"));
  CHECK(shs::IsHandoffName("0123456789abcdef.ack"));
  CHECK(shs::IsHandoffName(".0123456789abcdef.tmp"));
  CHECK(shs::IsHandoffName(".0123456789abcdef.ack.tmp"));
  CHECK(!shs::IsHandoffName("notes.txt"));
  CHECK(!shs::IsHandoffName("status.json"));
}

TEST(TicketParse) {
  const std::string body = R"({"v":1,"token":")" + kToken + R"(","nonce":")" + kNonce + R"("})";
  auto t = shs::ParseTicket(body, kNonce);
  CHECK(t && t->token == kToken && t->nonce == kNonce);
  // Whitespace and key order do not matter.
  t = shs::ParseTicket(" {\n \"nonce\" : \"" + kNonce + "\", \"token\":\"" + kToken + "\" ,\"v\": 1 }\n", kNonce);
  CHECK(t.has_value());
  // Refused: other nonce, wrong version, extra / missing / repeated keys, bad hex, escapes, trailing data.
  CHECK(!shs::ParseTicket(body, "fedcba9876543210"));
  CHECK(!shs::ParseTicket(R"({"v":2,"token":")" + kToken + R"(","nonce":")" + kNonce + R"("})", kNonce));
  CHECK(!shs::ParseTicket(R"({"v":"1","token":")" + kToken + R"(","nonce":")" + kNonce + R"("})", kNonce));
  CHECK(!shs::ParseTicket(R"({"v":1,"token":")" + kToken + R"(","nonce":")" + kNonce + R"(","x":1})", kNonce));
  CHECK(!shs::ParseTicket(R"({"v":1,"token":")" + kToken + R"("})", kNonce));
  CHECK(!shs::ParseTicket(R"({"v":1,"v":1,"token":")" + kToken + R"(","nonce":")" + kNonce + R"("})", kNonce));
  CHECK(!shs::ParseTicket(R"({"v":1,"token":")" + std::string(64, 'A') + R"(","nonce":")" + kNonce + R"("})",
                          kNonce));
  CHECK(!shs::ParseTicket(R"({"v":1,"token":")" + std::string(63, 'a') + R"(","nonce":")" + kNonce + R"("})",
                          kNonce));
  CHECK(!shs::ParseTicket(R"({"v":1,"token":"\u0061)" + std::string(63, 'a') + R"(","nonce":")" + kNonce +
                              R"("})",
                          kNonce));
  CHECK(!shs::ParseTicket(body + "x", kNonce));
  CHECK(!shs::ParseTicket("", kNonce));
  CHECK(!shs::ParseTicket("[1]", kNonce));
}

TEST(TicketAckJson) {
  CHECK(shs::AckJson(shs::TicketAck::kOk) == R"({"v":1,"ok":true})");
  CHECK(shs::AckJson(shs::TicketAck::kHostOff) == R"({"v":1,"ok":false,"reason":"host-off"})");
  CHECK(shs::AckJson(shs::TicketAck::kPermissionMissing) ==
        R"({"v":1,"ok":false,"reason":"permission-missing"})");
  CHECK(shs::AckJson(shs::TicketAck::kLocked) == R"({"v":1,"ok":false,"reason":"locked"})");
}

TEST(TokenGateRemembersRefusedNonces) {
  shs::TokenGate gate;
  CHECK(gate.NoteNonce("5555555555555555"));   // a ticket that was refused (host off)
  CHECK(!gate.NoteNonce("5555555555555555"));  // the same nonce again: replay
  CHECK(gate.Arm(kToken, "5555555555555555", 0) == shs::TokenGate::ArmResult::kReplay);
}

TEST(TokenGateSingleUseExpiryReplay) {
  shs::TokenGate gate;
  const int64_t t0 = 1'000'000'000;
  CHECK(gate.Arm(kToken, kNonce, t0) == shs::TokenGate::ArmResult::kArmed);
  // A nonce seen before is refused, also after its token was used.
  CHECK(gate.Arm(kToken, kNonce, t0 + 1) == shs::TokenGate::ArmResult::kReplay);
  CHECK(!gate.Consume(std::string(64, 'b'), t0 + 2));
  CHECK(gate.Consume(kToken, t0 + 3));
  CHECK(!gate.Consume(kToken, t0 + 4));  // single use

  const std::string other(64, 'c');
  CHECK(gate.Arm(other, "1111111111111111", t0) == shs::TokenGate::ArmResult::kArmed);
  CHECK(gate.HasArmed(t0 + 59'000'000));
  CHECK(!gate.Consume(other, t0 + 60'000'001));  // expired after 60 s
  CHECK(!gate.HasArmed(t0 + 60'000'001));

  // Two clients may be armed at once.
  CHECK(gate.Arm(std::string(64, 'd'), "2222222222222222", t0) == shs::TokenGate::ArmResult::kArmed);
  CHECK(gate.Arm(std::string(64, 'e'), "3333333333333333", t0) == shs::TokenGate::ArmResult::kArmed);
  CHECK(gate.Consume(std::string(64, 'e'), t0 + 1));
  CHECK(gate.Consume(std::string(64, 'd'), t0 + 1));
  // Tokens of another length never match.
  CHECK(gate.Arm(std::string(64, 'f'), "4444444444444444", t0) == shs::TokenGate::ArmResult::kArmed);
  CHECK(!gate.Consume(std::string(63, 'f'), t0 + 1));
  CHECK(!gate.Consume("", t0 + 1));
}

}  // namespace
