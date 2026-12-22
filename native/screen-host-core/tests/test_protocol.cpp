#include <cstdint>
#include <string>
#include <vector>

#include "check.h"
#include "screen_host/protocol.h"

namespace {

using Bytes = std::vector<uint8_t>;
namespace p = shs::proto;

Bytes Frame(uint8_t type, const Bytes& payload) {
  Bytes out = {type, static_cast<uint8_t>(payload.size() >> 24), static_cast<uint8_t>(payload.size() >> 16),
               static_cast<uint8_t>(payload.size() >> 8), static_cast<uint8_t>(payload.size())};
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}

std::vector<p::ClientMessage> FeedAll(const Bytes& b, p::ReadStatus* status, size_t chunk = 0) {
  p::Reader r;
  std::vector<p::ClientMessage> out;
  *status = p::ReadStatus::kOk;
  if (chunk == 0) chunk = b.size() ? b.size() : 1;
  for (size_t i = 0; i < b.size() && *status == p::ReadStatus::kOk; i += chunk) {
    *status = r.Feed(b.data() + i, std::min(chunk, b.size() - i), &out);
  }
  return out;
}

TEST(ProtocolHelloDecodes) {
  const std::string token(64, 'a');
  Bytes payload = {0, 1, 0, 64};
  payload.insert(payload.end(), token.begin(), token.end());
  payload.insert(payload.end(), {0x07, 0x80, 0x04, 0x38});
  p::ReadStatus st;
  auto msgs = FeedAll(Frame(0x01, payload), &st);
  CHECK(st == p::ReadStatus::kOk);
  CHECK(msgs.size() == 1);
  if (msgs.size() == 1) {
    const auto* h = std::get_if<p::Hello>(&msgs[0]);
    CHECK(h != nullptr);
    if (h) {
      CHECK(h->version == 1);
      CHECK(h->token == token);
      CHECK(h->maxWidth == 1920 && h->maxHeight == 1080);
    }
  }
}

TEST(ProtocolClientMessagesRoundTrip) {
  std::vector<p::ClientMessage> in = {
      p::Hello{1, std::string(64, 'f'), 0, 0},
      p::Pointer{100, 200, 5},
      p::Scroll{3, 4, -2, 7},
      p::Key{0xff0d, true},
      p::Clipboard{"héllo"},
      p::Text{"日本語\n"},
      p::KeyframeRequest{},
      p::Ping{0x0102030405060708ull},
      p::Settings{2, 4'000'000, 60, 1280, 720},
      p::Pause{},
      p::Resume{},
      p::NetworkReport{42},
      p::RegionRequest{10, 20, 300, 400},
      p::CaretWatch{true},
  };
  Bytes all;
  for (const auto& m : in) {
    Bytes b = p::EncodeClient(m);
    all.insert(all.end(), b.begin(), b.end());
  }
  // Whole, and one byte at a time.
  for (size_t chunk : {size_t{0}, size_t{1}, size_t{7}}) {
    p::ReadStatus st;
    auto out = FeedAll(all, &st, chunk);
    CHECK(st == p::ReadStatus::kOk);
    CHECK(out == in);
  }
}

TEST(ProtocolUnknownTypesAreSkipped) {
  Bytes b = Frame(0x5A, {1, 2, 3});
  Bytes ping = p::EncodeClient(p::Ping{9});
  b.insert(b.end(), ping.begin(), ping.end());
  p::ReadStatus st;
  auto out = FeedAll(b, &st);
  CHECK(st == p::ReadStatus::kOk);
  CHECK(out.size() == 1 && std::holds_alternative<p::Ping>(out[0]));
}

TEST(ProtocolLimits) {
  // Pre-auth: a length above 4 KiB is refused as soon as the header arrives.
  p::Reader r;
  r.set_max_payload(p::kMaxPreAuthPayload);
  std::vector<p::ClientMessage> out;
  Bytes header = {0x13, 0, 0, 0x10, 0x01};
  CHECK(r.Feed(header.data(), header.size(), &out) == p::ReadStatus::kTooLarge);
  // After auth the limit is 16 MiB.
  p::Reader r2;
  Bytes big = {0x13, 0x01, 0x00, 0x00, 0x01};
  CHECK(r2.Feed(big.data(), big.size(), &out) == p::ReadStatus::kTooLarge);
  Bytes ok = {0x13, 0x01, 0x00, 0x00, 0x00};
  p::Reader r3;
  CHECK(r3.Feed(ok.data(), ok.size(), &out) == p::ReadStatus::kOk);
}

TEST(ProtocolMalformed) {
  p::ReadStatus st;
  FeedAll(Frame(0x21, {1, 2, 3}), &st);  // Ping too short
  CHECK(st == p::ReadStatus::kMalformed);
  FeedAll(Frame(0x23, {0}), &st);  // Pause with trailing bytes
  CHECK(st == p::ReadStatus::kMalformed);
  FeedAll(Frame(0x14, {0xC3, 0x28}), &st);  // invalid UTF-8
  CHECK(st == p::ReadStatus::kMalformed);
  FeedAll(Frame(0x14, {0xED, 0xA0, 0x80}), &st);  // UTF-16 surrogate in UTF-8
  CHECK(st == p::ReadStatus::kMalformed);
  FeedAll(Frame(0x01, {0, 1, 0, 9, 'a'}), &st);  // token longer than the payload
  CHECK(st == p::ReadStatus::kMalformed);
}

TEST(ProtocolHostMessagesExactBytes) {
  CHECK(p::Welcome(1920, 1080, shs::Codec::kHevc) == Frame(0x80, {0, 1, 0x07, 0x80, 0x04, 0x38, 1}));
  CHECK(p::Accepted() == Frame(0x86, {}));
  CHECK(p::Pong(0x0102030405060708ull) == Frame(0x81, {1, 2, 3, 4, 5, 6, 7, 8}));
  CHECK(p::Bye(p::ByeReason::kBusy, "busy") == Frame(0x8F, {2, 'b', 'u', 's', 'y'}));
  CHECK(p::VideoFormat(shs::Codec::kH264, {{0x67, 1}, {0x68}}) ==
        Frame(0x82, {2, 2, 0, 2, 0x67, 1, 0, 1, 0x68}));
  const Bytes sample = {0, 0, 0, 1, 0x26};
  CHECK(p::VideoFrame(0x10, true, sample.data(), sample.size()) ==
        Frame(0x83, {0, 0, 0, 0, 0, 0, 0, 0x10, 1, 0, 0, 0, 1, 0x26}));
  CHECK(p::Cursor(5, 6, true) == Frame(0x87, {0, 5, 0, 6, 1}));
  CHECK(p::CursorImage(0xA1B2C3D4, 1, 2, 32, 32, {0x89, 'P'}) ==
        Frame(0x88, {0xA1, 0xB2, 0xC3, 0xD4, 0, 1, 0, 2, 0, 32, 0, 32, 0x89, 'P'}));
  CHECK(p::CursorShape(7) == Frame(0x89, {0, 0, 0, 7}));
  CHECK(p::Region(1, 2, 3, 4) == Frame(0x8B, {0, 1, 0, 2, 0, 3, 0, 4}));
  CHECK(p::Caret(1, 2, 3, 4, 2) == Frame(0x8D, {0, 1, 0, 2, 0, 3, 0, 4, 2}));
  CHECK(p::HostClipboard("x") == Frame(0x84, {'x'}));
  CHECK(p::DesktopState(p::DesktopStateValue::kActive) == Frame(0x8E, {0}));
  CHECK(p::InputBlocked(false) == Frame(0x8C, {0}));
  CHECK(p::InputBlocked(true) == Frame(0x8C, {1}));
  CHECK(p::DesktopState(p::DesktopStateValue::kLocked) == Frame(0x8E, {1}));
  CHECK(p::DesktopState(p::DesktopStateValue::kSecure) == Frame(0x8E, {2}));
  CHECK(p::Timing({1000, 2000, 30, true, 5, 6}) ==
        Frame(0x8A, {0, 0, 0x03, 0xE8, 0, 0, 0x07, 0xD0, 0, 30, 1, 0, 0, 0, 5, 0, 0, 0, 6}));
  CHECK(p::Stats({6'000'000, 1920, 1080, 24, 10, 2, 0x0102}) ==
        Frame(0x85, {0, 0x5B, 0x8D, 0x80, 0x07, 0x80, 0x04, 0x38, 24, 0, 0, 0, 10, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0,
                     0x01, 0x02}));
}

TEST(ProtocolValidUtf8) {
  const std::string ok = "a é 日 😀";
  CHECK(p::ValidUtf8(reinterpret_cast<const uint8_t*>(ok.data()), ok.size()));
  const uint8_t overlong[] = {0xC0, 0xAF};
  CHECK(!p::ValidUtf8(overlong, sizeof overlong));
  const uint8_t truncated[] = {0xE6, 0x97};
  CHECK(!p::ValidUtf8(truncated, sizeof truncated));
  const uint8_t tooHigh[] = {0xF4, 0x90, 0x80, 0x80};
  CHECK(!p::ValidUtf8(tooHigh, sizeof tooHigh));
}

TEST(ProtocolUdpControlFromTheClient) {
  // 0x28 UdpActivate: u64 session_id, u16 generation, u64 probe_nonce, u32 path_token.
  const Bytes activate = Frame(0x28, {1, 2, 3, 4, 5, 6, 7, 8, 0, 2, 9, 9, 9, 9, 9, 9, 9, 9, 0xA0, 0xB0, 0xC0, 0xD0});
  // 0x29 UdpDeactivate: u64 session_id, u32 last_decoded_frame_seq, u8 reason.
  const Bytes deactivate = Frame(0x29, {1, 2, 3, 4, 5, 6, 7, 8, 0, 0, 1, 0xA2, 3});
  // 0x2A TcpMediaFeedback: u32 last_decoded, u64 acked_video_bytes, u32 received_kbps, i32 owd_gradient_us.
  const Bytes feedback = Frame(0x2A, {0, 0, 0, 9, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0x1F, 0x40, 0xFF, 0xFF, 0xFF, 0xF6});
  CHECK(activate.size() == 5 + 22 && deactivate.size() == 5 + 13 && feedback.size() == 5 + 20);
  const p::UdpActivate a{0x0102030405060708ull, 2, 0x0909090909090909ull, 0xA0B0C0D0u};
  const p::UdpDeactivate d{0x0102030405060708ull, 418, static_cast<uint8_t>(p::UdpReason::kPathChange)};
  const p::TcpMediaFeedback f{9, 65536, 8000, -10};
  CHECK(p::EncodeClient(a) == activate);
  CHECK(p::EncodeClient(d) == deactivate);
  CHECK(p::EncodeClient(f) == feedback);
  Bytes all = activate;
  all.insert(all.end(), deactivate.begin(), deactivate.end());
  all.insert(all.end(), feedback.begin(), feedback.end());
  p::ReadStatus st;
  auto out = FeedAll(all, &st, 3);
  CHECK(st == p::ReadStatus::kOk);
  CHECK((out == std::vector<p::ClientMessage>{a, d, f}));
  // Wrong lengths are malformed, as for every known type.
  FeedAll(Frame(0x28, Bytes(21, 0)), &st);
  CHECK(st == p::ReadStatus::kMalformed);
  FeedAll(Frame(0x2A, Bytes(21, 0)), &st);
  CHECK(st == p::ReadStatus::kMalformed);
}

TEST(ProtocolUdpHostMessagesExactBytes) {
  p::UdpOfferInfo o;
  o.port = 47320;
  o.sessionId = 0x1112131415161718ull;
  for (int i = 0; i < 32; ++i) o.masterSecret[i] = static_cast<uint8_t>(0xC0 + i);
  Bytes payload = {0, 1, 0xB8, 0xD8, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18};
  for (int i = 0; i < 32; ++i) payload.push_back(static_cast<uint8_t>(0xC0 + i));
  payload.insert(payload.end(), {0x04, 0xB0, 0x01});
  CHECK(payload.size() == 47);
  CHECK(p::UdpOffer(o) == Frame(0x90, payload));
  CHECK(p::HostUdpDeactivate(0x1112131415161718ull, 7, p::UdpReason::kTimeout) ==
        Frame(0x91, {0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0, 0, 0, 7, 1}));
  // HAS_FRAME_SEQ: u32 frame_seq right after the flags.
  const Bytes sample = {0, 0, 0, 1, 0x26};
  CHECK(p::VideoFrame(0x10, true, 0x01020304u, sample.data(), sample.size()) ==
        Frame(0x83, {0, 0, 0, 0, 0, 0, 0, 0x10, 3, 1, 2, 3, 4, 0, 0, 0, 1, 0x26}));
  CHECK(p::VideoFrame(0x10, false, 5, sample.data(), sample.size()) ==
        Frame(0x83, {0, 0, 0, 0, 0, 0, 0, 0x10, 2, 0, 0, 0, 5, 0, 0, 0, 1, 0x26}));
}

}  // namespace
