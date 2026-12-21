# screen-host-windows

The Windows side of the Hook's remote screen (engine C protocol, see
`docs/screen-protocol.md` once it lands): capture, encode, input and a
loopback server, as a static library, plus a small bench.

Built from Microsoft documentation only (DXGI Desktop Duplication, D3D11
video processor, Media Foundation hardware encoders, SendInput).

## Layout

The platform-independent pieces live in `native/screen-host-core` (shared
with other hosts); this folder adds the Windows parts and links
`screen_host_core`.

| Path | What |
| --- | --- |
| `../screen-host-core/src/protocol.cpp` | Engine C framing, strict client message decoding, host message encoding (DesktopState 0x8E included). |
| `../screen-host-core/src/session.cpp` | One session, platform-independent, behind interfaces (video pipeline, input sink, transport): Welcome/Stats/VideoFormat, Pong, Settings, Pause/Resume, input only while the desktop is active, DesktopState, refine, Stats/Timing, cursor messages, rate admission. |
| `../screen-host-core/src/rate.cpp` | Pacing: max fps, send budget 2 x RTT, bitrate back-off and climb (the macOS host's rules). |
| `../screen-host-core/src/ticket.cpp`, `src/ticket_watcher_win.cpp` | Ticket names and JSON, acks, the token gate (single use, 60 s, every nonce remembered); the folder watcher with owner-only ACL checks. |
| `../screen-host-core/src/input_map.cpp`, `src/input_win.cpp` | Keysyms to US-position scan codes or Unicode, text runs, virtual-desktop coordinates; the SendInput injector and the clipboard. |
| `src/server_win.cpp` | 127.0.0.1, first free port of 47310-47319 (exclusive), pre-auth rules, one session on a strand + reader + writer. |
| `src/pipeline_win.cpp` | A session's capture thread: Desktop Duplication -> video processor -> encoder, cursor (PNG via `src/cursor_win.cpp`), secure desktop polling. |
| `src/host_win.cpp` | `ScreenHost`: what the Hook App embeds (C++ class and C API), status.json. |
| `src/d3d.cpp`, `src/capture_dxgi.cpp`, `src/convert_d3d.cpp`, `src/encoder_mf.cpp` | Device, Desktop Duplication, BGRA to NV12 scaling, the asynchronous hardware MFT (HEVC else H.264, low latency, peak-constrained VBR, refine mode). |
| `../screen-host-core/src/nal.cpp`, `../screen-host-core/src/video_math.cpp` | Annex B to length-prefixed NAL units, picture size, changed rows, percentiles. |
| `bench/` | `screen_host_bench`: capture -> convert -> encode for N seconds, one JSON line. |
| `tools/` | `screen_host_run` (the host on its own) and `screen_host_probe` (an engine C client for end-to-end checks). |
| `tests/` | Unit tests (`screen_host_tests`: the core's tests from `../screen-host-core/tests` and the Windows parts); Windows parts run against temp folders, loopback ports 47380-47399 and capturing sinks. |

## In the Hook App

```cpp
shs::ScreenHost::Options o;
o.stateDir = stateDir;                 // the Hook state folder (the CLI owns the path)
shs::ScreenHost host(o);
host.Start(savedSwitch);               // the switch is applied before waiting tickets are answered
host.SetEnabled(on);                   // the user's switch
```

or the C API (`shs_host_create(stateDir, enabled)`, `shs_host_set_enabled`,
`shs_host_status`, `shs_host_destroy`). The process should be per-monitor
DPI aware (v2) so capture, cursor and input use physical pixels, and keep to
one instance per session: `shinphony-hook screen arm` starts the app through
the scheduled task `Shinphony Hook App` only when it is not running.

RegionRequest (zoom) works as on the macOS host: the region is clamped to the
picture and widened to even edges (`PlanRegion` in `../screen-host-core/src/video_math.cpp`),
cropped by the video processor at the display's native density (capped by
the client's size and 3840), encoded by a new encoder (frames of the old one
are dropped by their epoch), and its first still picture gets one refine
keyframe 0.3 s later, also in Data saver. Input and cursor stay in
full-picture pixels; a capture restart drops the region (Region 0).

Not supported yet: CaretWatch (no Caret messages). A display mode change keeps the
session's video size. The first Ping of a session is answered once capture
and the encoder have started (about 0.1-0.5 s).

## End-to-end check

In the signed-in session start `screen_host_run --state-dir <scratch folder>`
(for example through a scheduled task), then from anywhere on the machine
`screen_host_probe --state-dir <same folder> --seconds 5` arms a ticket,
connects and prints what arrived. With the Hook CLI: put `screen_host_run.exe`
as `hook-app\shinphony_hook_app.exe` next to the CLI with a
`shinphony_hook_app.exe.state-dir` file naming the scratch folder, and run
`shinphony-hook --state-dir <folder> screen arm --json` with a token on
stdin, then `screen_host_probe --state-dir <folder> --token <token>`.

`screen_e2e_probe` (`native/screen-host-core`) is the same kind of client
for every host: it takes the token on stdin and the port, and reports frame
rate, capture->arrived latency, bit rate and frame gaps.

## Build (on Windows, Visual Studio 2022 or later with C++ tools, CMake, Ninja)

```
tool\build.cmd            :: Release; configures, builds, runs the unit tests
```

## Bench

Desktop Duplication needs the signed-in user's desktop, so the bench must run
in the interactive session, not in an SSH session.
`tool\run_interactive.ps1` runs it through a temporary scheduled task
(interactive, limited rights) and prints the result:

```
powershell -NoProfile -ExecutionPolicy Bypass -File tool\run_interactive.ps1 ^
  -Exe %CD%\build\screen_host_bench.exe ^
  -Arguments "--seconds 8 --max 1920x1080 --out %CD%\build\bench.json" ^
  -OutFile %CD%\build\bench.json
```

Options: `--seconds N`, `--fps N` (default 60), `--max WxH` (0x0 = native),
`--codec auto|hevc|h264`, `--mbps N` (default: engine C's size rule, 0.1
bit/pixel at 30 fps, at most 20 Mbit/s), `--animate none|box|full` (a test
pattern window, scrolling text and a moving bar, that never takes focus),
`--dump FILE` (Annex B stream), `--trace FILE` (per-frame submit/output
times), and tuning switches `--rc`, `--low-latency`, `--mf-low-latency`,
`--realtime`, `--qvs`, `--gpu-sync`, `--flush`, `--timer1ms`.

`captureToEncodedMs` runs from `AcquireNextFrame` returning to the encoded
access unit; `presentToEncodedMs` from DXGI's `LastPresentTime`. CPU is the
bench process, test pattern painting included (the `full` pattern paints the
whole screen with GDI and dominates it).

### Results: Windows 11, AMD Radeon integrated graphics, 2560x1440 at 60 Hz

8 s each, `--rc 1` (now the default), test pattern window.

| codec | size | pattern | target fps | fps | Mbit/s (target) | capture->encoded p50 / p95 / max ms |
| --- | --- | --- | --- | --- | --- | --- |
| HEVC | 1920x1080 | box | 60 | 58.2 | 6.04 (6.22) | 17.3 / 32.8 / 34.8 |
| HEVC | 1920x1080 | box | 30 | 30.0 | 6.30 (6.22) | 34.1 / 50.8 / 66.5 |
| HEVC | 1920x1080 | full | 60 | 59.2 | 6.14 (6.22) | 17.5 / 29.5 / 35.4 |
| HEVC | 2560x1440 | box | 60 | 58.6 | 10.81 (11.06) | 17.3 / 28.4 / 34.6 |
| HEVC | 2560x1440 | full | 60 | 58.8 | 10.92 (11.06) | 17.4 / 30.3 / 49.9 |
| HEVC | 2560x1440 | full | 30 | 29.9 | 6.44 (11.06) | 34.1 / 51.0 / 59.8 |
| H.264 | 1920x1080 | box | 60 | 53.7 | 5.59 (6.22) | 28.4 / 35.7 / 37.7 |
| H.264 | 1920x1080 | full | 60 | 53.1 | 5.52 (6.22) | 28.7 / 35.6 / 39.2 |
| H.264 | 2560x1440 | box | 60 | 53.8 | 9.93 (11.06) | 28.7 / 35.6 / 37.5 |
| H.264 | 2560x1440 | full | 60 | 53.4 | 9.88 (11.06) | 28.9 / 35.8 / 41.2 |

Findings on this GPU:
- **CBR overshoots about 3x** for HEVC with low-latency mode on (6.2 Mbit/s
  asked, 18.5 delivered, at any frame rate); peak-constrained VBR or the
  driver's default mode stays on target. H.264 CBR is on target.
- **Encode time is quantized to the display refresh**: submit -> output is one
  refresh (16.7 ms) in a steady 60 fps stream, and 2-5 refreshes (33-84 ms)
  for an isolated frame (2-5 fps input). The copy and the conversion are done
  on the GPU within about 1.6 ms; flushing the context, a 1 ms timer period,
  low-latency off, quality-vs-speed 0, `MF_LOW_LATENCY` off and
  `CODECAPI_AVEncCommonRealTime` (not supported by this encoder) do not
  change it. The encoder does not
  hold frames for the next input (output arrives without one).
- The encoder ignores the BT.709 colour attributes on the output type (no
  VUI colour description in the stream); the decoder must assume BT.709
  limited range for this host.
- Both streams decode cleanly (ffmpeg): HEVC Main / H.264 High, 4:2:0, no
  B-frames, parameter sets in every keyframe.

## End-to-end target

`e2e_target.exe --work-dir DIR [--windowed WxH] [--set-clipboard TEXT]` (Win32
and GDI) opens a window that paints a 60 Hz frame counter, six colour swatches
and click targets, has an Edit control, and records what reaches it in DIR
(`ready.json`, `lost`, `events.jsonl`, `typed.txt`, `status.json`), the same
files the Linux and macOS targets write. Coordinates are physical client
pixels (the target is per-monitor DPI aware). Run it in the signed-in console
session (`tool/run_interactive.ps1`); it is in the `screen-host-windows-tools`
artifact. The recorder (`tools/e2e_record.cpp`) is portable C++20 and its tests
run in `screen_host_tests` on any platform.
