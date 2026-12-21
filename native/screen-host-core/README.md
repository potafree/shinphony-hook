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
| `include/screen_host/` | Their headers, `session_deps.h` and `server_config.h`. |
| `tools/` | `screen_e2e_probe` (`e2e_probe.*`, `probe_net.*`: POSIX sockets and Winsock 2). |
| `tests/` | `screen_host_core_tests`: the core's unit tests and the probe against a loopback mock host (`mock_host.*`). |

## Build and test

```sh
cmake -S native/screen-host-core -B build/core -DCMAKE_BUILD_TYPE=Release
cmake --build build/core
ctest --test-dir build/core --output-on-failure
```

With the Visual Studio generator add `--config Release` to the build and
`-C Release` to ctest.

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
