//go:build linux

package main

// The Linux side of the screen host launch (docs/screen-host.md): find the
// Hook App, read this user's graphical session from logind, and start the
// app in the user's systemd --user manager. A process started from the SSH
// session that ran the CLI has no Wayland or X11 display; the user manager
// has the graphical session's environment (desktops import WAYLAND_DISPLAY
// and DISPLAY into it, see systemd's "Desktop Environments" integration
// notes), and a unit named app-<application id>[@<instance>].service lets
// the desktop portal tell which app asks.

import (
	"bufio"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"time"
)

const (
	// screenHostAppExe is the Hook App's executable (the Flutter runner),
	// at the root of the relocatable bundle.
	screenHostAppExe = "shinphony_hook_app"
	// linuxAppDirName is the bundle's folder in ~/.local/lib.
	linuxAppDirName = "shinphony-hook-app"
	// screenHostUnitName is the user unit app install writes.
	screenHostUnitName = "app-" + hookAppBundleID + ".service"
)

var (
	screenAppCandidates = func() []string {
		exe, _ := os.Executable()
		return defaultScreenAppCandidates(exe)
	}
	// screenLaunchRun runs a systemd tool with the user's runtime folder and
	// session bus (an SSH session may lack both, or name other ones).
	screenLaunchRun = func(name string, args ...string) ([]byte, error) {
		ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
		defer cancel()
		cmd := exec.CommandContext(ctx, name, args...)
		cmd.Env = screenUserBusEnv(os.Environ(), os.Getuid())
		return cmd.CombinedOutput()
	}
	// screenSessionsDir: systemd-logind's session files, read only when
	// loginctl cannot answer.
	screenSessionsDir = "/run/systemd/sessions"
	screenUID         = os.Getuid
)

// defaultScreenAppCandidates: next to the Hook (hook-app/ in the Hook's own
// folder), then the per-user install (~/.local/lib/shinphony-hook-app).
func defaultScreenAppCandidates(hookExe string) []string {
	if dir, set, err := appDirOverride(); set {
		// Tests/CI: only the app in that directory counts.
		if err != nil {
			return nil
		}
		return []string{filepath.Join(dir, linuxAppDirName, screenHostAppExe)}
	}
	var out []string
	if hookExe != "" {
		out = append(out, filepath.Join(filepath.Dir(hookExe), "hook-app", screenHostAppExe))
	}
	if home, err := os.UserHomeDir(); err == nil && filepath.IsAbs(home) {
		out = append(out, filepath.Join(home, ".local", "lib", linuxAppDirName, screenHostAppExe))
	}
	return out
}

// screenHostAppPath is the first candidate that is a regular file; links are
// not followed.
func screenHostAppPath() (string, bool) {
	for _, p := range screenAppCandidates() {
		if info, err := os.Lstat(p); err == nil && info.Mode().IsRegular() {
			return p, true
		}
	}
	return "", false
}

// screenUserBusEnv is env with XDG_RUNTIME_DIR and DBUS_SESSION_BUS_ADDRESS
// set to the user's own (/run/user/<uid>, its "bus" socket), where
// systemctl --user and systemd-run --user find the user manager.
func screenUserBusEnv(env []string, uid int) []string {
	out := make([]string, 0, len(env)+2)
	for _, kv := range env {
		if strings.HasPrefix(kv, "XDG_RUNTIME_DIR=") || strings.HasPrefix(kv, "DBUS_SESSION_BUS_ADDRESS=") {
			continue
		}
		out = append(out, kv)
	}
	run := "/run/user/" + strconv.Itoa(uid)
	return append(out, "XDG_RUNTIME_DIR="+run, "DBUS_SESSION_BUS_ADDRESS=unix:path="+run+"/bus")
}

// launchScreenHost starts the Hook App in the user's graphical session
// unless it already runs for this state dir (a running host watches the
// tickets folder itself): the unit app install wrote when it is for this app
// and state dir, else a transient user service.
func launchScreenHost(stateDir string) error {
	app, ok := screenHostAppPath()
	if !ok {
		return errors.New("hook app not installed")
	}
	if _, known, running := defaultScreenEnv(stateDir).readHost(); known && running {
		return nil
	}
	if _, set, _ := appDirOverride(); !set {
		if dir, err := screenUserUnitDir(); err == nil {
			b, err := os.ReadFile(filepath.Join(dir, screenHostUnitName))
			if err == nil && string(b) == screenHostUnitFile(app, stateDir) {
				if _, err := screenLaunchRun("systemctl", "--user", "start", screenHostUnitName); err == nil {
					return nil
				}
			}
		}
	}
	out, err := screenLaunchRun("systemd-run", "--user", "--unit="+screenHostTransientUnit(stateDir), "--collect", "--quiet",
		"--property=PartOf=graphical-session.target", "--", app, "--background", "--state-dir", stateDir)
	if err != nil {
		return fmt.Errorf("systemd-run: %v: %s", err, strings.TrimSpace(string(out)))
	}
	return nil
}

// launchScreenHostForeground opens the Hook App in front on its permission
// guide, which asks the desktop portal for the one screen and input grant. An
// app that already runs finds the request file the CLI wrote and comes to the
// front itself; a stopped one is started with --show-permissions (a transient
// user service, in the graphical session).
func launchScreenHostForeground(stateDir string) (bool, error) {
	app, ok := screenHostAppPath()
	if !ok {
		return false, errors.New("hook app not installed")
	}
	if _, known, running := defaultScreenEnv(stateDir).readHost(); known && running {
		return true, nil
	}
	out, err := screenLaunchRun("systemd-run", "--user", "--unit="+screenHostTransientUnit(stateDir), "--collect", "--quiet",
		"--property=PartOf=graphical-session.target", "--", app, "--show-permissions", "--state-dir", stateDir)
	if err != nil {
		return false, fmt.Errorf("systemd-run: %v: %s", err, strings.TrimSpace(string(out)))
	}
	return true, nil
}

// screenHostTransientUnit is app-<app id>@<instance>.service, one instance
// per state dir (tests run their own next to the user's app).
func screenHostTransientUnit(stateDir string) string {
	sum := sha256.Sum256([]byte(stateDir))
	return "app-" + hookAppBundleID + "@" + hex.EncodeToString(sum[:4]) + ".service"
}

// screenUserUnitDir is $XDG_CONFIG_HOME/systemd/user (~/.config when unset
// or relative).
func screenUserUnitDir() (string, error) {
	config := os.Getenv("XDG_CONFIG_HOME")
	if !filepath.IsAbs(config) {
		home, err := os.UserHomeDir()
		if err != nil || !filepath.IsAbs(home) {
			return "", errors.New("no home folder")
		}
		config = filepath.Join(home, ".config")
	}
	return filepath.Join(config, "systemd", "user"), nil
}

// screenHostUnitFile is the user unit for the app with this state dir. It
// belongs to the graphical session (stopped with it) and can be enabled to
// start with it.
func screenHostUnitFile(app, stateDir string) string {
	return "[Unit]\n" +
		"Description=Shinphony Hook\n" +
		"PartOf=graphical-session.target\n" +
		"After=graphical-session.target\n" +
		"\n[Service]\n" +
		"Type=exec\n" +
		"ExecStart=" + systemdQuote(app) + " --background --state-dir " + systemdQuote(stateDir) + "\n" +
		"\n[Install]\n" +
		"WantedBy=graphical-session.target\n"
}

// systemdQuote quotes one ExecStart word; systemd would expand % specifiers
// and $ variables in it.
func systemdQuote(s string) string {
	s = strings.ReplaceAll(s, "%", "%%")
	s = strings.ReplaceAll(s, "$", "$$")
	return `"` + s + `"`
}

// screenConsoleDesktop asks logind about this user's sessions: active when
// one is a local Wayland or X11 session in the foreground of its seat,
// locked when that session's LockedHint is set, none otherwise (only SSH
// sessions, a greeter, another user in front, or no logind at all).
func screenConsoleDesktop() string {
	uid := strconv.Itoa(screenUID())
	out, err := screenLaunchRun("loginctl", "show-user", uid, "-p", "Display", "-p", "Sessions")
	if err != nil {
		return screenDesktopFromSessionFiles(screenSessionsDir, uid)
	}
	props := parseLoginctl(out)
	ids := strings.Fields(props["Display"])
	ids = append(ids, strings.Fields(props["Sessions"])...)
	seen := map[string]bool{}
	for _, id := range ids {
		if seen[id] {
			continue
		}
		seen[id] = true
		out, err := screenLaunchRun("loginctl", "show-session", id,
			"-p", "Type", "-p", "Class", "-p", "Active", "-p", "State", "-p", "Remote", "-p", "LockedHint")
		if err != nil {
			continue
		}
		s := parseLoginctl(out)
		if !linuxGraphicalSession(s["Type"]) || s["Class"] != "user" || s["Remote"] == "yes" ||
			s["Active"] != "yes" || s["State"] != "active" {
			continue
		}
		if s["LockedHint"] == "yes" {
			return "locked"
		}
		return "active"
	}
	return "none"
}

func linuxGraphicalSession(t string) bool { return t == "wayland" || t == "x11" }

// parseLoginctl reads loginctl show-* output (Key=value lines).
func parseLoginctl(out []byte) map[string]string {
	m := map[string]string{}
	sc := bufio.NewScanner(strings.NewReader(string(out)))
	for sc.Scan() {
		if k, v, ok := strings.Cut(sc.Text(), "="); ok {
			m[k] = strings.TrimSpace(v)
		}
	}
	return m
}

// screenDesktopFromSessionFiles: without loginctl, logind's own session
// files (KEY=value). They carry no lock state: a session there is active,
// and the host reports a lock itself.
func screenDesktopFromSessionFiles(dir, uid string) string {
	entries, err := os.ReadDir(dir)
	if err != nil {
		return "none"
	}
	for _, e := range entries {
		info, err := e.Info()
		if err != nil || !info.Mode().IsRegular() || info.Size() > 64<<10 {
			continue
		}
		b, err := os.ReadFile(filepath.Join(dir, e.Name()))
		if err != nil {
			continue
		}
		s := parseLoginctl(b)
		if s["UID"] == uid && linuxGraphicalSession(s["TYPE"]) && s["CLASS"] == "user" &&
			s["REMOTE"] != "1" && s["ACTIVE"] == "1" && s["STATE"] == "active" {
			return "active"
		}
	}
	return "none"
}
