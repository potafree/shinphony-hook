# Shinphony screen host protocol (v1)

The screen host runs inside the Hook App in the user's desktop session. On macOS it captures the login session's
main display (ScreenCaptureKit), encodes it with VideoToolbox (HEVC, low-latency rate control when available, H.264
fallback) and injects input (CGEvent). The phone decodes in hardware into its own view. The protocol is Shinphony's
own; no third-party protocol is involved. The macOS host lives in `native/screen-host-mac`; the CLI side of the
handoff is described in [screen-host.md](screen-host.md).

## Trust and transport

- The host listens on **127.0.0.1 only**, on the first free port of **47310-47319** (loopback interface, no address
  reuse, so a port another program holds is skipped). It never binds another interface. It listens while the user
  has the screen host switched on in the Hook App.
- The client reaches it only through the saved server's SSH connection, as a local port forward to `127.0.0.1:<port>`.
- **Token handoff (ticket):** the **client** makes the token (32 random bytes, 64 lowercase hex) and a nonce (8 bytes,
  16 lowercase hex) and runs `shinphony-hook screen arm --json` over SSH with
  `{"v":1,"token":"<64 hex>","nonce":"<16 hex>"}` on **stdin** (never in argv). The CLI writes the ticket
  `<state>/screen-host/tickets/<nonce>.json` (owner-only), starts or wakes the Hook App in the user's desktop session
  and waits up to 5 s for the host's `<nonce>.ack`. The host accepts a ticket only when the screen host is switched
  on, Screen Recording is already allowed (preflight, no prompt) and the desktop is not locked; it deletes the ticket,
  starts the listener if needed and **arms** that token: single use, valid 60 s while nobody connects. A nonce the
  host has seen is refused (replay) and gets no ack. File layout, checks and answers: [screen-host.md](screen-host.md).
- **Finding the port:** the client tries 47310-47319 in order through the SSH forward and sends `Hello` with its
  token (`screen status --json` lists the listening port when the host runs). A refused port, a port that does not
  answer within 1.5 s, or one that answers anything but `Accepted` or `Welcome` (e.g. `Bye(auth)`: another user's
  host, or not armed yet) is closed and the next is tried; the whole range is retried every 0.5 s for up to 15 s. The
  `Welcome` and anything after it are handed to the session, which then does not send `Hello` again.
- **Security notes:** the token never appears in a command line; the ticket directory and file are owner-only, so
  only the same user (who could already do anything SSH can) can hand one over. The nonce and the 60 s expiry stop a
  replayed ticket; a token works once. One session at a time and the pre-auth limits still apply.
- The first message must be a `Hello` with the right token within 5 s, else the host sends `Bye(auth)` and closes.
  Token comparison is constant-time. One session at a time: a second authenticated client gets `Bye(busy)`.
- Before its Hello is accepted a connection may send messages of at most 4 KiB (a larger length gets
  `Bye(protocol error)` at once); at most 4 connections may wait for their Hello at the same time, more get `Bye(busy)`.

## Framing

Every message: `u8 type`, `u32 length` (big-endian, payload bytes, at most 16 MiB), `payload`. Integers are big-endian.
Unknown types are skipped by length (forward compatible); a length above the limit closes the connection.

## Messages

Client → host

| type | name | payload |
| --- | --- | --- |
| 0x01 | Hello | `u16 version` (1), `u16 tokenLength`, token (UTF-8 hex), `u16 maxWidth`, `u16 maxHeight` (0 = native) |
| 0x10 | Pointer | `u16 x`, `u16 y` (video pixels), `u8 buttons` (bit 0 left, 1 middle, 2 right, as RFB) |
| 0x11 | Scroll | `u16 x`, `u16 y`, `i16 dx`, `i16 dy` (wheel steps; positive dy = content moves up) |
| 0x12 | Key | `u32 keysym` (X11), `u8 down` |
| 0x13 | Clipboard | UTF-8 text |
| 0x14 | Text | UTF-8 committed text. The host types it as Unicode key events (at most 20 UTF-16 units per event, a character is never split), so the host's input source does not change it; a line break is a Return key. The Windows host types one character at a time, 8 ms apart. A character the foreground window's keyboard layout types with at most Shift goes as that real key (Shift pressed and released around it; a Shift the client holds is released around a key without Shift and pressed again), because an app that reads input late (Windows 11 Notepad) reads every unread VK_PACKET as the newest one (" tierb ok" arrived as " bbbbb kk"). The rest (emoji, other scripts, dead keys, an IME open in its native mode, Ctrl/Alt/Windows held, and with Caps Lock on anything but A-Z) goes as Unicode, each down and each up in its own SendInput; Pointer, Scroll and Key that follow wait behind the text, in order; at most 4096 characters wait, the rest is dropped, and Pause, a desktop that is not active, or the end of the session drops what still waits. The Linux host types characters of the active XKB keymap (no modifier or Shift) as keys; a run of other characters goes as one clipboard paste (Ctrl+V, the clipboard restored afterwards) when the portal shares the clipboard, else as keysyms |
| 0x20 | KeyframeRequest | empty (after a decode error or on resume) |
| 0x21 | Ping | `u64` client clock µs, echoed in Pong |
| 0x22 | Settings | `u8 preset` (0 Auto, 1 Best, 2 Data saver; informational), `u32` max bit/s (0 host default), `u8` max fps (0 = 30), `u16 maxWidth`, `u16 maxHeight` (0 = no limit; a new size restarts capture and sends a new Welcome) |
| 0x23 | Pause | empty: the host stops capture; nothing is sent until Resume (the client stops pinging too) |
| 0x24 | Resume | empty: capture restarts, the first frame is a keyframe |
| 0x25 | RegionRequest | `u16 x`, `u16 y`, `u16 width`, `u16 height` in full-picture pixels; width 0 = the whole picture. Sent 400 ms after a zoom/pan settles when zoomed past 1.5x (visible part + 15 % margin, kept while it still covers the view and the view is at least 40 % of it) |
| 0x26 | NetworkReport | `u16` RTT ms measured with Ping/Pong (every second while connected); the host keeps a send backlog of 2 x RTT (50-250 ms) |
| 0x27 | CaretWatch | `u8 on`: the phone's keyboard is up (1) or down (0) |
| 0x28 | UdpActivate | 22 B: `u64 session_id`, `u16 generation`, `u64 probe_nonce`, `u32 path_token` (echo of a PROBE_ACK; see UDP media) |
| 0x29 | UdpDeactivate | 13 B: `u64 session_id`, `u32 last_decoded_frame_seq`, `u8 reason` (1 timeout, 2 loss, 3 path change, 4 user chose SSH) |
| 0x2A | TcpMediaFeedback | 20 B: `u32 last_decoded_frame_seq`, `u64 acked_video_bytes`, `u32 received_kbps`, `i32 owd_gradient_us` |

Host → client

| type | name | payload |
| --- | --- | --- |
| 0x80 | Welcome | `u16 version`, `u16 width`, `u16 height` (video size), `u8 codec` (1 HEVC, 2 H.264) |
| 0x81 | Pong | the Ping's `u64` |
| 0x82 | VideoFormat | `u8 codec`, `u8 count`, then `count` × (`u16 length`, parameter set NAL without start code): HEVC VPS, SPS, PPS; H.264 SPS, PPS. Sent before the first frame and whenever the format changes |
| 0x83 | VideoFrame | `u64` host capture time µs (host clock, for host-side stats only), `u8 flags` (bit 0 keyframe, bit 1 HAS_FRAME_SEQ), with HAS_FRAME_SEQ a `u32 frame_seq`, then the sample's NAL units, each prefixed with a `u32` length (AVCC/HVCC layout). HAS_FRAME_SEQ is set only after the client sent 0x28, 0x29 or 0x2A |
| 0x84 | Clipboard | UTF-8 text |
| 0x85 | Stats | `u32` target bit/s, `u16 width`, `u16 height`, `u8` refine QP cap (0 none), `u32` frames, `u32` refines, `u64` video bytes. After Welcome, then at most once a second and only when a field changed (nothing while idle) |
| 0x86 | Accepted | empty. Sent at once after a `Hello` is accepted, before capture starts (capture can take over a second to start); the port scan takes it as "ours". `Welcome` follows |
| 0x87 | Cursor | `u16 x`, `u16 y` (video pixels), `u8 visible` (0 when the pointer is off the captured display). Sent only when it changed; polled at 60 Hz while a session runs and is not paused |
| 0x88 | CursorImage | `u32 id` (FNV-1a of the PNG), `u16 hotX`, `u16 hotY`, `u16 width`, `u16 height` (video pixels), PNG (2x, at most 64x64 pt). Sent the first time a shape appears |
| 0x89 | CursorShape | `u32 id` of a shape already sent in this session; the client reuses its cached image |
| 0x8A | Timing | `u32` capture→encoded µs, `u32` encoded→sent µs (averages since the last Timing), `u16` RTT ms in use, `u8` low-latency rate control on, `u32` frames sent (total), `u32` changed pictures captured (total). Sent with the stats tick when frames went out, else every 2 s as a heartbeat; never while paused. Lets the client tell a still screen from a slow link |
| 0x8B | Region | `u16 x`, `u16 y`, `u16 width`, `u16 height`: the frames that follow show this part (width 0 = whole picture again). The host captures it at the display's native density (device pixels, capped by the client's max size and 3840), with a new encoder and no new Welcome, so input and cursor stay in full-picture pixels. A capture restart (pause/resume, new size) drops the region and sends Region 0. The client applies it with the next decoded frame and keeps the last whole picture as a backdrop behind it |
| 0x8D | Caret | `u16 x`, `u16 y`, `u16 width`, `u16 height` (full-picture pixels), `u8 source` (1 Accessibility, 2 the last click). Polled at 10 Hz only while the phone's keyboard is up (CaretWatch) and the session is not paused; sent when it changed |
| 0x8C | InputBlocked | `u8 blocked`: 1 when the host's injected input is dropped by the system because a window running with higher rights (an administrator's) has the focus; 0 when input reaches the desktop again. Sent on change: 0 only after a 1, never repeated, not while the desktop is not active (DesktopState covers that). The client can say "An administrator window is in front; input is blocked". Windows host: the foreground window's process runs at a higher integrity level than the host, or its token cannot be read; checked every 500 ms. macOS host: Secure Input is on (a password field, or a terminal with Secure Keyboard Entry), which swallows injected keys; checked every 500 ms. Linux host: the portal grant has no keyboard or pointer, or the compositor's EIS server revokes the input devices |
| 0x8E | DesktopState | `u8 state`: 0 active, 1 locked (lock or sign-in screen), 2 secure (a UAC prompt or another secure desktop). Sent on every change: a state is never repeated, and active is sent only after a state that was not. When the desktop is not active at Hello, DesktopState follows Accepted at once and Welcome comes only once the desktop is active (nothing is captured before). While not active the host sends no video frames and drops Pointer, Scroll, Key, Text, Clipboard, KeyframeRequest, RegionRequest and CaretWatch (nothing is injected into a secure desktop); Timing heartbeats continue. Back to active: DesktopState 0, then a keyframe (or Welcome when nothing was captured yet). Linux host: logind's `LockedHint` or the ScreenSaver's `ActiveChanged` (locked only, never secure). Clients that do not know it skip it |
| 0x8F | Bye | `u8 reason` (1 auth, 2 busy, 3 host stopped, 4 protocol error, 5 permission missing), UTF-8 detail; then close |
| 0x90 | UdpOffer | 47 B: `u16 udp_version` (1), `u16 udp_port`, `u64 session_id`, `u8[32] master_secret`, `u16 max_udp_payload` (1200), `u8 flags` (bit 0: frames carry frame_seq). After Welcome and after Resume, only when the host bound a media socket |
| 0x91 | UdpDeactivate | 13 B, as 0x29: the host went back to SSH (reason 1: no MEDIA_FEEDBACK for 600 ms) |

## Host behaviour

- Capture: the main display of the host's login session at its pixel size (capped by Hello's max size, aspect kept),
  BGRA, at most 60 fps, frames only when the screen changes (idle frames are dropped). The cursor is not in the video:
  it travels as Cursor / CursorImage / CursorShape, so moving the pointer costs a few bytes instead of a frame, and
  the phone draws it.
- A captured picture identical to the last one is skipped (compared per row).
- Refine: once the picture has been still for 300 ms the host encodes the newest picture once more as a keyframe with
  QP capped at 24 and the rate limit lifted for that frame (static text gets sharp); nothing more until it changes.
  Refine limits: at most one every 2 s, none in Data saver, and none while the rows changed since the last refine
  are under 2 % of the picture (small changes add up).
- Encode: real time, no frame reordering, keyframe every 4 s or on request, average bitrate from the size (about
  0.1 bit/pixel/frame at 30 fps, capped at 20 Mbit/s); low-latency rate control is requested and the encoder falls
  back to the normal mode when the system refuses it.
- Colour: the video is 4:2:0, BT.709, limited (video) range. A stream may carry no colour description in its VUI
  (the Windows host's Media Foundation encoders leave it out); the client then assumes BT.709 limited range.
- Windows host: DXGI Desktop Duplication, a D3D11 video processor for BGRA to NV12, scaling and the region's
  crop (region edges rounded outward to even full-picture pixels, as Region reports), and a Media
  Foundation hardware encoder with peak-constrained VBR (peak 1.5x the average): with low-latency mode on, some
  hardware encoders overshoot CBR about 3x. See `native/screen-host-windows/README.md` for measured numbers.
- Rate: at most the client's max fps; no new frame while more than the send backlog (2 x RTT, 50-250 ms) of video
  is still queued, and a bitrate that backs off while the link is behind and climbs back while it keeps up.
- Input: mouse moves, button down/up (left/right/other), scroll wheel (line units), keys (keysym → virtual key code
  for named keys and US layout letters/digits; other characters as Unicode string events). On macOS this needs
  post-event access (Privacy › Accessibility); without it input is dropped and the host reports it in its status.
- Capture starts off the session queue with a 10 s limit. An updated app binary can make macOS show a
  screen-recording confirmation on the console that blocks capture until someone answers it. After 10 s the host
  sends `Bye(permission missing, "screen capture did not start")` and frees the session.
- Blocked input: Windows drops input that a normal process injects into a window of an elevated process (UIPI).
  The host cannot lift that; it tells the client with InputBlocked while such a window has the focus.
- Locked desktop: when the host's desktop goes to the lock screen or another secure desktop, the host sends
  DesktopState (1 or 2), stops video, drops input and the requests listed with DesktopState, and writes
  `desktop: locked` to its status; a new `screen arm` is refused with `locked`. A session that starts while the
  desktop is not active gets Accepted, then DesktopState, and its Welcome once the desktop is active. Back on the
  user's desktop the host sends DesktopState 0 and a keyframe. A desktop still not active after 10 minutes ends the
  session with `Bye(host stopped, "locked")`.
- Permissions are only checked or requested on the host machine by the user's action in the Hook App; the host never
  opens system dialogs on a client's request.
- The Hook App remembers the user's switch and starts the host again at launch only when it was left on and Screen
  Recording is already allowed (preflight only, no prompt).

## UDP media v1

An optional fast path for video next to the SSH stream. Input, control, Region, VideoFormat and the fallback video
stay on SSH; a client that skips 0x90 keeps everything on SSH as before. The datagram format (20-byte header as
associated data, ChaCha20-Poly1305, FEC shards, MEDIA_FEEDBACK, HEARTBEAT) and the keys are in
`native/screen-host-core/README.md` and `include/screen_host/udp_*.h`; the golden vectors are in
`native/screen-host-core/test_vectors/udp_media_v1.json`.

- Binding: the host opens a socket only for a ticket with `bindIp` ([screen-host.md](screen-host.md#ticket-and-ack)),
  on that address only (never the wildcard), on the ticket's port range or an ephemeral port. Non-blocking, no
  fragmentation (IP_DONTFRAG / IPV6_DONTFRAG / IP_PMTUDISC_DO where the system has it), DSCP 0. No `bindIp`, or no
  free port: no UdpOffer.
- Offer: fresh random keys and session id per offer, sent over SSH after Welcome and again after Resume. Pause and
  the end of the session close the socket and zero the keys.
- Path validation: the client sends PROBE_REQ datagrams; the host answers each valid one with exactly one PROBE_ACK
  of the same size to the address it came from (no amplification) and sends no video until UdpActivate echoes the
  newest probe's nonce and path token over SSH. Video then goes to that probe's address only.
- One `frame_seq` for both paths, from 1. When the newest SSH frame went out without HAS_FRAME_SEQ at activation, the
  first UDP frame is a keyframe (the client cannot place it otherwise).
- Epochs: `format_epoch` is the number of VideoFormat messages sent (the first is 1), `region_epoch` the number of
  Region messages sent (0 before any). A UDP keyframe carries Region and VideoFormat inline when either epoch moved
  since activation or since the last inline copy; both still go over SSH.
- Rate: while UDP is active the encoder follows the core's delay-gradient target (5 % hysteresis, capped by Settings'
  max bit/s) and the refine boost is off while UDP loss is 1 % or more.
- Fallback: no MEDIA_FEEDBACK for 600 ms, or UdpDeactivate from the client, sends video over SSH again within the
  same session (no disconnect); the host sends 0x91 when it decided. When frames went missing (`frame_seq` past the
  client's `last_decoded_frame_seq`) the next SSH frame is a keyframe. The socket and keys stay until Pause or the
  end, so the client may probe again.

## Client behaviour

- Arms a token over SSH (`screen arm`), forwards, sends Hello, waits for Welcome, VideoFormat, frames.
- Decodes in hardware where available.
- On a decode error it drops frames until the next keyframe and sends KeyframeRequest.

## Caret

- The phone keeps the host's text caret above its keyboard: zoom to at least 1.5x when the text would be under 9 pt,
  pan as far as the edges allow, then lift the picture; the view comes back when the keyboard goes down.
- The host reports the focused element's caret through Accessibility when it can read it, else the last click point.

## Text input

- The phone's text field owns IME composition. Marked text stays on the phone; only committed text goes to the host,
  as one Text message. Backspace and every other key during composition stay with the IME.
- With a sticky modifier on the phone's key row, a typed character becomes a key chord instead (⌘ then C).
- Hardware keyboards: ⌘/⌃ + a character key goes as a chord of the key's lower-case character (layout-independent);
  keys without a character (arrows, Esc, Tab, Return, Delete, Page Up/Down, Home/End, F1-F12) go as keys with their
  modifiers; holding a key repeats it. Plain and ⇧/⌥ characters go as text so IMEs and accents work.
