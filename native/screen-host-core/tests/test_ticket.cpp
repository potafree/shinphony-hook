#include <cstdio>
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

std::string TicketWith(const std::string& extra) {
  return R"({"v":1,"token":")" + kToken + R"(","nonce":")" + kNonce + R"(")" + extra + "}";
}

TEST(TicketCarriesTheUdpBinding) {
  auto t = shs::ParseTicket(TicketWith(R"(,"bindIp":"192.0.2.25")"), kNonce);
  CHECK(t && t->udp.bindIp == "192.0.2.25" && t->udp.portMin == 0 && t->udp.portMax == 0 && t->udp.enabled());
  t = shs::ParseTicket(TicketWith(R"(,"bindIp":"2001:db8::7","udpPortMin":47320,"udpPortMax":47329)"), kNonce);
  CHECK(t && t->udp.bindIp == "2001:db8::7" && t->udp.portMin == 47320 && t->udp.portMax == 47329);
  // A loopback address is taken as given (the CLI writes one only in test mode).
  t = shs::ParseTicket(TicketWith(R"(,"bindIp":"127.0.0.1")"), kNonce);
  CHECK(t && t->udp.bindIp == "127.0.0.1");
  // Without bindIp: no UDP.
  t = shs::ParseTicket(TicketWith(""), kNonce);
  CHECK(t && !t->udp.enabled());
  // Refused: not an address, a zone, a name, ports without an address or
  // only one of them, out of range, reversed, not a number.
  for (const char* bad : {R"(,"bindIp":"example.invalid")", R"(,"bindIp":"fe80::1%en0")", R"(,"bindIp":"")",
                          R"(,"bindIp":"192.0.2.256")", R"(,"bindIp":"[2001:db8::1]")",
                          R"(,"udpPortMin":47320,"udpPortMax":47329)",
                          R"(,"bindIp":"192.0.2.1","udpPortMin":47320)",
                          R"(,"bindIp":"192.0.2.1","udpPortMin":0,"udpPortMax":10)",
                          R"(,"bindIp":"192.0.2.1","udpPortMin":47330,"udpPortMax":47320)",
                          R"(,"bindIp":"192.0.2.1","udpPortMin":1,"udpPortMax":65536)",
                          R"(,"bindIp":"192.0.2.1","udpPortMin":"1","udpPortMax":2)", R"(,"bindIp":7)"}) {
    if (shs::ParseTicket(TicketWith(bad), kNonce)) std::fprintf(stderr, "accepted: %s\n", bad);
    CHECK(!shs::ParseTicket(TicketWith(bad), kNonce));
  }
}

TEST(IpLiterals) {
  uint8_t ip[16];
  size_t n = 0;
  CHECK(shs::ParseIpLiteral("192.0.2.25", ip, &n) && n == 4 && ip[0] == 192 && ip[3] == 25);
  CHECK(shs::ParseIpLiteral("203.0.113.0", ip, &n) && n == 4 && ip[3] == 0);
  CHECK(shs::ParseIpLiteral("::1", ip, &n) && n == 16 && ip[15] == 1 && ip[0] == 0);
  CHECK(shs::ParseIpLiteral("::", ip, &n) && n == 16);
  CHECK(shs::ParseIpLiteral("2001:db8::7", ip, &n) && n == 16 && ip[0] == 0x20 && ip[1] == 0x01 && ip[15] == 7);
  CHECK(shs::ParseIpLiteral("2001:DB8:0:0:0:0:0:1", ip, &n) && ip[2] == 0x0d && ip[3] == 0xb8 && ip[15] == 1);
  CHECK(shs::ParseIpLiteral("64:ff9b::203.0.113.10", ip, &n) && n == 16 && ip[12] == 203 && ip[15] == 10);
  CHECK(shs::ParseIpLiteral("::ffff:192.0.2.1", ip, &n) && n == 16 && ip[10] == 0xff && ip[12] == 192);
  CHECK(shs::ParseIpLiteral("2001:db8:1::42", ip, &n) && n == 16);
  for (const char* bad : {"", "1.2.3", "1.2.3.4.5", "01.2.3.4", "1.2.3.256", "1..2.3", " 1.2.3.4", "1.2.3.4 ",
                          ":::", "1::2::3", "12345::", "1:2:3:4:5:6:7:8:9", "1:2:3:4:5:6:7", "fe80::1%en0",
                          "[::1]", "::g", "1:2:3:4:5:6:7::8:9", "::1.2.3", "example.invalid", "1.2.3.4::"}) {
    if (shs::ParseIpLiteral(bad, ip, &n)) std::fprintf(stderr, "accepted: '%s'\n", bad);
    CHECK(!shs::ParseIpLiteral(bad, ip, &n));
  }
  CHECK(shs::ParseIpLiteral("1:2:3:4:5:6:7:8", ip, &n));
  CHECK(shs::ParseIpLiteral("1:2:3:4:5:6::8", ip, &n));
  CHECK(shs::ParseIpLiteral("1:2:3:4:5:6:192.0.2.1", ip, &n));
}

TEST(IpLoopback) {
  uint8_t ip[16];
  size_t n = 0;
  const uint8_t anyIn127[4] = {127, 1, 2, 3};  // all of 127.0.0.0/8
  CHECK(shs::IsLoopbackIp(anyIn127, 4));
  const uint8_t unspecified[4] = {0, 0, 0, 0};
  CHECK(!shs::IsLoopbackIp(unspecified, 4));
  for (const char* yes : {"127.0.0.1", "::1", "::ffff:127.0.0.1"}) {
    CHECK(shs::ParseIpLiteral(yes, ip, &n) && shs::IsLoopbackIp(ip, n));
  }
  for (const char* no : {"192.0.2.1", "::", "2001:db8::1", "::2", "203.0.113.127", "::ffff:192.0.2.1"}) {
    CHECK(shs::ParseIpLiteral(no, ip, &n) && !shs::IsLoopbackIp(ip, n));
  }
}

TEST(TokenGateHandsBackTheUdpBinding) {
  shs::TokenGate gate;
  const shs::UdpBinding udp{"198.51.100.4", 47320, 47329};
  CHECK(gate.Arm(kToken, kNonce, 0, udp) == shs::TokenGate::ArmResult::kArmed);
  gate.ArmToken(std::string(64, 'b'), 0);
  shs::UdpBinding got{"x", 1, 1};
  CHECK(gate.Consume(std::string(64, 'b'), 1, &got));
  CHECK(!got.enabled() && got.portMin == 0);
  CHECK(gate.Consume(kToken, 2, &got));
  CHECK(got == udp);
}

}  // namespace
