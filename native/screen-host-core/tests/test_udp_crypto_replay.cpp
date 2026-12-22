// L1-1 test_udp_crypto_replay: RFC 8439 / FIPS 180-4 / RFC 4231 / RFC 5869
// vectors, the session keys, the replay window under 10,000 reordered,
// replayed, bit-flipped and reflected packets, and the golden vectors in
// test_vectors/udp_media_v1.json.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "check.h"
#include "screen_host/udp_crypto.h"
#include "screen_host/udp_fec.h"
#include "screen_host/udp_sharder.h"
#include "screen_host/udp_wire.h"
#include "udp_test_util.h"

namespace {

using namespace shs::udp;
using shs_test::Bytes;
using shs_test::Hex;
using shs_test::Unhex;

Bytes Str(const char* s) { return Bytes(s, s + std::strlen(s)); }

Bytes Seq(int from, int n) {
  Bytes b;
  for (int i = 0; i < n; ++i) b.push_back(static_cast<uint8_t>(from + i));
  return b;
}

const char* kSunscreen =
    "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be "
    "it.";

// RFC 8439 2.3.2.
TEST(TestChaCha20BlockRfc8439) {
  const Bytes key = Seq(0, 32);
  const Bytes nonce = Unhex("000000090000004a00000000");
  uint8_t out[64];
  ChaCha20Block(key.data(), 1, nonce.data(), out);
  CHECK(Hex(out, 64) ==
        "10f1e7e4d13b5915500fdd1fa32071c4c7d1f4c733c068030422aa9ac3d46c4e"
        "d2826446079faa0914c2d705d98b02a2b5129cd1de164eb9cbd083e8a2503c4e");
}

// RFC 8439 2.4.2.
TEST(TestChaCha20EncryptRfc8439) {
  const Bytes key = Seq(0, 32);
  const Bytes nonce = Unhex("000000000000004a00000000");
  const Bytes pt = Str(kSunscreen);
  Bytes ct(pt.size());
  ChaCha20Xor(key.data(), 1, nonce.data(), pt.data(), ct.data(), pt.size());
  CHECK(Hex(ct) ==
        "6e2e359a2568f98041ba0728dd0d6981e97e7aec1d4360c20a27afccfd9fae0b"
        "f91b65c5524733ab8f593dabcd62b3571639d624e65152ab8f530c359f0861d8"
        "07ca0dbf500d6a6156a38e088a22b65e52bc514d16ccf806818ce91ab7793736"
        "5af90bbf74a35be6b40b8eedf2785e42874d");
}

// RFC 8439 2.5.2.
TEST(TestPoly1305Rfc8439) {
  const Bytes key = Unhex("85d6be7857556d337f4452fe42d506a80103808afb0db2fd4abff6af4149f51b");
  const Bytes msg = Str("Cryptographic Forum Research Group");
  uint8_t tag[16];
  Poly1305(key.data(), msg.data(), msg.size(), tag);
  CHECK(Hex(tag, 16) == "a8061dc1305136c6c22b8baf0c0127a9");
}

// RFC 8439 2.8.2.
TEST(TestAeadRfc8439) {
  const Bytes key = Seq(0x80, 32);
  const Bytes nonce = Unhex("070000004041424344454647");
  const Bytes aad = Unhex("50515253c0c1c2c3c4c5c6c7");
  const Bytes pt = Str(kSunscreen);
  Bytes ct(pt.size() + 16);
  AeadSeal(key.data(), nonce.data(), aad.data(), aad.size(), pt.data(), pt.size(), ct.data());
  CHECK(Hex(ct) ==
        "d31a8d34648e60db7b86afbc53ef7ec2a4aded51296e08fea9e2b5a736ee62d6"
        "3dbea45e8ca9671282fafb69da92728b1a71de0a9e060b2905d6a5b67ecd3b36"
        "92ddbd7f2d778b8c9803aee328091b58fab324e4fad675945585808b4831d7bc"
        "3ff4def08e4b7a9de576d26586cec64b6116"
        "1ae10b594f09e26a7e902ecbd0600691");
  Bytes back(pt.size(), 0);
  CHECK(AeadOpen(key.data(), nonce.data(), aad.data(), aad.size(), ct.data(), ct.size(), back.data()));
  CHECK(back == pt);
  // Any flipped bit, in the AAD, the ciphertext or the tag, is refused and
  // leaves the output untouched.
  for (size_t bit = 0; bit < (aad.size() + ct.size()) * 8; bit += 7) {
    Bytes a = aad, c = ct;
    if (bit < aad.size() * 8)
      a[bit / 8] ^= static_cast<uint8_t>(1u << (bit % 8));
    else
      c[(bit - aad.size() * 8) / 8] ^= static_cast<uint8_t>(1u << (bit % 8));
    Bytes out(pt.size(), 0xee);
    CHECK(!AeadOpen(key.data(), nonce.data(), a.data(), a.size(), c.data(), c.size(), out.data()));
    CHECK(out == Bytes(pt.size(), 0xee));
  }
  CHECK(!AeadOpen(key.data(), nonce.data(), aad.data(), aad.size(), ct.data(), 15, back.data()));
}

TEST(TestSha256HmacHkdf) {
  const Bytes abc = Str("abc");
  CHECK(Hex(Sha256::Hash(abc.data(), abc.size()).data(), 32) ==
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  CHECK(Hex(Sha256::Hash(nullptr, 0).data(), 32) ==
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  // Two blocks, fed in odd pieces.
  const Bytes two = Str("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq");
  Sha256 s;
  for (size_t i = 0; i < two.size(); i += 5) s.Update(two.data() + i, std::min<size_t>(5, two.size() - i));
  uint8_t out[32];
  s.Final(out);
  CHECK(Hex(out, 32) == "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
  // RFC 4231 test case 2.
  const Bytes jefe = Str("Jefe");
  const Bytes what = Str("what do ya want for nothing?");
  HmacSha256(jefe.data(), jefe.size(), what.data(), what.size(), out);
  CHECK(Hex(out, 32) == "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843");
  // RFC 4231 test case 6: a key longer than the block.
  const Bytes longKey(131, 0xaa);
  const Bytes big = Str("Test Using Larger Than Block-Size Key - Hash Key First");
  HmacSha256(longKey.data(), longKey.size(), big.data(), big.size(), out);
  CHECK(Hex(out, 32) == "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54");
  // RFC 5869 test case 1.
  const Bytes ikm(22, 0x0b);
  const Bytes salt = Seq(0, 13);
  const Bytes info = Seq(0xf0, 10);
  uint8_t prk[32];
  HkdfExtract(salt.data(), salt.size(), ikm.data(), ikm.size(), prk);
  CHECK(Hex(prk, 32) == "077709362c2e32df0ddc3f0dc47bba6390b6c73bb50f9c3122ec844ad7c2b3e5");
  uint8_t okm[42];
  HkdfExpand(prk, info.data(), info.size(), okm, sizeof(okm));
  CHECK(Hex(okm, 42) == "3cb25f25faacd57a90434f64d0362f2a2d2d0a90cf1a5a4c5db02d56ecc4c5bf34007208d5b887185865");
  // RFC 5869 test case 3: no salt, no info.
  HkdfExtract(nullptr, 0, ikm.data(), ikm.size(), prk);
  HkdfExpand(prk, nullptr, 0, okm, sizeof(okm));
  CHECK(Hex(okm, 42) == "8da4e775a563c18f715f802a063c5a31b8a11f5c5ee1879ec3454e5f3c738d2d9d201395faa4b61a96c8");
}

TEST(TestSessionKeysAreDistinct) {
  const Bytes master = Seq(1, 32);
  const SessionKeys a = DeriveSessionKeys(master.data(), 1);
  const SessionKeys b = DeriveSessionKeys(master.data(), 2);
  CHECK(std::memcmp(a.c2h, a.h2c, 32) != 0);
  CHECK(std::memcmp(a.c2h, a.token, 32) != 0);
  CHECK(std::memcmp(a.saltC2h, a.saltH2c, 4) != 0);
  CHECK(std::memcmp(a.c2h, b.c2h, 32) != 0);  // the session id salts the keys
  const auto n = MakeNonce(a.saltC2h, 0x0102030405060708ull);
  CHECK(std::memcmp(n.data(), a.saltC2h, 4) == 0);
  CHECK(Hex(n.data() + 4, 8) == "0102030405060708");
  SessionKeys c = a;
  c.Wipe();
  CHECK(c.c2h[0] == 0 && c.token[31] == 0 && c.saltH2c[3] == 0);
  // The token binds address, port and nonce.
  const uint8_t ip[4] = {192, 0, 2, 1};
  const uint8_t ip2[4] = {192, 0, 2, 2};
  const uint32_t t = PathToken(a.token, ip, 4, 1000, 7);
  CHECK(t == PathToken(a.token, ip, 4, 1000, 7));
  CHECK(t != PathToken(a.token, ip2, 4, 1000, 7));
  CHECK(t != PathToken(a.token, ip, 4, 1001, 7));
  CHECK(t != PathToken(a.token, ip, 4, 1000, 8));
  CHECK(ConstantTimeEqual(a.c2h, a.c2h, 32));
  CHECK(!ConstantTimeEqual(a.c2h, a.h2c, 32));
}

TEST(TestReplayWindowEdges) {
  ReplayWindow w;
  CHECK(!w.Check(0));
  CHECK(w.Check(1));
  w.Accept(1);
  CHECK(!w.Check(1));
  w.Accept(200);
  CHECK(w.Check(73));    // age 127: still inside
  CHECK(!w.Check(72));   // age 128: too old
  w.Accept(73);
  CHECK(!w.Check(73));
  CHECK(w.Check(199) && w.Check(100));
  w.Accept(264);         // shift by 64 exactly
  CHECK(!w.Check(200));
  CHECK(w.Check(199));
  CHECK(!w.Check(136));  // age 128
  w.Accept(265);         // shift by 1 across the word boundary
  CHECK(!w.Check(200) && !w.Check(264) && !w.Check(265));
  CHECK(w.Check(201) && w.Check(263));
  w.Accept(1000);        // far jump clears everything
  CHECK(!w.Check(265) && w.Check(999) && !w.Check(872) && w.Check(873));
  w.Accept(UINT64_MAX - 1);
  CHECK(!w.Check(UINT64_MAX - 1));
  CHECK(w.Check(UINT64_MAX));
}

// 10,000 genuine client packets, delivered out of order (displacement < 64)
// among bit-flipped copies, replays of delivered packets, reflections of the
// host's own packets, packets of another session and stale packets.
TEST(TestReplayAndForgeryFuzz) {
  const Bytes master = shs_test::Rng(11).Fill(32);
  const uint64_t sid = 0x5eed5eed5eed5eedull;
  const SessionKeys keys = DeriveSessionKeys(master.data(), sid);
  SecureChannel client(keys, sid, SecureChannel::Side::kClient);
  SecureChannel host(keys, sid, SecureChannel::Side::kHost);
  SecureChannel hostTx(keys, sid, SecureChannel::Side::kHost);  // host packets to reflect
  const SessionKeys other = DeriveSessionKeys(master.data(), sid + 1);
  SecureChannel otherClient(other, sid + 1, SecureChannel::Side::kClient);
  shs_test::Rng rng(12345);

  constexpr int kPackets = 10'000;
  std::vector<Bytes> sent;
  sent.reserve(kPackets);
  for (int i = 0; i < kPackets; ++i) {
    const Bytes inner = rng.Fill(static_cast<size_t>(rng.Next() % 400));
    uint8_t out[kMaxDatagram];
    const size_t n = client.Seal(PacketType::kMediaFeedback, inner.data(), inner.size(), out);
    CHECK(n == inner.size() + kOverhead);
    sent.emplace_back(out, out + n);
  }
  std::vector<int> order(kPackets);
  for (int i = 0; i < kPackets; ++i) order[static_cast<size_t>(i)] = i;
  for (int base = 0; base < kPackets; base += 64) {
    const int end = std::min(kPackets, base + 64);
    for (int i = end - 1; i > base; --i) {
      const int j = base + static_cast<int>(rng.Next() % static_cast<uint64_t>(i - base + 1));
      std::swap(order[static_cast<size_t>(i)], order[static_cast<size_t>(j)]);
    }
  }
  int accepted = 0, forgeriesAccepted = 0, replaysAccepted = 0, reflectionsAccepted = 0, foreignAccepted = 0;
  int forgeries = 0, replays = 0, reflections = 0, foreign = 0;
  std::vector<int> delivered;
  uint8_t inner[kMaxInner];
  size_t innerLen = 0;
  OuterHeader h;
  for (int idx : order) {
    const Bytes& pkt = sent[static_cast<size_t>(idx)];
    if (rng.Next() % 5 == 0) {
      Bytes bad = pkt;
      const size_t bit = static_cast<size_t>(rng.Next() % (bad.size() * 8));
      bad[bit / 8] ^= static_cast<uint8_t>(1u << (bit % 8));
      ++forgeries;
      forgeriesAccepted += host.Open(bad.data(), bad.size(), &h, inner, &innerLen) == SecureChannel::OpenResult::kOk;
    }
    if (host.Open(pkt.data(), pkt.size(), &h, inner, &innerLen) == SecureChannel::OpenResult::kOk) ++accepted;
    delivered.push_back(idx);
    if (rng.Next() % 5 == 0) {
      const int old = delivered[static_cast<size_t>(rng.Next() % delivered.size())];
      const Bytes& again = sent[static_cast<size_t>(old)];
      ++replays;
      replaysAccepted += host.Open(again.data(), again.size(), &h, inner, &innerLen) == SecureChannel::OpenResult::kOk;
    }
    if (rng.Next() % 10 == 0) {
      // The host's own datagram bounced back at it (same session, same
      // sequence range): the direction salt and key differ.
      uint8_t out[kMaxDatagram];
      const Bytes body = rng.Fill(64);
      const size_t n = hostTx.Seal(PacketType::kMediaFeedback, body.data(), body.size(), out);
      ++reflections;
      reflectionsAccepted += host.Open(out, n, &h, inner, &innerLen) == SecureChannel::OpenResult::kOk;
      // And at the client that never sent it... it is the client's own
      // direction that is refused there.
      Bytes mine = pkt;
      reflectionsAccepted += client.Open(mine.data(), mine.size(), &h, inner, &innerLen) == SecureChannel::OpenResult::kOk;
      ++reflections;
    }
    if (rng.Next() % 20 == 0) {
      uint8_t out[kMaxDatagram];
      const Bytes body = rng.Fill(32);
      const size_t n = otherClient.Seal(PacketType::kMediaFeedback, body.data(), body.size(), out);
      // Rewrite the session id so only the key tells them apart.
      Bytes spoof(out, out + n);
      for (int i = 0; i < 8; ++i) spoof[4 + static_cast<size_t>(i)] = static_cast<uint8_t>(sid >> (56 - 8 * i));
      ++foreign;
      foreignAccepted += host.Open(spoof.data(), spoof.size(), &h, inner, &innerLen) == SecureChannel::OpenResult::kOk;
    }
  }
  // Every delivered packet once more, now that the window moved on.
  int lateAccepted = 0;
  for (const Bytes& pkt : sent)
    lateAccepted += host.Open(pkt.data(), pkt.size(), &h, inner, &innerLen) == SecureChannel::OpenResult::kOk;
  std::printf("L1-1 replay fuzz: %d/%d valid accepted, forgeries %d/%d, replays %d/%d, reflections %d/%d, "
              "foreign %d/%d, late replays %d/%d accepted\n",
              accepted, kPackets, forgeriesAccepted, forgeries, replaysAccepted, replays, reflectionsAccepted,
              reflections, foreignAccepted, foreign, lateAccepted, kPackets);
  CHECK(accepted == kPackets);
  CHECK(forgeries > 1000 && forgeriesAccepted == 0);
  CHECK(replays > 1000 && replaysAccepted == 0);
  CHECK(reflections > 1000 && reflectionsAccepted == 0);
  CHECK(foreign > 100 && foreignAccepted == 0);
  CHECK(lateAccepted == 0);
  // A packet 128 or more behind the newest is refused even if never seen.
  SecureChannel host2(keys, sid, SecureChannel::Side::kHost);
  CHECK(host2.Open(sent[200].data(), sent[200].size(), &h, inner, &innerLen) == SecureChannel::OpenResult::kOk);
  CHECK(host2.Open(sent[72].data(), sent[72].size(), &h, inner, &innerLen) == SecureChannel::OpenResult::kReplayed);
  CHECK(host2.Open(sent[73].data(), sent[73].size(), &h, inner, &innerLen) == SecureChannel::OpenResult::kOk);
  // Wiped channels open and seal nothing.
  host2.Wipe();
  CHECK(host2.Open(sent[201].data(), sent[201].size(), &h, inner, &innerLen) != SecureChannel::OpenResult::kOk);
  uint8_t out[kMaxDatagram];
  CHECK(host2.Seal(PacketType::kHeartbeat, inner, 16, out) == 0);
  // Oversized inner payloads are refused.
  Bytes big(kMaxInner + 1);
  CHECK(client.Seal(PacketType::kVideoShard, big.data(), big.size(), out) == 0);
  CHECK(client.Seal(PacketType::kVideoShard, big.data(), kMaxInner, out) == kMaxDatagram);
}

TEST(TestOuterHeaderRejectsGarbage) {
  uint8_t pkt[64] = {};
  OuterHeader h;
  CHECK(!DecodeOuterHeader(pkt, sizeof(pkt), &h));  // no magic
  pkt[0] = kMagic;
  pkt[1] = 0x13;
  CHECK(DecodeOuterHeader(pkt, sizeof(pkt), &h) && h.type == PacketType::kVideoShard);
  pkt[1] = 0x23;  // version 2
  CHECK(!DecodeOuterHeader(pkt, sizeof(pkt), &h));
  pkt[1] = 0x17;  // unknown type
  CHECK(!DecodeOuterHeader(pkt, sizeof(pkt), &h));
  pkt[1] = 0x10;
  CHECK(!DecodeOuterHeader(pkt, sizeof(pkt), &h));
  pkt[1] = 0x13;
  CHECK(!DecodeOuterHeader(pkt, kOverhead - 1, &h));  // no room for a tag
  Bytes big(kMaxDatagram + 1, 0);
  big[0] = kMagic;
  big[1] = 0x13;
  CHECK(!DecodeOuterHeader(big.data(), big.size(), &h));
}

// test_vectors/udp_media_v1.json: everything in it is recomputed here.
TEST(TestGoldenVectors) {
  std::string text;
  CHECK(shs_test::ReadFile(SHS_UDP_VECTORS_PATH, &text));
  shs_test::Json root;
  CHECK(shs_test::JsonParser(text).Parse(&root));
  CHECK(root["version"].i == 1);
  int checked = 0;

  for (const auto& v : root["keys"].arr) {
    const Bytes master = Unhex(v["master_secret"].str);
    const SessionKeys k = DeriveSessionKeys(master.data(), shs_test::Be64(Unhex(v["session_id"].str)));
    CHECK(Hex(k.c2h, 32) == v["k_c2h"].str);
    CHECK(Hex(k.h2c, 32) == v["k_h2c"].str);
    CHECK(Hex(k.saltC2h, 4) == v["salt_c2h"].str);
    CHECK(Hex(k.saltH2c, 4) == v["salt_h2c"].str);
    CHECK(Hex(k.token, 32) == v["k_token"].str);
    ++checked;
  }
  for (const auto& v : root["path_tokens"].arr) {
    const Bytes key = Unhex(v["k_token"].str);
    const Bytes ip = Unhex(v["src_ip_bytes"].str);
    const uint32_t t = PathToken(key.data(), ip.data(), ip.size(), static_cast<uint16_t>(v["src_port"].i),
                                 shs_test::Be64(Unhex(v["probe_nonce"].str)));
    char buf[9];
    std::snprintf(buf, sizeof(buf), "%08x", t);
    CHECK(v["path_token"].str == buf);
    ++checked;
  }
  int c2h = 0, h2c = 0;
  for (const auto& v : root["datagrams"].arr) {
    const Bytes key = Unhex(v["key"].str);
    const Bytes salt = Unhex(v["salt"].str);
    const Bytes inner = Unhex(v["inner"].str);
    OuterHeader h;
    h.type = static_cast<PacketType>(v["type_code"].i);
    h.generation = static_cast<uint16_t>(v["generation"].i);
    h.sessionId = shs_test::Be64(Unhex(v["session_id"].str));
    h.seq = shs_test::Be64(Unhex(v["packet_seq"].str));
    CHECK(Hex(MakeNonce(salt.data(), h.seq).data(), kNonceSize) == v["nonce"].str);
    uint8_t out[kMaxDatagram];
    const size_t n = SealDatagram(key.data(), salt.data(), h, inner.data(), inner.size(), out);
    CHECK(n <= kMaxDatagram);
    CHECK(Hex(out, n) == v["datagram"].str);
    const Bytes dg = Unhex(v["datagram"].str);
    OuterHeader back;
    uint8_t opened[kMaxInner];
    size_t openedLen = 0;
    CHECK(OpenDatagram(key.data(), salt.data(), dg.data(), dg.size(), &back, opened, &openedLen));
    CHECK(Bytes(opened, opened + openedLen) == inner);
    CHECK(back.seq == h.seq && back.generation == h.generation && back.type == h.type);
    (v["direction"].str == "c2h" ? c2h : h2c)++;
    ++checked;
  }
  CHECK(c2h >= 2 && h2c >= 2);

  {
    const auto& v = root["probe_req"];
    ProbeReq p;
    p.probeNonce = shs_test::Be64(Unhex(v["probe_nonce"].str));
    p.clientMonoUs = static_cast<uint64_t>(v["client_mono_us"].i);
    p.maxUdpPayload = static_cast<uint16_t>(v["max_udp_payload"].i);
    CHECK(Hex(EncodeProbeReq(p)) == v["encoded"].str);
    const Bytes enc = Unhex(v["encoded"].str);
    const auto d = DecodeProbeReq(enc.data(), enc.size());
    CHECK(d && d->probeNonce == p.probeNonce && d->clientMonoUs == p.clientMonoUs && enc.size() == kProbeInnerSize);
    ++checked;
  }
  {
    const auto& v = root["probe_ack"];
    ProbeAck p;
    p.probeNonce = shs_test::Be64(Unhex(v["probe_nonce"].str));
    p.clientMonoUs = static_cast<uint64_t>(v["client_mono_us"].i);
    p.hostMonoUs = static_cast<uint64_t>(v["host_mono_us"].i);
    p.pathToken = static_cast<uint32_t>(shs_test::Be64(Unhex(v["path_token"].str)));
    CHECK(Hex(EncodeProbeAck(p)) == v["encoded"].str);
    ++checked;
  }
  {
    const auto& v = root["heartbeat"];
    Heartbeat hb;
    hb.senderMonoUs = static_cast<uint64_t>(v["sender_mono_us"].i);
    hb.echoedPeerMonoUs = static_cast<uint64_t>(v["echoed_peer_mono_us"].i);
    CHECK(Hex(EncodeHeartbeat(hb)) == v["encoded"].str);
    ++checked;
  }
  {
    const auto& v = root["shard_header"];
    VideoShardHeader h;
    h.frameSeq = static_cast<uint32_t>(v["frame_seq"].i);
    h.frameTotalLen = static_cast<uint32_t>(v["frame_total_len"].i);
    h.sendMicros = static_cast<uint32_t>(v["send_micros"].i);
    h.captureDelta100us = static_cast<uint16_t>(v["capture_delta_100us"].i);
    h.formatEpoch = static_cast<uint16_t>(v["format_epoch"].i);
    h.regionEpoch = static_cast<uint16_t>(v["region_epoch"].i);
    h.flags = static_cast<uint8_t>(v["flags"].i);
    h.totalBlocks = static_cast<uint8_t>(v["total_blocks"].i);
    h.blockIdx = static_cast<uint8_t>(v["block_idx"].i);
    h.shardIdx = static_cast<uint8_t>(v["shard_idx"].i);
    h.blockK = static_cast<uint8_t>(v["block_k"].i);
    h.blockM = static_cast<uint8_t>(v["block_m"].i);
    uint8_t enc[kShardHeaderSize];
    EncodeShardHeader(h, enc);
    CHECK(Hex(enc, sizeof(enc)) == v["encoded"].str);
    const auto d = DecodeShardHeader(enc, sizeof(enc));
    CHECK(d && d->frameSeq == h.frameSeq && d->sendMicros == h.sendMicros && d->blockM == h.blockM &&
          d->flags == h.flags);
    ++checked;
  }
  {
    const auto& v = root["inline_meta"];
    InlineMeta m;
    m.regionX = static_cast<uint16_t>(v["region_x"].i);
    m.regionY = static_cast<uint16_t>(v["region_y"].i);
    m.regionW = static_cast<uint16_t>(v["region_w"].i);
    m.regionH = static_cast<uint16_t>(v["region_h"].i);
    m.codec = static_cast<uint8_t>(v["codec"].i);
    for (const auto& ps : v["parameter_sets"].arr) m.parameterSets.push_back(Unhex(ps.str));
    CHECK(Hex(EncodeInlineMeta(m)) == v["encoded"].str);
    const Bytes sample = Unhex(v["sample"].str);
    const Bytes env = BuildFrameEnvelope(&m, sample.data(), sample.size());
    CHECK(Hex(env) == v["envelope"].str);
    // Idempotent: unpack, repack, same bytes.
    const auto view = SplitFrameEnvelope(kFlagKeyframe | kFlagInlineMeta, env.data(), env.size());
    CHECK(view && view->meta && *view->meta == m);
    CHECK(view && Bytes(view->sample, view->sample + view->sampleLen) == sample);
    CHECK(view && view->meta && EncodeInlineMeta(*view->meta) == EncodeInlineMeta(m));
    ++checked;
  }
  {
    const auto& v = root["media_feedback"];
    MediaFeedback f;
    f.lastDecodedFrameSeq = static_cast<uint32_t>(v["last_decoded_frame_seq"].i);
    f.lastCompleteFrameSeq = static_cast<uint32_t>(v["last_complete_frame_seq"].i);
    f.receivedKbps = static_cast<uint32_t>(v["received_kbps"].i);
    f.owdUs = static_cast<int32_t>(v["owd_us"].i);
    f.lossQ16 = static_cast<uint16_t>(v["loss_q16"].i);
    f.sshRttMs = static_cast<uint16_t>(v["ssh_rtt_ms"].i);
    f.ackSeq = static_cast<uint32_t>(v["ack_seq"].i);
    f.flags = static_cast<uint8_t>(v["flags"].i);
    for (const auto& n : v["nacks"].arr)
      f.nacks.push_back(NackEntry{static_cast<uint32_t>(n[0].i), static_cast<uint8_t>(n[1].i),
                                  static_cast<uint8_t>(n[2].i)});
    CHECK(Hex(EncodeMediaFeedback(f)) == v["encoded"].str);
    const Bytes enc = Unhex(v["encoded"].str);
    const auto d = DecodeMediaFeedback(enc.data(), enc.size());
    CHECK(d && d->owdUs == f.owdUs && d->ackSeq == f.ackSeq && d->nacks == f.nacks);
    ++checked;
  }
  for (const auto& v : root["fec"].arr) {
    const int k = static_cast<int>(v["k"].i);
    const int m = static_cast<int>(v["m"].i);
    const size_t len = static_cast<size_t>(v["shard_len"].i);
    std::vector<Bytes> data;
    std::vector<size_t> lens;
    for (const auto& d : v["data"].arr) {
      data.push_back(Unhex(d.str));
      lens.push_back(data.back().size());
    }
    CHECK(static_cast<int>(data.size()) == k);
    std::vector<Bytes> parity(static_cast<size_t>(m), Bytes(len));
    std::vector<const uint8_t*> dp;
    std::vector<uint8_t*> pp;
    for (auto& d : data) dp.push_back(d.data());
    for (auto& p : parity) pp.push_back(p.data());
    CHECK(FecEncode(k, m, dp.data(), lens.data(), len, pp.data()));
    for (int j = 0; j < m; ++j) CHECK(Hex(parity[static_cast<size_t>(j)]) == v["parity"][static_cast<size_t>(j)].str);
    // Erase the listed data shards and rebuild them from the expected parity.
    std::vector<Bytes> shards;
    std::vector<uint8_t*> ptrs;
    bool present[44];
    for (int i = 0; i < k; ++i) {
      Bytes s = data[static_cast<size_t>(i)];
      s.resize(len, 0);
      shards.push_back(s);
      present[i] = true;
    }
    for (int j = 0; j < m; ++j) {
      shards.push_back(Unhex(v["parity"][static_cast<size_t>(j)].str));
      present[k + j] = true;
    }
    for (const auto& e : v["erased_data_shards"].arr) {
      const size_t i = static_cast<size_t>(e.i);
      std::fill(shards[i].begin(), shards[i].end(), uint8_t{0x5a});
      present[i] = false;
    }
    for (auto& s : shards) ptrs.push_back(s.data());
    CHECK(FecDecode(k, m, ptrs.data(), present, len));
    for (int i = 0; i < k; ++i) {
      Bytes want = data[static_cast<size_t>(i)];
      want.resize(len, 0);
      CHECK(shards[static_cast<size_t>(i)] == want);
    }
    ++checked;
  }
  {
    const auto& v = root["packetize"];
    FrameInfo fi;
    fi.frameSeq = static_cast<uint32_t>(v["frame_seq"].i);
    fi.captureDelta100us = static_cast<uint16_t>(v["capture_delta_100us"].i);
    fi.formatEpoch = static_cast<uint16_t>(v["format_epoch"].i);
    fi.regionEpoch = static_cast<uint16_t>(v["region_epoch"].i);
    fi.flags = static_cast<uint8_t>(v["flags"].i);
    const Bytes env = Unhex(v["envelope"].str);
    const auto shards =
        Packetize(fi, env.data(), env.size(), FecParams{static_cast<int>(v["max_k"].i), static_cast<int>(v["m"].i)});
    CHECK(shards.size() == v["inners"].size());
    for (size_t i = 0; i < shards.size() && i < v["inners"].size(); ++i) CHECK(Hex(shards[i].inner) == v["inners"][i].str);
    // And back: drop one data shard per block, rebuild through the parity.
    Reassembler r;
    for (size_t i = 0; i < shards.size(); ++i) {
      if (shards[i].type == PacketType::kVideoShard && shards[i].header.shardIdx == 0) continue;
      const Bytes in = Unhex(v["inners"][i].str);
      CHECK(r.OnShard(in.data(), in.size(), 0));
    }
    const auto done = r.TakeCompleted();
    CHECK(done.size() == 1 && done[0].envelope == env && done[0].usedParity);
    ++checked;
  }
  std::printf("L1-1 golden vectors: %d vector groups matched byte for byte\n", checked);
  CHECK(checked >= 20);
}

}  // namespace
