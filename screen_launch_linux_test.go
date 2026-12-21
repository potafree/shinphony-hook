//go:build linux

package main

import (
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// stubLinuxLaunch replaces the commands and the user's folders. loginctl
// answers from sessions (id -> "Key=value" lines) and user (show-user).
type linuxLaunchStub struct {
	calls    [][]string
	user     string            // show-user output; "" = loginctl fails
	sessions map[string]string // show-session output per id
	fail     map[string]bool   // first word of the call -> error
}

func stubLinuxLaunch(t *testing.T, candidates []string) *linuxLaunchStub {
	t.Helper()
	oldCandidates, oldRun, oldDir, oldUID := screenAppCandidates, screenLaunchRun, screenSessionsDir, screenUID
	t.Cleanup(func() {
		screenAppCandidates, screenLaunchRun, screenSessionsDir, screenUID = oldCandidates, oldRun, oldDir, oldUID
	})
	s := &linuxLaunchStub{sessions: map[string]string{}, fail: map[string]bool{}}
	screenAppCandidates = func() []string { return candidates }
	screenSessionsDir = filepath.Join(t.TempDir(), "sessions")
	screenUID = func() int { return 1000 }
	screenLaunchRun = func(name string, args ...string) ([]byte, error) {
		call := append([]string{filepath.Base(name)}, args...)
		s.calls = append(s.calls, call)
		if s.fail[call[0]] {
			return []byte("failed"), errors.New("exit status 1")
		}
		if call[0] == "loginctl" && len(args) >= 2 {
			switch args[0] {
			case "show-user":
				if s.user == "" {
					return nil, errors.New("no such user")
				}
				return []byte(s.user), nil
			case "show-session":
				if out, ok := s.sessions[args[1]]; ok {
					return []byte(out), nil
				}
				return nil, errors.New("no such session")
			}
		}
		return nil, nil
	}
	return s
}

func writeExe(t *testing.T, path string) {
	t.Helper()
	if err := os.MkdirAll(filepath.Dir(path), 0o700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, []byte("\x7fELF"), 0o700); err != nil {
		t.Fatal(err)
	}
}

func TestScreenAppCandidatesLinux(t *testing.T) {
	home := t.TempDir()
	t.Setenv("HOME", home)
	t.Setenv("SHINPHONY_HOOK_APP_DIR", "")
	got := defaultScreenAppCandidates("/opt/hook/shinphony-hook")
	want := []string{
		"/opt/hook/hook-app/shinphony_hook_app",
		filepath.Join(home, ".local", "lib", "shinphony-hook-app", "shinphony_hook_app"),
	}
	if strings.Join(got, "|") != strings.Join(want, "|") {
		t.Fatalf("got %q, want %q", got, want)
	}
	over := privateTemp(t)
	t.Setenv("SHINPHONY_HOOK_APP_DIR", over)
	got = defaultScreenAppCandidates("/opt/hook/shinphony-hook")
	if len(got) != 1 || got[0] != filepath.Join(over, "shinphony-hook-app", "shinphony_hook_app") {
		t.Fatalf("override: only the app in that directory counts, got %q", got)
	}
	t.Setenv("SHINPHONY_HOOK_APP_DIR", "relative/dir")
	if got = defaultScreenAppCandidates("/opt/hook/shinphony-hook"); len(got) != 0 {
		t.Fatalf("an unusable override is no app at all, got %q", got)
	}
}

func TestScreenHostAppPathLinuxTakesTheFirstRegularFile(t *testing.T) {
	dir := t.TempDir()
	missing := filepath.Join(dir, "missing", screenHostAppExe)
	asDir := filepath.Join(dir, "asdir", screenHostAppExe)
	os.MkdirAll(asDir, 0o700)
	real := filepath.Join(dir, "real", screenHostAppExe)
	writeExe(t, real)
	link := filepath.Join(dir, "link", screenHostAppExe)
	os.MkdirAll(filepath.Dir(link), 0o700)
	if err := os.Symlink(real, link); err != nil {
		t.Fatal(err)
	}
	later := filepath.Join(dir, "later", screenHostAppExe)
	writeExe(t, later)

	stubLinuxLaunch(t, []string{missing, asDir, link, real, later})
	if got, ok := screenHostAppPath(); !ok || got != real {
		t.Fatalf("got %q %v, want %q (links are not followed)", got, ok, real)
	}
	stubLinuxLaunch(t, []string{missing, asDir, link})
	if got, ok := screenHostAppPath(); ok {
		t.Fatalf("found %q without an app", got)
	}
}

const (
	sshSession     = "Type=tty\nClass=user\nActive=yes\nState=active\nRemote=yes\nLockedHint=no\n"
	waylandSession = "Type=wayland\nClass=user\nActive=yes\nState=active\nRemote=no\nLockedHint=no\n"
)

func TestScreenConsoleDesktopLinux(t *testing.T) {
	locked := strings.Replace(waylandSession, "LockedHint=no", "LockedHint=yes", 1)
	away := strings.Replace(waylandSession, "Active=yes", "Active=no", 1)
	away = strings.Replace(away, "State=active", "State=online", 1)
	greeter := strings.Replace(waylandSession, "Class=user", "Class=greeter", 1)
	closing := strings.Replace(waylandSession, "State=active", "State=closing", 1)
	x11 := strings.Replace(waylandSession, "Type=wayland", "Type=x11", 1)
	cases := []struct {
		name     string
		user     string
		sessions map[string]string
		want     string
	}{
		{"KDE Wayland, unlocked", "Display=78\nSessions=513 78 2\n", map[string]string{"513": sshSession, "78": waylandSession}, "active"},
		{"X11", "Display=4\nSessions=4\n", map[string]string{"4": x11}, "active"},
		{"locked", "Display=78\nSessions=78\n", map[string]string{"78": locked}, "locked"},
		{"only SSH sessions (headless server)", "Display=\nSessions=513 121\n", map[string]string{"513": sshSession, "121": sshSession}, "none"},
		{"switched away to another user", "Display=78\nSessions=78\n", map[string]string{"78": away}, "none"},
		{"a greeter is no desktop", "Display=7\nSessions=7\n", map[string]string{"7": greeter}, "none"},
		{"a closing session is no desktop", "Display=78\nSessions=78\n", map[string]string{"78": closing}, "none"},
		{"the display session is found among the others", "Display=\nSessions=513 78\n", map[string]string{"513": sshSession, "78": waylandSession}, "active"},
	}
	for _, c := range cases {
		s := stubLinuxLaunch(t, nil)
		s.user, s.sessions = c.user, c.sessions
		if got := screenConsoleDesktop(); got != c.want {
			t.Errorf("%s: got %q, want %q (calls %q)", c.name, got, c.want, s.calls)
		}
	}
	s := stubLinuxLaunch(t, nil)
	s.user = "Display=78\nSessions=78\n"
	screenConsoleDesktop()
	if len(s.calls) == 0 || strings.Join(s.calls[0][:3], " ") != "loginctl show-user 1000" {
		t.Fatalf("asks logind about this user: %q", s.calls)
	}
}

// No logind to ask (a container, or loginctl missing): the session files
// systemd keeps are the last word; without them there is no desktop.
func TestScreenConsoleDesktopLinuxWithoutLoginctl(t *testing.T) {
	stubLinuxLaunch(t, nil)
	if got := screenConsoleDesktop(); got != "none" {
		t.Fatalf("nothing at all: %q", got)
	}
	os.MkdirAll(screenSessionsDir, 0o755)
	os.WriteFile(filepath.Join(screenSessionsDir, "121"), []byte("UID=1000\nACTIVE=1\nSTATE=active\nREMOTE=1\nTYPE=tty\nCLASS=user\n"), 0o644)
	os.WriteFile(filepath.Join(screenSessionsDir, "90"), []byte("UID=1001\nACTIVE=1\nSTATE=active\nREMOTE=0\nTYPE=wayland\nCLASS=user\n"), 0o644)
	if got := screenConsoleDesktop(); got != "none" {
		t.Fatalf("SSH only, and another user's desktop: %q", got)
	}
	os.WriteFile(filepath.Join(screenSessionsDir, "78"), []byte("UID=1000\nACTIVE=1\nSTATE=active\nREMOTE=0\nTYPE=wayland\nCLASS=user\n"), 0o644)
	if got := screenConsoleDesktop(); got != "active" {
		t.Fatalf("this user's Wayland session: %q", got)
	}
}

func TestScreenUserBusEnv(t *testing.T) {
	base := []string{"PATH=/usr/bin", "XDG_RUNTIME_DIR=/tmp/elsewhere", "DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/x", "LANG=C"}
	got := screenUserBusEnv(base, 1000)
	want := []string{"PATH=/usr/bin", "LANG=C", "XDG_RUNTIME_DIR=/run/user/1000", "DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus"}
	if strings.Join(got, "|") != strings.Join(want, "|") {
		t.Fatalf("got %q, want %q", got, want)
	}
}

// writeRunningHost makes status.json name this test process, so the host
// reads as running.
func writeRunningHost(t *testing.T, stateDir string) {
	t.Helper()
	started, ok := screenProcessStart(os.Getpid())
	if !ok {
		t.Fatal("no start time for this process")
	}
	dir := filepath.Join(stateDir, screenHostDirName)
	if err := prepareDir(dir); err != nil {
		t.Fatal(err)
	}
	b, _ := json.Marshal(screenHostStatus{V: 1, PID: os.Getpid(), StartedAt: started.UnixMilli(), Enabled: true})
	if err := os.WriteFile(filepath.Join(dir, screenStatusName), b, 0o600); err != nil {
		t.Fatal(err)
	}
}

func linuxLaunchFixture(t *testing.T) (app, stateDir string, s *linuxLaunchStub) {
	t.Helper()
	home := t.TempDir()
	t.Setenv("HOME", home)
	t.Setenv("XDG_CONFIG_HOME", "")
	t.Setenv("SHINPHONY_HOOK_APP_DIR", "")
	app = filepath.Join(t.TempDir(), "shinphony-hook-app", screenHostAppExe)
	writeExe(t, app)
	stateDir = privateTemp(t)
	return app, stateDir, stubLinuxLaunch(t, []string{app})
}

func TestLaunchScreenHostLinuxLeavesARunningHostAlone(t *testing.T) {
	_, stateDir, s := linuxLaunchFixture(t)
	writeRunningHost(t, stateDir)
	if err := launchScreenHost(stateDir); err != nil {
		t.Fatal(err)
	}
	if len(s.calls) != 0 {
		t.Fatalf("a running host watches the tickets itself; calls %q", s.calls)
	}
}

// A status file whose PID now belongs to another program (a reused PID) is
// no running host: the app is started.
func TestLaunchScreenHostLinuxStartsWhenThePIDWasReused(t *testing.T) {
	_, stateDir, s := linuxLaunchFixture(t)
	writeRunningHost(t, stateDir)
	path := filepath.Join(stateDir, screenHostDirName, screenStatusName)
	var st screenHostStatus
	b, _ := os.ReadFile(path)
	json.Unmarshal(b, &st)
	st.StartedAt -= time.Hour.Milliseconds()
	b, _ = json.Marshal(st)
	os.WriteFile(path, b, 0o600)
	if err := launchScreenHost(stateDir); err != nil {
		t.Fatal(err)
	}
	if len(s.calls) != 1 || s.calls[0][0] != "systemd-run" {
		t.Fatalf("calls %q", s.calls)
	}
}

// No unit of ours: a transient user service, so the app runs in the user's
// systemd --user manager (and its graphical environment), not in the SSH
// session that ran the CLI.
func TestLaunchScreenHostLinuxRunsATransientUserService(t *testing.T) {
	app, stateDir, s := linuxLaunchFixture(t)
	if err := launchScreenHost(stateDir); err != nil {
		t.Fatal(err)
	}
	if len(s.calls) != 1 {
		t.Fatalf("calls %q", s.calls)
	}
	want := []string{"systemd-run", "--user", "--unit=" + screenHostTransientUnit(stateDir), "--collect", "--quiet",
		"--property=PartOf=graphical-session.target", "--", app, "--background", "--state-dir", stateDir}
	if strings.Join(s.calls[0], " ") != strings.Join(want, " ") {
		t.Fatalf("got  %q\nwant %q", s.calls[0], want)
	}
	unit := screenHostTransientUnit(stateDir)
	// app-<id>@<instance>.service: the portal reads the app id from the unit name.
	if !strings.HasPrefix(unit, "app-net.potafree.shinphony.hook@") || !strings.HasSuffix(unit, ".service") ||
		unit != screenHostTransientUnit(stateDir) || unit == screenHostTransientUnit(stateDir+"x") {
		t.Fatalf("unit %q", unit)
	}
}

// The unit app install wrote, for this app and this state dir: started by
// name. One for another state dir is left alone.
func TestLaunchScreenHostLinuxStartsTheInstalledUnit(t *testing.T) {
	app, stateDir, s := linuxLaunchFixture(t)
	units := filepath.Join(os.Getenv("HOME"), ".config", "systemd", "user")
	os.MkdirAll(units, 0o700)
	os.WriteFile(filepath.Join(units, screenHostUnitName), []byte(screenHostUnitFile(app, stateDir)), 0o600)
	if err := launchScreenHost(stateDir); err != nil {
		t.Fatal(err)
	}
	if len(s.calls) != 1 || strings.Join(s.calls[0], " ") != "systemctl --user start "+screenHostUnitName {
		t.Fatalf("calls %q", s.calls)
	}

	other := privateTemp(t)
	s.calls = nil
	if err := launchScreenHost(other); err != nil {
		t.Fatal(err)
	}
	if len(s.calls) != 1 || s.calls[0][0] != "systemd-run" {
		t.Fatalf("another state dir: calls %q", s.calls)
	}

	// The unit could not start: the transient service instead.
	s.calls = nil
	s.fail["systemctl"] = true
	if err := launchScreenHost(stateDir); err != nil {
		t.Fatal(err)
	}
	if len(s.calls) != 2 || s.calls[1][0] != "systemd-run" {
		t.Fatalf("fallback: calls %q", s.calls)
	}
}

// Tests and CI (SHINPHONY_HOOK_APP_DIR): never the user's own unit.
func TestLaunchScreenHostLinuxOverrideIgnoresTheUserUnit(t *testing.T) {
	_, stateDir, _ := linuxLaunchFixture(t)
	over := privateTemp(t)
	t.Setenv("SHINPHONY_HOOK_APP_DIR", over)
	app := filepath.Join(over, "shinphony-hook-app", screenHostAppExe)
	writeExe(t, app)
	oldCandidates := screenAppCandidates
	screenAppCandidates = func() []string { exe, _ := os.Executable(); return defaultScreenAppCandidates(exe) }
	t.Cleanup(func() { screenAppCandidates = oldCandidates })
	units := filepath.Join(os.Getenv("HOME"), ".config", "systemd", "user")
	os.MkdirAll(units, 0o700)
	os.WriteFile(filepath.Join(units, screenHostUnitName), []byte(screenHostUnitFile(app, stateDir)), 0o600)
	s := stubLinuxLaunchKeepCandidates(t)
	if err := launchScreenHost(stateDir); err != nil {
		t.Fatal(err)
	}
	if len(s.calls) != 1 || s.calls[0][0] != "systemd-run" || s.calls[0][7] != app {
		t.Fatalf("calls %q", s.calls)
	}
}

// stubLinuxLaunchKeepCandidates stubs the commands only.
func stubLinuxLaunchKeepCandidates(t *testing.T) *linuxLaunchStub {
	t.Helper()
	keep := screenAppCandidates
	s := stubLinuxLaunch(t, nil)
	screenAppCandidates = keep
	return s
}

func TestLaunchScreenHostLinuxNotInstalledOrFailing(t *testing.T) {
	stubLinuxLaunch(t, nil)
	if err := launchScreenHost(privateTemp(t)); err == nil {
		t.Fatal("no app: an error")
	}
	_, stateDir, s := linuxLaunchFixture(t)
	s.fail["systemd-run"] = true
	if err := launchScreenHost(stateDir); err == nil || !strings.Contains(err.Error(), "systemd-run") {
		t.Fatalf("a failed start is an error: %v", err)
	}
}

func TestScreenHostUnitFile(t *testing.T) {
	got := screenHostUnitFile("/home/me/.local/lib/shinphony-hook-app/shinphony_hook_app", "/home/me/.shinphony-agent")
	for _, want := range []string{
		"[Unit]\n", "PartOf=graphical-session.target\n", "After=graphical-session.target\n",
		"[Service]\n", "Type=exec\n",
		`ExecStart="/home/me/.local/lib/shinphony-hook-app/shinphony_hook_app" --background --state-dir "/home/me/.shinphony-agent"` + "\n",
		"[Install]\n", "WantedBy=graphical-session.target\n",
	} {
		if !strings.Contains(got, want) {
			t.Fatalf("unit lacks %q:\n%s", want, got)
		}
	}
	// systemd expands % and $ in ExecStart: both are escaped.
	got = screenHostUnitFile("/opt/a%b/app", "/home/me/$state")
	if !strings.Contains(got, `ExecStart="/opt/a%%b/app" --background --state-dir "/home/me/$$state"`) {
		t.Fatalf("escapes:\n%s", got)
	}
}

func TestScreenProcessStartIsThisProcess(t *testing.T) {
	started, ok := screenProcessStart(os.Getpid())
	if !ok || time.Since(started) < 0 || time.Since(started) > 24*time.Hour {
		t.Fatalf("start %v %v", started, ok)
	}
	if _, ok := screenProcessStart(1 << 30); ok {
		t.Fatal("a PID that does not exist")
	}
}
