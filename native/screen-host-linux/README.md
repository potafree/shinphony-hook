# screen-host-linux

The Linux side of the Hook's remote screen (engine C protocol, see
`docs/screen-protocol.md`): the loopback server, ticket watcher, portal grant,
PipeWire capture and the VA-API / OpenH264 encoders, as a static library,
input (libei, else the portal's Notify* methods), the pointer's shapes, the
clipboard and the desktop lock, plus a bench, a stand-alone host and an
end-to-end target window.

Built from public documentation only: the XDG Desktop Portal D-Bus
interfaces (`org.freedesktop.portal.RemoteDesktop`, `.ScreenCast`,
`.Clipboard`, `.Request`, `.Session`), logind's `org.freedesktop.login1`
and `org.freedesktop.ScreenSaver`, the libei and libxkbcommon API
references, libpng's simplified API, GTK 3's reference, the PipeWire and SPA API reference,
the VA-API headers (`va.h`, `va_enc_h264.h`, `va_enc_hevc.h`, `va_vpp.h`,
`va_drmcommon.h`), Cisco's OpenH264 `codec_api.h`, ITU-T H.264 and H.265
(parameter sets, slice headers, VUI) and the Linux man pages.

## Layout

The platform-independent pieces live in `native/screen-host-core`; this
folder adds the Linux parts and links `screen_host_core`.

| Path | What |
| --- | --- |
| `src/server_posix.cpp` | 127.0.0.1, first free port of 47310-47319, pre-auth rules (Hello within the deadline, single-use token), one session on a strand + reader + writer, graceful close after Bye. |
| `src/ticket_watcher_posix.cpp`, `src/posix_fs.cpp` | The ticket folder: inotify plus a 1 s sweep; the folder must be 0700 and the ticket 0600, both owned by this user, no symlinks (`lstat`, `O_NOFOLLOW`), one link; acks written atomically (0600, `rename`). |
| `src/portal_linux.cpp`, `src/portal_token.cpp` | One combined portal session: RemoteDesktop (keyboard and pointer) + ScreenCast (one monitor, cursor as metadata) + Clipboard, `persist_mode` 2. The restore token is kept in `<state>/screen-host/portal-token.json` (0600, atomic). Without a token, or when the portal does not answer within 2.5 s (it would show a dialog), a client gets `permission-missing`: the open Request is closed. Only a local action (`screen_host_run --grant`, `shs_host_request_grant`) may show the dialog. |
| `src/capture_pipewire.cpp` | `pw_thread_loop` on the portal's PipeWire remote: BGRx/BGRA/RGBx/RGBA, DMA-BUF (linear) or memory buffers, `SPA_META_VideoDamage` for changed pictures, `SPA_META_Cursor` for the pointer position. |
| `src/encoder_vaapi.cpp` | The first render node (`/dev/dri/renderD128`..`135`) with an HEVC Main (else H.264 Main/High) encoder and a video processor. The processor crops (`PlanRegion`), scales and converts to NV12, BT.709 limited range; the encoder writes IDR and P pictures only, VBR with the peak at 1.5x the target (`target_percentage` 67), and a refine IDR with `max_qp` 24. |
| `src/bitstream.cpp` | The parameter sets (with engine C's VUI: BT.709, limited range, no reordering) and slice headers handed to the driver as packed headers; reading an SPS back; putting engine C's VUI into an SPS a driver wrote itself. |
| `src/encoder_openh264.cpp`, `src/color.cpp` | The software fallback: OpenH264 screen-content real-time mode, BGRx to I420 (BT.709 limited, crop and box-filter scale), refine at QP <= 24; one slice per thread (up to 4) from 720p. |
| `src/pipeline_linux.cpp` | A session's capture thread: frames -> encoder -> length-prefixed access units (`shs::nal`), regions, refine, keyframes on request; the pointer's position and shapes (none when the cast embeds the cursor); no pictures while the desktop is locked. |
| `src/input_linux.cpp`, `src/eis_linux.cpp` | One ordered input thread. libei through the portal's `ConnectToEIS` first (absolute pointer in the stream's region, buttons, discrete scroll, keys by evdev code); the portal's `Notify*` methods when that fails (`SHS_INPUT=portal` forces them). Everything held is released when a session ends or the backend changes. |
| `src/keymap_linux.cpp`, `src/text_linux.cpp` | Keysyms and text to keys of the active XKB keymap (keycodes 8-255, no modifier or Shift only). Committed text: keymap keys first; other characters as one clipboard paste (Ctrl+V) per run, else keysyms. |
| `src/cursor_linux.cpp` | `SPA_META_Cursor` bitmaps to PNG (libpng), at most 64x64 points at 2x, cached by FNV-1a hash: `CursorImage` once per shape, then `CursorShape`. |
| `src/clipboard_linux.cpp` | The portal's Clipboard: the client's text offered on `SelectionTransfer`, the host's read on `SelectionOwnerChanged`; text this host set (or the last one sent) is not echoed back. |
| `src/desktop_state_linux.cpp` | logind's `LockedHint` (this session, else the user's display session) and the ScreenSaver's `ActiveChanged` drive `DesktopState`; `InputBlocked` when the grant has no keyboard or pointer, or libei loses its devices. |
| `src/host_linux.cpp` | `ScreenHost`: what the Hook App embeds (C++ class and C API), `status.json`. |
| `bench/` | `screen_host_bench`: synthetic pattern or the portal's screen cast -> encoder for N seconds, one JSON line. |
| `tools/` | `screen_host_run`: the host on its own (`--grant` asks for the portal grant). `e2e_target`: a GTK 3 window with a per-frame counter, colour swatches and click targets that records clicks, drags, scrolls, keys, committed text and the clipboard in a folder (`tools/e2e_record.h`). |
| `tests/` | `screen_host_linux_tests`: the core's tests and the Linux parts, against temporary folders and loopback ports 47380-47399, a private `dbus-daemon` for the portal, logind and ScreenSaver fakes, and libeis as the EIS server. The VA-API test skips without a render node; the libei test is not built without libeis. |

## Dependencies

| Library | License | Why |
| --- | --- | --- |
| libpipewire-0.3 | MIT (library) | Screen frames from the portal's screen cast. |
| libva, libva-drm | MIT | Hardware encode and color conversion. |
| libdrm | MIT | DRM format modifiers for DMA-BUF import. |
| OpenH264 | BSD-2-Clause | Software H.264 when no VA-API encoder works. |
| GLib / GIO | LGPL-2.1-or-later (dynamically linked) | D-Bus calls to the XDG portal, logind and the screen saver. |
| libei | MIT | Input through the compositor's EIS server. |
| libxkbcommon | MIT | The keymap: keysyms and characters to keys. |
| libpng | libpng license (permissive) | Cursor images. |

Tests and tools only: libeis (MIT) plays the EIS server; GTK 3
(LGPL-2.1-or-later, dynamically linked) for `e2e_target`, which is built
only when `gtk+-3.0` is found.

No GPL encoder (x264, x265) or FFmpeg library is linked; CI checks the
built binaries with `ldd`. ffmpeg/ffprobe are only used by hand to check
dumped streams.

## In the Hook App

```cpp
shs::ScreenHost::Options o;
o.stateDir = stateDir;        // the Hook state folder (the CLI owns the path)
shs::ScreenHost host(o);
host.Start(savedSwitch);      // the switch is applied before waiting tickets are answered
host.SetEnabled(on);          // the user's switch
host.RequestGrant(parent, &error);  // only from a local user action
```

or the C API (`shs_host_create(stateDir, enabled)`, `shs_host_set_enabled`,
`shs_host_request_grant`, `shs_host_status`, `shs_host_destroy`).

Some drivers (Mesa's radeonsi) write no usable parameter sets or slice
headers unless the application supplies them, so the VA-API encoder sends its
own whenever the driver accepts packed sequence and slice headers
(`VAConfigAttribEncPackedHeaders`). `SHS_VAAPI_DRIVER_HEADERS=1` leaves them
to the driver; engine C's VUI is then put into its SPS. `SHS_PIPEWIRE_DMABUF=0`
asks PipeWire for memory buffers only.

## Build

Needs CMake, Ninja, a C++20 compiler and the development packages, for
example on Debian or Ubuntu:

```sh
sudo apt-get install ninja-build pkg-config libpipewire-0.3-dev libva-dev \
  libdrm-dev libopenh264-dev libglib2.0-dev libei-dev libxkbcommon-dev \
  xkb-data libpng-dev
# tests and the end-to-end target
sudo apt-get install libeis-dev dbus-daemon libgtk-3-dev
cmake -S native/screen-host-linux -B build/linux -GNinja -DCMAKE_BUILD_TYPE=Release
cmake --build build/linux
ctest --test-dir build/linux --output-on-failure
```

## Bench

```sh
build/linux/screen_host_bench --synthetic 1920x1080 --fps 60 --seconds 10 \
  --encoder vaapi --codec hevc --refine-every 1 --dump /tmp/hevc.bin
```

Options: `--synthetic WxH` or `--portal` (needs a saved grant and the
graphical session), `--seconds N`, `--fps N`, `--max WxH`,
`--codec auto|hevc|h264`, `--encoder auto|vaapi|openh264`, `--mbps X`
(default: engine C's size rule), `--animate none|box|full`,
`--refine-every S` (seconds), `--dump FILE` (Annex B), `--out FILE`.
With `--synthetic` the pattern is in memory, so `captureToEncodedMs` includes
the upload into a VA surface.

### Results: AMD Radeon integrated graphics (Renoir), Mesa 26.2, synthetic 1920x1080

10 s each at 60 fps, moving box pattern, a refine every second.

| encoder | codec | fps | Mbit/s (target) | capture->encoded p50 / p95 / max ms | refine ms p50 | CPU |
| --- | --- | --- | --- | --- | --- | --- |
| VA-API | HEVC Main | 60.14 | 4.71 (6.22) | 6.27 / 7.80 / 13.31 | 5.69 | 6.8 % |
| VA-API | H.264 Main | 60.15 | 4.37 (6.22) | 5.64 / 6.25 / 12.93 | 8.46 | 6.5 % |
| OpenH264 | H.264 CB | 54.76 | 5.50 (6.22) | 18.12 / 19.21 / 20.13 | 6.26 | 131 % |

All three streams decode with ffmpeg without errors (`-xerror`) and report
`color_range=tv`, BT.709 primaries, transfer and matrix, and no B-frames.
