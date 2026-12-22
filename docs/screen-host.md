# Remote screen host: CLI contract (v1)

The remote screen host runs inside the Hook App in the user's desktop session.
The phone reaches it over SSH through two commands of the Hook CLI. The CLI owns
the state directory path (`--state-dir`, default `~/.shinphony-agent`; symlinks
in it are resolved before the private-directory checks) and passes it to the
host library; nothing here needs the Shinphony desktop app.

All files live in `<state>/screen-host/`.

## `shinphony-hook screen status --json`

```json
{"v":1,"installed":true,"running":true,"enabled":true,
 "permissions":{"screen":true,"input":false},"desktop":"active","ports":[47310]}
```

- `installed`: the Hook App is present (`screenHostAppPath`, per OS).
- `running`: `status.json` names a process that is alive **and** whose start time
  is within 5 s of `startedAt` (guards against PID reuse).
- `enabled`, `permissions`: the host's last `status.json`, also when it stopped;
  all false when there is none.
- `desktop`: `active|locked|none` from the OS (`screenConsoleDesktop`); a running
  host that reports `locked` wins over `active`.
- `ports`: `[port]` while the running host is listening, else `[]`.

## `shinphony-hook screen arm --json`

Reads exactly one object from **stdin** (never argv):
`{"v":1,"token":"<64 lowercase hex>","nonce":"<16 lowercase hex>"}`.
Prints `{"ok":true}` or `{"ok":false,"reason":"…"}`:

| reason | when |
|---|---|
| `bad-request` | input not exactly the object above, or the nonce already has a ticket |
| `not-installed` | no Hook App |
| `host-off` | the host's last status says switched off, the launch failed, or the host answered `host-off` / something unknown |
| `no-desktop` | nobody signed in at the console |
| `locked` | the console or the running host reports a locked desktop |
| `permission-missing` | a running host lacks the screen grant, or the host answered so |
| `timeout` | no ack within 5 s |
| `state-dir` | the state directory (after resolving symlinks in its path) is not private to this user |

Checks run in this order and none of them starts the app. Otherwise the CLI
writes the ticket, starts or wakes the app (`launchScreenHost`), and waits.

## One-tap setup commands

All print one JSON object.

- `shinphony-hook app ensure [--enable] --json`: install the signed `app/<platform>`
  target when missing, update it when older or not installed by this CLI, leave it
  alone when current. `action` is `installed`, `updated` or `unchanged`; the object
  also has `version`, `sequence`, `path`, `enabled` (the switch) and `screen` (a
  `screen status` snapshot). With `--enable` the switch file is written first, so
  the app listens as soon as it starts; an app that runs is restarted when the
  switch changed (not during a remote screen session). A replacement during a
  session is refused (`screen_session_active`).
- `screen enable --json` / `screen disable --json`: write
  `<state>/screen-host/switch.json` (`{"v":1,"enabled":true|false}`, owner-only,
  atomic), start (enable) or quit (disable) the app, and print the fresh
  `screen status`. Without the app installed only the switch is written.
- `screen prompt-permissions --json`: the one command that opens the app in front
  of the user, on its Remote screen tab (`--show-permissions`, no `--background`; a
  running app is told through an owner-only `screen-host/show-permissions` file).
  Refused with `{"ok":false,"reason":"no-desktop"|"locked"|"not-installed"}`.
  macOS: the app registers in the Screen Recording list, opens that pane, and
  restarts itself once when the user turns the switch on. Linux: the app asks the
  desktop portal. Windows needs no grant: `{"ok":true,"prompted":false}`.
  `screen arm` never prompts.

## Ticket and ack

- `tickets/` is `0700` (Windows: owner-only ACL, owner = the signed-in user).
- Ticket `tickets/<nonce>.json` is written as `.<nonce>.tmp` (`0600`, owner-only)
  and renamed. Body: `{"v":1,"token":"…","nonce":"…"}`; the nonce equals the file name.
- UDP media ([screen-protocol.md](screen-protocol.md#udp-media-v1)): when the
  host's `status.json` has `"udp":1`, the ticket also carries `"bindIp"`, the
  server address of `SSH_CONNECTION` (the address sshd took this session on, in
  canonical form). It is left out when `SSH_CONNECTION` is missing or its address
  is not an IPv4/IPv6 literal, is unspecified, multicast, has a zone, or is
  loopback: a session that reached sshd over loopback came through a tunnel (frp,
  cloudflared, autossh -R) that UDP cannot follow. `SHS_ALLOW_LOOPBACK_UDP=1`
  keeps loopback, for local tests only. `screen-host/config.json` may set
  `{"udpPorts":[min,max]}` (1024-65535, at most 100 ports) for a firewall rule;
  the ticket then has `"udpPortMin"` and `"udpPortMax"`, else the host takes an
  ephemeral port. An older host refuses unknown ticket keys, so without `"udp":1`
  the ticket stays the three keys above.
- The host ignores dotfiles and names that are not `<16 hex>.json`, refuses
  symlinks, other owners and group/world bits (Windows: an ACL granting anyone
  but the owner, SYSTEM and Administrators), deletes the ticket, then arms the
  token: single use, 60 s, a nonce seen before is refused.
- Ack `tickets/<nonce>.ack`, written atomically by the host:
  `{"v":1,"ok":true}` or `{"v":1,"ok":false,"reason":"host-off|permission-missing|locked"}`.
  The CLI deletes it after reading; on timeout it deletes its ticket.
- The host sweeps tickets and acks older than 60 s.

## `status.json` (written by the host)

Rewritten atomically on every change:

```json
{"v":1,"pid":1234,"startedAt":1764720000000,"enabled":true,"listening":true,
 "port":47310,"permissions":{"screen":true,"input":true},"desktop":"active",
 "session":false}
```

`"udp":1` (all three hosts) says the host takes a ticket's `bindIp` and offers
UDP media; a host without it gets tickets without UDP keys.

`startedAt` is the host process start in unix milliseconds. `session` is true
while an authenticated client session is open (rewritten when one starts and when
it ends); the Hook App does not update itself while it is true. Another `v` is ignored.

## Per-OS pieces (Go)

`screenHostAppPath() (string, bool)`, `launchScreenHost(stateDir string) error`,
`screenConsoleDesktop() string` in `screen_launch_<os>.go`; the process start
time in `screen_proc_<os>.go`. Targets other than macOS, Windows and Linux report
not installed.

Every launcher starts the app with `--background --state-dir <the CLI's state dir>`;
the app (for `cli.json` and its CLI calls) and its host take the state dir from
`--state-dir`, else `SHINPHONY_HOOK_STATE_DIR`, else `~/.shinphony-agent`.

### macOS

- App: the bundle with id `net.potafree.shinphony.hook`, first found in
  `/Applications`, then `~/Applications` (a real bundle directory; links are not followed).
- Launch: `open -g -a <that path> --args --background --state-dir <the CLI's state dir>`.
  Opening by path never wakes a development build with the same bundle id.
- The host takes its state dir from `--state-dir` in its arguments, else
  `SHINPHONY_HOOK_STATE_DIR`, else `~/.shinphony-agent`. An app that already runs
  keeps the state dir it started with and ignores new arguments; if that differs
  from the CLI's, no ack arrives and `screen arm` answers `timeout`. Installed
  Hooks always use the default, so app and CLI agree.
- Desktop: from the console users (`ioreg`): `active` for this user's session on
  the console, `locked` when its screen is locked, else `none`.
- The user's switch: `<state>/screen-host/switch.json` (`{"v":1,"enabled":true}`,
  owner-only), so app instances on different state dirs keep their own. Older
  builds kept it app-wide; that value moves into the default state dir once.

### Windows

- App: `shinphony_hook_app.exe`, first found of `<Hook folder>\hook-app\` and
  `%LOCALAPPDATA%\Programs\Shinphony Hook\` (a regular file; links are not followed).
- Launch: a process started from an SSH session has no desktop, so the CLI registers
  the scheduled task `Shinphony Hook App` (this user, interactive token of the signed-in
  session, limited rights, no trigger, no time limit, one instance; arguments
  `--background --state-dir "<the CLI's state folder>"`) and runs it. When the
  app already runs, nothing is started: the running host watches the tickets folder. The
  app keeps itself to one instance per session.
- Desktop: the console session from WTS (`WTSGetActiveConsoleSessionId`,
  `WTSSessionInfoEx`): `none` when nobody or another user is signed in there or the
  session is disconnected, `locked` when its lock state says so, else `active`.

### Linux

- App: `shinphony_hook_app` (the Flutter runner at the root of the relocatable
  bundle), first found of `<Hook folder>/hook-app/` and
  `~/.local/lib/shinphony-hook-app/` (a regular file, `lstat`; links are not
  followed). With `SHINPHONY_HOOK_APP_DIR` (tests, CI) only
  `<that dir>/shinphony-hook-app/` counts.
- Desktop: logind (`loginctl show-user <uid> -p Display -p Sessions`, then
  `loginctl show-session <id>` for each): `active` when one of this user's
  sessions is a local (`Remote=no`) `wayland` or `x11` session of class `user`
  that is `Active=yes` and `State=active`; `locked` when that session's
  `LockedHint` is `yes` (KDE Plasma and GNOME set it while their lock screen is
  up); otherwise `none` (only SSH sessions, a greeter, another user in front, a
  container without logind). Without `loginctl` the session files in
  `/run/systemd/sessions/` are read instead; they carry no lock state, so a
  running host's own `locked` is what `screen status` reports then.
- Launch: a process started from the SSH session that runs the CLI has no
  Wayland or X11 display. The CLI starts the app in the user's `systemd --user`
  manager instead, which holds the graphical session's environment
  (`WAYLAND_DISPLAY`, `DISPLAY`: Plasma and GNOME import them when the session
  starts). `systemctl` and `systemd-run` get `XDG_RUNTIME_DIR=/run/user/<uid>`
  and `DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/<uid>/bus`, so this works
  from an SSH login whatever its environment says.
  - When `status.json` names a running host (the PID's start time from
    `/proc/<pid>/stat` within 5 s of `startedAt`), nothing is started: it
    watches the tickets folder itself.
  - When `app install` wrote the user unit for this app and this state dir:
    `systemctl --user start app-net.potafree.shinphony.hook.service`.
  - Otherwise (no unit, a unit for another state dir, the unit failed to start,
    or `SHINPHONY_HOOK_APP_DIR` set): a transient service,
    `systemd-run --user --unit=app-net.potafree.shinphony.hook@<8 hex of the
    state dir's SHA-256>.service --collect --property=PartOf=graphical-session.target
    -- <app> --background --state-dir <the CLI's state dir>`.
  - Unit names follow systemd's naming for desktop applications,
    `app-<application id>[@<instance>].service`: xdg-desktop-portal reads the
    application id of a host (not sandboxed) app from it, so the portal's grant
    and restore token belong to `net.potafree.shinphony.hook`.

### Linux: `app install` / `app update`

- Target: `app/linux-amd64` (and `app/linux-arm64` once it is published; the
  CLI asks for `app/linux-<GOARCH>`). The zip is the Flutter release bundle
  (`flutter build linux --release`, packed by `app/tool/package_linux.sh`): one
  top folder `shinphony-hook-app/` (or the bundle at the zip's root) holding
  `shinphony_hook_app`, `lib/libflutter_linux_gtk.so`, `lib/libapp.so` and
  `data/` (`icudtl.dat`, `flutter_assets/` with `version.json`). It is unsigned
  and pinned by hash in the signed release, like Windows.
- Checks after TUF's hash and length: `shinphony_hook_app` and the Flutter
  library are regular files holding ELF64 little-endian images for this CPU
  (`e_machine` 62 for amd64, 183 for arm64), the target's `bundleId` is
  `net.potafree.shinphony.hook`, and `data/flutter_assets/version.json`
  (`version` + `build_number`) is the version the release names.
- Location: the app found as above is replaced where it is; a fresh install
  goes to `~/.local/lib/shinphony-hook-app/`. Like the other platforms the zip
  is unpacked into `.shinphony-hook-app.new` next to it, the running app is
  stopped, the folders are swapped (the previous one kept as
  `.shinphony-hook-app.old`), the new app is started and must write
  `status.json` from a new process within 30 s, or the previous app is put back
  and started.
- Stop: `SIGTERM` to the PID in `status.json`, only when that process's start
  time (`/proc/<pid>/stat`) is within 5 s of `startedAt` (never a process that
  reused the PID); after 10 s `SIGKILL`.
- Desktop integration, written on every start by `app install` / `update`
  (never with `SHINPHONY_HOOK_APP_DIR`), owner-only, atomically:
  - `$XDG_DATA_HOME/applications/net.potafree.shinphony.hook.desktop`
    (default `~/.local/share`): `Exec=<app>`, `Icon=<app
    folder>/data/flutter_assets/assets/icon/app_icon_256.png`,
    `StartupWMClass=net.potafree.shinphony.hook`. The file name is the
    application id, which is also the app's GTK application id and Wayland
    app id, so Plasma and GNOME (and their portal dialogs) show the app by
    name and icon.
  - `$XDG_CONFIG_HOME/systemd/user/app-net.potafree.shinphony.hook.service`
    (default `~/.config`): `PartOf=graphical-session.target`,
    `After=graphical-session.target`, `Type=exec`,
    `ExecStart="<app>" --background --state-dir "<state dir>"`, and
    `WantedBy=graphical-session.target`. It is not enabled; `systemctl --user
    enable app-net.potafree.shinphony.hook.service` starts the app with the
    desktop session. `systemctl --user daemon-reload` runs when it changed.
  - Paths holding `"`, `` ` ``, `$`, `\`, `%` or control characters are not
    written into either file; the app is then started as a transient service.

### Linux: the desktop portal grant (KDE Plasma, GNOME)

The host (`native/screen-host-linux`) uses one combined XDG desktop portal
session, RemoteDesktop (keyboard and pointer) with ScreenCast (one monitor),
so one approval covers the screen and input. Wayland only; an X11 session
gets the setup guidance.

1. The user opens Shinphony Hook on the Linux desktop, **Remote screen**. The
   grants show as one row, **Desktop Portal (Screen & Input)**, with the
   session type (`XDG_SESSION_TYPE`).
2. **Allow** (`requestScreenRecording`; `requestAccessibility` is the same
   call) opens the portal's dialog, placed over the app's window (`wayland:`
   handle through xdg-foreign, or `x11:` window id). On KDE Plasma
   (`xdg-desktop-portal-kde`) it asks for remote control and which screen to
   share; on GNOME (`xdg-desktop-portal-gnome`) the screen-sharing and
   remote-desktop dialog. The call answers when the user chooses; a cancelled
   dialog is shown in the app.
3. The portal returns a restore token (`persist_mode` 2, kept until revoked),
   saved in `<state>/screen-host/portal-token.json` (`0600`). `status.json`
   then has `permissions.screen` and `permissions.input` true.
4. A phone's connection afterwards restores the session from that token
   without a dialog. A phone never opens one: without a token, or when the
   portal would ask again, `screen arm` answers `permission-missing` and the
   app tells the user to press Allow on the desktop.
5. Removing `portal-token.json` (or revoking the grant in the desktop's
   settings, where it offers that) withdraws it; the next connection then
   answers `permission-missing`.

## `cli.json`: where the current CLI is

`<state>/cli.json` = `{"v":1,"path":"<absolute path of the current binary>"}`,
`0600`, rewritten atomically by `install-service`, `apply-update` /
`ensure-service`, and at service start (only when the service runs the managed
copy in that state directory). The Hook App reads it to find the CLI;
`SHINPHONY_HOOK_CLI` overrides it.
