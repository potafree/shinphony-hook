# screen-host-core

The platform-independent part of the Hook's remote screen hosts (engine C,
`docs/screen-protocol.md`), in C++20, and `screen_e2e_probe`, an engine C
client for end-to-end checks of a running host on any platform. The platform
hosts (`native/screen-host-windows`, later others) add this folder with
`add_subdirectory` and link `screen_host_core`.

Builds with Clang, GCC and MSVC; no dependencies beyond the C++ standard
library (and Winsock 2 for the probe on Windows).

## Layout

| Path | What |
| --- | --- |
| `src/protocol.cpp` | Engine C framing, strict client message decoding, host message encoding. |
| `src/session.cpp` | One session behind interfaces (`session_deps.h`: video pipeline, input sink, transport): Welcome/Stats/VideoFormat, Pong, Settings, Pause/Resume, DesktopState, refine, Region, Stats/Timing, cursor messages, rate admission. |
| `src/rate.cpp` | Pacing: max fps, send budget 2 x RTT, bitrate back-off and climb. |
| `src/ticket.cpp` | Ticket names and JSON, acks, the token gate (single use, 60 s, every nonce remembered). |
| `src/input_map.cpp` | Keysyms to US-position scan codes or Unicode, text runs. |
| `src/nal.cpp`, `src/video_math.cpp` | Annex B to length-prefixed NAL units, picture size, region plan, changed rows, percentiles. |
| `src/udp_*.cpp`, `src/shs_udp.cpp` | UDP media v1 (see below) and its C ABI. |
| `include/screen_host/` | Their headers, `session_deps.h`, `server_config.h` and `shs_udp.h`. |
| `test_vectors/udp_media_v1.json` | Golden UDP media vectors for other implementations (written by `tools/udp_media_vectors.cpp`). |
| `tools/` | `screen_e2e_probe` (`e2e_probe.*`, `probe_net.*`: POSIX sockets and Winsock 2), `udp_media_vectors`. |
| `tests/` | `screen_host_core_tests`: the core's unit tests, the probe against a loopback mock host (`mock_host.*`) and the UDP media simulations; `shs_udp_abi_smoke` (`test_udp_abi.c`, plain C99). |

## Build and test

```sh
cmake -S native/screen-host-core -B build/core -DCMAKE_BUILD_TYPE=Release
cmake --build build/core
ctest --test-dir build/core --output-on-failure
```

With the Visual Studio generator add `--config Release` to the build and
`-C Release` to ctest.

## UDP media v1

The video fast path next to the SSH stream: authenticated datagrams of at
most 1200 bytes, FEC, pacing and delay-based rate control. Input, control and
the fallback video stay on SSH. Nothing here opens a socket or reads a clock;
the hosts wire it up. No dependencies; the cryptography follows the public
specifications named in each header.

| Header | What |
| --- | --- |
| `udp_crypto.h` | ChaCha20-Poly1305 (RFC 8439), SHA-256, HMAC, HKDF-SHA256 (RFC 5869); per-session keys `HKDF(master secret, salt = session id)` with the labels `shinphony-udp-v1-{c2h,h2c,iv-c2h,iv-h2c,cookie}`; nonce = 4-byte direction salt + 64-bit packet sequence; path token; 128-packet replay window, moved only after the tag verified. |
| `udp_wire.h` | 20-byte cleartext header (magic `0x53`, version 1, type, generation, session id, sequence) as associated data, payload, 16-byte tag. PROBE_REQ/ACK (64-byte payloads: no amplification), VIDEO_SHARD/FEC_SHARD with the 24-byte shard header, MEDIA_FEEDBACK, HEARTBEAT, inline Region/VideoFormat for keyframes and their epochs. |
| `udp_fec.h` | Systematic Cauchy Reed-Solomon over GF(2^8) (0x11d), k <= 32 data and m <= 12 parity shards, `C[j][i] = 1 / (i ^ (32 + j))`. |
| `udp_sharder.h` | Loss tiers (tier 0: P k <= 16 m 1, keyframe k <= 16 m 2; tier 1 from 0.3%: 15/3, 12/4; tier 2 above 2.5%: 10/4, 8/4), the packetizer (1140-byte shards), the 256-shard retransmit ring, the reassembler with the NACK selector (RTT <= 120 ms), and the sequence gate that only passes a P-frame right after the last decoded frame. |
| `udp_pacer.h` | Token bucket at 1.25 x the wire rate (1.5 x for keyframes), at most 8 packets / 9.6 KB at once. |
| `udp_rate.h` | Delay-gradient controller from MEDIA_FEEDBACK: 10 s windowed minimum delay, queueing delay EWMA and 200 ms trend, SSH RTT guard, in-flight bound, FEC-aware encoder target, refine boost off at >= 1% loss, 300 ms clamp and 600 ms fallback. |
| `udp_session.h` | Host and client sessions over the above, path validation before any video. |
| `shs_udp.h` | The host session as a plain C ABI (for the Swift macOS host). |

Changes from the first design: MEDIA_FEEDBACK carries the raw one-way delay
sample (`owd_us`; the host owns the estimator), loss as `loss_q16` (65535 =
100%, fine enough for the 0.3% tier step), `ack_seq` (highest packet sequence
received, for bytes in flight without counting lost packets) and a flags byte
(bit 0: keyframe request). A NACK goes out in two feedback datagrams at least
10 ms apart, and a shard whose retransmission does not arrive in
1.5 x RTT + 20 ms is asked for once more, with one spare; without that a
single lost feedback datagram or one burst costs a keyframe.

Regenerate the vectors after a wire change (the tests fail until the file
matches):

```sh
build/core/udp_media_vectors > native/screen-host-core/test_vectors/udp_media_v1.json
```

## screen_e2e_probe

Arm a token first (`shinphony-hook screen arm --json` with the token on
stdin), then point the probe at the host's port, on the same machine or at
the local end of an `ssh -L` forward. The token is read from stdin or a
file, never from the command line.

```sh
printf '%s\n' "$TOKEN" | screen_e2e_probe --port 47310 --token-stdin --seconds 10 \
  --max 1920x1080 --fps 60 --region-at 4 480,270,960,540 --region-at 6 0,0,0,0
```

Options (`--help`): `--host IPV4`, `--seconds S`, `--max WxH`, `--fps N`,
`--preset N`, `--mbps X` (Settings is sent when any of these three is
given), `--ping-ms N`, `--keyframe-at S`, `--pause-at S` with
`--pause-for S`, `--pointer-at S` (moves the pointer, no buttons, to the
picture's centre and back, each checked through the host's Cursor
messages), `--clipboard-at S TEXT` (sets the host's clipboard),
`--region-at S X,Y,W,H` (repeatable; W 0 is the whole picture again) and
`--dump FILE` (the video as an Annex B stream).

`--udp` takes a UdpOffer: it probes, activates, decodes the UDP frames
alongside the SSH ones and sends MEDIA_FEEDBACK and TcpMediaFeedback.
`--udp-loss PCT` drops that share of incoming datagrams (`--udp-seed N`),
`--udp-drop-at S` drops all of them from S seconds on (a blackhole: the
probe and host fall back to SSH within 650 ms). The JSON then has
`udp:{offered, active, activeAtEnd, upgradeMs, framesUdp, framesTcp,
fecRecovered, nacksSent, fallbacks, fallbackMs, videoBeforeActivate, ...}`.
`screen_udp_loopback_host --token-file FILE --udp-bind 127.0.0.1` is a host
made of the real `shs::Session` and socket with synthetic video, to try it on
any machine; `screen_host_run --udp-bind IP` does the same with a real host.

It prints one JSON line and exits 0 when the session ran, 1 when it failed
(`step`: `connect`, `bye`, `closed`, `protocol`, `accepted`) and 2 on a
usage error. The fields:

| Field | What |
| --- | --- |
| `connectMs`, `acceptedMs`, `welcomeMs`, `firstFrameMs` | Connect time, then each after connecting. |
| `frames`, `keyframes`, `fps`, `mbps` | Frames arrived; fps from the first to the last frame; video bit rate from the first frame to the end. |
| `clock`, `captureToArrivedMs` | VideoFrame's capture stamp to its arrival (`n`, `p50`, `p95`, `max`). The hosts stamp frames with the machine's monotonic clock (QueryPerformanceCounter, CLOCK_MONOTONIC), the probe's `steady_clock` on the same machine: `shared`. A stamp that cannot be this clock (after the arrival, or over a minute old) gives `unaligned`, and the values are relative to the fastest frame. |
| `frameGapsMs`, `gapsOver100Ms`, `gapsOver500Ms` | Time between frame arrivals. A still screen sends no frames, so gaps are only stalls when the picture moves. |
| `pings`, `pongMs` | Pings sent (none while paused) and the round trips. |
| `targetMbps`, `timing` | The last Stats target and the last Timing (capture->encoded, encoded->sent, frames sent, pictures). |
| `pause` | `bytesWhilePaused` (from 250 ms after Pause to Resume) and `resumeKeyframeMs`. |
| `requestedKeyframeMs`, `pointer`, `clipboard`, `regions` | What each request brought back and how long it took. The clipboard text is not reported. |
| `desktopState`, `inputBlocked`, `bye`, `byeDetail`, `types` | The last DesktopState and InputBlocked, Bye, and a count per message type. |

## run_screen_e2e.py

The Layer 2 evaluator, the same on macOS, Windows and Linux. Start the
platform's `e2e_target` (`--work-dir DIR`, `--windowed WxH`,
`--set-clipboard TEXT`; its files are described in
`native/screen-host-linux/tools/e2e_record.h`), arm a token, then:

```sh
python3 native/screen-host-core/tools/run_screen_e2e.py --work-dir DIR \
  --probe build/core/screen_e2e_probe --port 47310 --token-file TOKEN_FILE \
  --seconds 10 --report report.json
```

It waits for `ready.json`, runs the probe for steady video (frame rate, no
stall over 500 ms, the host's clipboard round trip) and for Region, Refine and
clear, reads the target's `events.jsonl`, `typed.txt` and `status.json`, and
prints one JSON report of `pass`, `fail` and `skip` checks. Clicks and the drag
must land within 2 points, the typed text (ASCII, CJK, emoji and a ZWJ
sequence) must match code point for code point, and no modifier may stay held.
Swatch colours are read from a decoded frame when `ffmpeg` is on the PATH
(a test aid, never linked or shipped), else that check is skipped. With
`--drive-input` the probe injects the clicks, drag and text itself when it has
`--click-at`, `--drag-at` and `--type-at`; the current probe has none of them,
so those checks are skipped with that reason, and the target's records are
judged as they are when another tool injected the input. Exit status 0: no
check failed; 1: one failed; 2: usage. Tests:
`python3 -m unittest native/screen-host-core/tools/test_run_screen_e2e.py`.
