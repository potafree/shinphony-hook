//go:build linux

package main

import (
	"bytes"
	"encoding/binary"
	"encoding/json"
	"errors"
	"io"
	"os"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"syscall"
	"time"
)

// Linux: the app is the relocatable Flutter release bundle (shinphony_hook_app,
// lib/, data/), unsigned and pinned by hash in the signed release. Its
// version is the "<version>+<build_number>" the Flutter build wrote into
// data/flutter_assets/version.json. A fresh install goes to
// ~/.local/lib/shinphony-hook-app; install also writes the menu entry and
// the user unit (writeLinuxIntegration).
func defaultAppSystem(dir string) appSystem {
	return appSystem{
		installed: func() (string, bool) {
			exe, ok := screenHostAppPath()
			if !ok {
				return "", false
			}
			return filepath.Dir(exe), true
		},
		version: appLinuxVersion,
		installPath: func() (string, error) {
			if over, set, err := appDirOverride(); set {
				if err != nil {
					return "", err
				}
				return filepath.Join(over, linuxAppDirName), nil
			}
			if exe, ok := screenHostAppPath(); ok {
				return filepath.Dir(exe), nil
			}
			home, err := os.UserHomeDir()
			if err != nil || !filepath.IsAbs(home) {
				return "", errors.New("no home folder")
			}
			return filepath.Join(home, ".local", "lib", linuxAppDirName), nil
		},
		stagedApp: appLinuxStagedFolder,
		verify:    verifyLinuxApp,
		quit: func(string) error {
			s, known, running := defaultScreenEnv(resolveStateDir(dir)).readHost()
			if !known || !running {
				return nil
			}
			return terminateHostProcess(s.PID, s.StartedAt, 10*time.Second)
		},
		start: func(stateDir string) error {
			// Tests/CI never touch the user's menu or units.
			if _, set, _ := appDirOverride(); !set {
				if exe, ok := screenHostAppPath(); ok {
					_ = writeLinuxIntegration(exe, resolveStateDir(stateDir))
				}
			}
			return launchScreenHost(resolveStateDir(stateDir))
		},
		health:  func(since time.Time) bool { return appHealthy(dir, since) },
		session: func() bool { return appSessionActive(dir) },
	}
}

const linuxFlutterLib = "lib/libflutter_linux_gtk.so"

// appLinuxStagedFolder: the zip holds the bundle either at its root or in
// one top folder.
func appLinuxStagedFolder(unpacked string) string {
	if _, err := os.Lstat(filepath.Join(unpacked, screenHostAppExe)); err == nil {
		return unpacked
	}
	entries, err := os.ReadDir(unpacked)
	if err == nil && len(entries) == 1 && entries[0].IsDir() {
		return filepath.Join(unpacked, entries[0].Name())
	}
	return unpacked
}

// appLinuxVersion: "<version>+<build_number>" from the bundle's
// version.json, "" when it does not say.
func appLinuxVersion(app string) string {
	f, err := os.Open(filepath.Join(app, "data", "flutter_assets", "version.json"))
	if err != nil {
		return ""
	}
	defer f.Close()
	b, err := io.ReadAll(io.LimitReader(f, 64<<10))
	if err != nil {
		return ""
	}
	var v struct {
		Version string          `json:"version"`
		Build   json.RawMessage `json:"build_number"`
	}
	if json.Unmarshal(b, &v) != nil || v.Version == "" {
		return ""
	}
	build := ""
	var s string
	var n int64
	if json.Unmarshal(v.Build, &s) == nil {
		build = s
	} else if json.Unmarshal(v.Build, &n) == nil {
		build = strconv.FormatInt(n, 10)
	}
	if build == "" {
		return ""
	}
	return v.Version + "+" + build
}

// linuxELFMachine is e_machine for this CPU (the ELF specification: EM_X86_64
// 62, EM_AARCH64 183).
func linuxELFMachine() uint16 {
	if runtime.GOARCH == "arm64" {
		return 0xB7
	}
	return 0x3E
}

// regularELF: path is a regular file (not a link) holding a little-endian
// ELF64 image for this CPU.
func regularELF(path string) bool {
	info, err := os.Lstat(path)
	if err != nil || !info.Mode().IsRegular() {
		return false
	}
	f, err := os.Open(path)
	if err != nil {
		return false
	}
	defer f.Close()
	h := make([]byte, 64)
	if _, err := io.ReadFull(f, h); err != nil {
		return false
	}
	return bytes.Equal(h[:4], []byte("\x7fELF")) && h[4] == 2 && h[5] == 1 &&
		binary.LittleEndian.Uint16(h[18:]) == linuxELFMachine()
}

// verifyLinuxApp: the bundle the Hook installs (the app and the Flutter
// library, both ELF for this CPU) with the bundle id and version the signed
// metadata names. The zip's hash was checked by TUF already.
func verifyLinuxApp(app string, t appTarget) error {
	if t.BundleID != hookAppBundleID || !regularELF(filepath.Join(app, screenHostAppExe)) ||
		!regularELF(filepath.Join(app, filepath.FromSlash(linuxFlutterLib))) {
		return errors.New("app_identity")
	}
	if appLinuxVersion(app) != t.Version {
		return errors.New("app_version")
	}
	return nil
}

// terminateHostProcess ends the Hook App with SIGTERM and waits until it has
// exited, then SIGKILL. The process's start time (/proc/<pid>/stat) must
// match the status file's, so a reused PID is never signalled.
func terminateHostProcess(pid int, startedAtMillis int64, wait time.Duration) error {
	if pid <= 0 {
		return errors.New("no process")
	}
	same := func() bool {
		started, ok := screenProcessStart(pid)
		if !ok || linuxProcessExited(pid) {
			return false
		}
		d := started.Sub(time.UnixMilli(startedAtMillis))
		return d <= screenStartSlack && d >= -screenStartSlack
	}
	if !same() {
		return errors.New("another process has this pid")
	}
	if err := syscall.Kill(pid, syscall.SIGTERM); err != nil {
		return err
	}
	deadline := time.Now().Add(wait)
	for time.Now().Before(deadline) {
		if !same() {
			return nil
		}
		time.Sleep(50 * time.Millisecond)
	}
	if same() {
		if err := syscall.Kill(pid, syscall.SIGKILL); err != nil {
			return err
		}
	}
	for i := 0; i < 40 && same(); i++ {
		time.Sleep(50 * time.Millisecond)
	}
	if same() {
		return errors.New("the app did not exit")
	}
	return nil
}

// linuxProcessExited: the process is gone or a zombie (exited, not reaped).
func linuxProcessExited(pid int) bool {
	b, err := os.ReadFile("/proc/" + strconv.Itoa(pid) + "/stat")
	if err != nil {
		return true
	}
	s := string(b)
	i := strings.LastIndexByte(s, ')')
	if i < 0 || i+2 >= len(s) {
		return true
	}
	state := s[i+2]
	return state == 'Z' || state == 'X'
}

// appDesktopEntry is the app's menu entry (the Desktop Entry
// Specification). Its file name is the application id, which is also the
// GTK application id and the window's class, so the desktop and its portal
// show the app by name.
func appDesktopEntry(app string) string {
	icon := filepath.Join(filepath.Dir(app), "data", "flutter_assets", "assets", "icon", "app_icon_256.png")
	return "[Desktop Entry]\n" +
		"Type=Application\n" +
		"Name=Shinphony Hook\n" +
		"Comment=Your paired phone sees and controls this desktop\n" +
		`Exec="` + app + `"` + "\n" +
		"Icon=" + icon + "\n" +
		"StartupWMClass=" + hookAppBundleID + "\n" +
		"Terminal=false\n" +
		"Categories=Utility;\n"
}

// linuxSafePath: a path the desktop entry and the unit carry verbatim (no
// characters either format would read as quoting, escapes or specifiers).
func linuxSafePath(p string) bool {
	return filepath.IsAbs(p) && !strings.ContainsAny(p, "\"`$\\%\n\r\t")
}

// writeLinuxIntegration writes the menu entry
// ($XDG_DATA_HOME/applications/<app id>.desktop) and the user unit
// ($XDG_CONFIG_HOME/systemd/user), and reloads the user manager when the
// unit changed.
func writeLinuxIntegration(app, stateDir string) error {
	if !linuxSafePath(app) || !linuxSafePath(stateDir) {
		return errors.New("path not usable in a desktop entry or unit")
	}
	data := os.Getenv("XDG_DATA_HOME")
	if !filepath.IsAbs(data) {
		home, err := os.UserHomeDir()
		if err != nil || !filepath.IsAbs(home) {
			return errors.New("no home folder")
		}
		data = filepath.Join(home, ".local", "share")
	}
	if _, err := writeIfChanged(filepath.Join(data, "applications"), hookAppBundleID+".desktop", appDesktopEntry(app)); err != nil {
		return err
	}
	units, err := screenUserUnitDir()
	if err != nil {
		return err
	}
	changed, err := writeIfChanged(units, screenHostUnitName, screenHostUnitFile(app, stateDir))
	if err != nil {
		return err
	}
	if changed {
		_, _ = screenLaunchRun("systemctl", "--user", "daemon-reload")
	}
	return nil
}

// writeIfChanged writes name in dir (0600, atomically) unless it already
// holds body; true when it wrote.
func writeIfChanged(dir, name, body string) (bool, error) {
	if b, err := os.ReadFile(filepath.Join(dir, name)); err == nil && string(b) == body {
		return false, nil
	}
	if err := os.MkdirAll(dir, 0o700); err != nil {
		return false, err
	}
	return true, writePrivateAtomic(dir, name, []byte(body))
}
