//go:build linux

package main

import (
	"archive/zip"
	"encoding/binary"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"testing"
	"time"
)

// elfHeader is the first 64 bytes of a little-endian ELF64 image for machine.
func elfHeader(machine uint16) []byte {
	h := make([]byte, 64)
	copy(h, "\x7fELF")
	h[4], h[5], h[6] = 2, 1, 1               // ELFCLASS64, ELFDATA2LSB, EV_CURRENT
	binary.LittleEndian.PutUint16(h[16:], 3) // ET_DYN
	binary.LittleEndian.PutUint16(h[18:], machine)
	return h
}

func thisMachine() uint16 {
	if runtime.GOARCH == "arm64" {
		return 0xB7
	}
	return 0x3E
}

// fakeLinuxBundle lays out a Flutter Linux release bundle in dir.
func fakeLinuxBundle(t *testing.T, dir string, machine uint16, versionJSON string) string {
	t.Helper()
	for p, body := range map[string][]byte{
		screenHostAppExe:                    elfHeader(machine),
		"lib/libflutter_linux_gtk.so":       elfHeader(machine),
		"lib/libapp.so":                     elfHeader(machine),
		"data/icudtl.dat":                   []byte("icu"),
		"data/flutter_assets/version.json":  []byte(versionJSON),
		"data/flutter_assets/assets/icon/x": []byte("png"),
	} {
		full := filepath.Join(dir, filepath.FromSlash(p))
		os.MkdirAll(filepath.Dir(full), 0o700)
		mode := os.FileMode(0o600)
		if p == screenHostAppExe {
			mode = 0o700
		}
		if err := os.WriteFile(full, body, mode); err != nil {
			t.Fatal(err)
		}
	}
	return dir
}

const versionJSON = `{"app_name":"shinphony_hook_app","version":"0.1.0","build_number":"4","package_name":"shinphony_hook_app"}`

func TestAppLinuxVersion(t *testing.T) {
	dir := fakeLinuxBundle(t, privateTemp(t), thisMachine(), versionJSON)
	if got := appLinuxVersion(dir); got != "0.1.0+4" {
		t.Fatalf("version = %q", got)
	}
	// Some Flutter versions write the build number as a number.
	os.WriteFile(filepath.Join(dir, "data/flutter_assets/version.json"), []byte(`{"version":"0.2.0","build_number":7}`), 0o600)
	if got := appLinuxVersion(dir); got != "0.2.0+7" {
		t.Fatalf("numeric build = %q", got)
	}
	for _, bad := range []string{`{"version":"0.2.0"}`, `not json`, `{"version":"","build_number":"1"}`} {
		os.WriteFile(filepath.Join(dir, "data/flutter_assets/version.json"), []byte(bad), 0o600)
		if got := appLinuxVersion(dir); got != "" {
			t.Fatalf("%s: version = %q", bad, got)
		}
	}
	if got := appLinuxVersion(privateTemp(t)); got != "" {
		t.Fatalf("no bundle = %q", got)
	}
}

func TestAppLinuxStagedFolder(t *testing.T) {
	root := fakeLinuxBundle(t, privateTemp(t), thisMachine(), versionJSON)
	if appLinuxStagedFolder(root) != root {
		t.Fatal("app at the root not found")
	}
	nested := privateTemp(t)
	top := fakeLinuxBundle(t, filepath.Join(nested, "bundle"), thisMachine(), versionJSON)
	if appLinuxStagedFolder(nested) != top {
		t.Fatal("single top folder not used")
	}
}

func TestAppLinuxVerify(t *testing.T) {
	tg := appTarget{BundleID: hookAppBundleID, Version: "0.1.0+4", Platform: appPlatform()}
	good := fakeLinuxBundle(t, privateTemp(t), thisMachine(), versionJSON)
	if err := verifyLinuxApp(good, tg); err != nil {
		t.Fatalf("a good bundle: %v", err)
	}
	other := tg
	other.BundleID = "net.example.other"
	if err := verifyLinuxApp(good, other); err == nil || err.Error() != "app_identity" {
		t.Fatalf("another bundle id: %v", err)
	}
	newer := tg
	newer.Version = "0.1.0+5"
	if err := verifyLinuxApp(good, newer); err == nil || err.Error() != "app_version" {
		t.Fatalf("another version: %v", err)
	}
	wrongArch := uint16(0xB7)
	if thisMachine() == 0xB7 {
		wrongArch = 0x3E
	}
	if err := verifyLinuxApp(fakeLinuxBundle(t, privateTemp(t), wrongArch, versionJSON), tg); err == nil || err.Error() != "app_identity" {
		t.Fatalf("another machine: %v", err)
	}
	noLib := fakeLinuxBundle(t, privateTemp(t), thisMachine(), versionJSON)
	os.Remove(filepath.Join(noLib, "lib/libflutter_linux_gtk.so"))
	if err := verifyLinuxApp(noLib, tg); err == nil || err.Error() != "app_identity" {
		t.Fatalf("no Flutter library: %v", err)
	}
	linked := fakeLinuxBundle(t, privateTemp(t), thisMachine(), versionJSON)
	exe := filepath.Join(linked, screenHostAppExe)
	os.Remove(exe)
	os.Symlink(filepath.Join(good, screenHostAppExe), exe)
	if err := verifyLinuxApp(linked, tg); err == nil || err.Error() != "app_identity" {
		t.Fatalf("a linked executable: %v", err)
	}
	notELF := fakeLinuxBundle(t, privateTemp(t), thisMachine(), versionJSON)
	os.WriteFile(filepath.Join(notELF, screenHostAppExe), []byte("#!/bin/sh\n"), 0o700)
	if err := verifyLinuxApp(notELF, tg); err == nil || err.Error() != "app_identity" {
		t.Fatalf("not an ELF image: %v", err)
	}
}

// The zip tool/package_linux.sh makes (one top folder, Unix modes) unpacks
// into a bundle that verifies and whose app is executable.
func TestAppLinuxReleaseZipUnpacksAndVerifies(t *testing.T) {
	bundle := fakeLinuxBundle(t, privateTemp(t), thisMachine(), versionJSON)
	zipPath := filepath.Join(privateTemp(t), "app.zip")
	f, _ := os.Create(zipPath)
	w := zip.NewWriter(f)
	filepath.Walk(bundle, func(p string, info os.FileInfo, err error) error {
		if err != nil || info.IsDir() {
			return err
		}
		rel, _ := filepath.Rel(bundle, p)
		h, _ := zip.FileInfoHeader(info)
		h.Name = "shinphony-hook-app/" + filepath.ToSlash(rel)
		fw, _ := w.CreateHeader(h)
		b, _ := os.ReadFile(p)
		fw.Write(b)
		return nil
	})
	w.Close()
	f.Close()
	staging := filepath.Join(privateTemp(t), ".shinphony-hook-app.new")
	if err := unzipApp(zipPath, staging); err != nil {
		t.Fatal(err)
	}
	app := appLinuxStagedFolder(staging)
	if err := verifyLinuxApp(app, appTarget{BundleID: hookAppBundleID, Version: "0.1.0+4"}); err != nil {
		t.Fatal(err)
	}
	info, err := os.Stat(filepath.Join(app, screenHostAppExe))
	if err != nil || info.Mode()&0o100 == 0 {
		t.Fatalf("the app is not executable: %v %v", info.Mode(), err)
	}
}

func TestAppLinuxInstallPath(t *testing.T) {
	home := t.TempDir()
	t.Setenv("HOME", home)
	t.Setenv("SHINPHONY_HOOK_APP_DIR", "")
	stubLinuxLaunch(t, nil)
	sys := defaultAppSystem(privateTemp(t))
	if got, err := sys.installPath(); err != nil || got != filepath.Join(home, ".local", "lib", "shinphony-hook-app") {
		t.Fatalf("fresh install: %q %v", got, err)
	}
	// An app found next to the Hook is updated where it is.
	beside := filepath.Join(t.TempDir(), "hook-app")
	writeExe(t, filepath.Join(beside, screenHostAppExe))
	stubLinuxLaunch(t, []string{filepath.Join(beside, screenHostAppExe)})
	if got, err := sys.installPath(); err != nil || got != beside {
		t.Fatalf("existing app: %q %v", got, err)
	}
	if got, ok := sys.installed(); !ok || got != beside {
		t.Fatalf("installed: %q %v", got, ok)
	}
	over := privateTemp(t)
	t.Setenv("SHINPHONY_HOOK_APP_DIR", over)
	if got, err := sys.installPath(); err != nil || got != filepath.Join(over, "shinphony-hook-app") {
		t.Fatalf("override: %q %v", got, err)
	}
}

func TestAppLinuxDesktopEntry(t *testing.T) {
	app := "/home/me/.local/lib/shinphony-hook-app/shinphony_hook_app"
	got := appDesktopEntry(app)
	for _, want := range []string{
		"[Desktop Entry]\n", "Type=Application\n", "Name=Shinphony Hook\n",
		`Exec="/home/me/.local/lib/shinphony-hook-app/shinphony_hook_app"` + "\n",
		"Icon=/home/me/.local/lib/shinphony-hook-app/data/flutter_assets/assets/icon/app_icon_256.png\n",
		"StartupWMClass=net.potafree.shinphony.hook\n", "Terminal=false\n",
	} {
		if !strings.Contains(got, want) {
			t.Fatalf("entry lacks %q:\n%s", want, got)
		}
	}
}

// app install writes the menu entry (named for the app id, so the desktop and
// its portal know the app) and the user unit, in the XDG folders.
func TestAppLinuxIntegrationFiles(t *testing.T) {
	home := t.TempDir()
	t.Setenv("HOME", home)
	data, config := filepath.Join(t.TempDir(), "data"), filepath.Join(t.TempDir(), "config")
	t.Setenv("XDG_DATA_HOME", data)
	t.Setenv("XDG_CONFIG_HOME", config)
	s := stubLinuxLaunch(t, nil)
	app := filepath.Join(home, ".local", "lib", "shinphony-hook-app", screenHostAppExe)
	stateDir := filepath.Join(home, ".shinphony-agent")
	if err := writeLinuxIntegration(app, stateDir); err != nil {
		t.Fatal(err)
	}
	entry, err := os.ReadFile(filepath.Join(data, "applications", "net.potafree.shinphony.hook.desktop"))
	if err != nil || string(entry) != appDesktopEntry(app) {
		t.Fatalf("desktop entry %q %v", entry, err)
	}
	unit, err := os.ReadFile(filepath.Join(config, "systemd", "user", screenHostUnitName))
	if err != nil || string(unit) != screenHostUnitFile(app, stateDir) {
		t.Fatalf("unit %q %v", unit, err)
	}
	if len(s.calls) != 1 || strings.Join(s.calls[0], " ") != "systemctl --user daemon-reload" {
		t.Fatalf("a new unit is loaded: calls %q", s.calls)
	}
	// Unchanged: nothing to reload.
	s.calls = nil
	if err := writeLinuxIntegration(app, stateDir); err != nil || len(s.calls) != 0 {
		t.Fatalf("again: %v, calls %q", err, s.calls)
	}
	// Relative XDG folders are ignored (the spec), the home defaults used.
	t.Setenv("XDG_DATA_HOME", "rel")
	t.Setenv("XDG_CONFIG_HOME", "rel")
	if err := writeLinuxIntegration(app, stateDir); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(filepath.Join(home, ".local", "share", "applications", "net.potafree.shinphony.hook.desktop")); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(filepath.Join(home, ".config", "systemd", "user", screenHostUnitName)); err != nil {
		t.Fatal(err)
	}
	// Paths the entry or unit could not carry safely are refused.
	for _, bad := range []string{"/opt/a\nb/app", `/opt/a"b/app`, "/opt/a`b/app", `/opt/a\b/app`} {
		if err := writeLinuxIntegration(bad, stateDir); err == nil {
			t.Fatalf("%q accepted", bad)
		}
	}
}

// The running app is ended with SIGTERM once its start time matches the
// status file (never a process that reused the PID), and quit waits for it.
func TestAppLinuxTerminateHost(t *testing.T) {
	cmd := exec.Command("sleep", "60")
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	exited := make(chan struct{})
	go func() { cmd.Wait(); close(exited) }()
	t.Cleanup(func() { cmd.Process.Kill(); <-exited })
	started, ok := screenProcessStart(cmd.Process.Pid)
	if !ok {
		t.Fatal("no start time")
	}
	if err := terminateHostProcess(cmd.Process.Pid, started.Add(-time.Minute).UnixMilli(), 5*time.Second); err == nil {
		t.Fatal("a process that started at another time (a reused PID) must not be ended")
	}
	select {
	case <-exited:
		t.Fatal("the other process was ended")
	case <-time.After(200 * time.Millisecond):
	}
	if err := terminateHostProcess(cmd.Process.Pid, started.UnixMilli(), 5*time.Second); err != nil {
		t.Fatal(err)
	}
	select {
	case <-exited:
	case <-time.After(time.Second):
		t.Fatal("quit returned before the process exited")
	}
	if err := terminateHostProcess(0, 0, time.Second); err == nil {
		t.Fatal("no PID")
	}
}

// A process that ignores SIGTERM is killed after the wait.
func TestAppLinuxTerminateHostKillsAfterTheWait(t *testing.T) {
	cmd := exec.Command("sh", "-c", "trap '' TERM; echo ready; while :; do sleep 0.1; done")
	out, _ := cmd.StdoutPipe()
	if err := cmd.Start(); err != nil {
		t.Fatal(err)
	}
	buf := make([]byte, 6)
	out.Read(buf)
	exited := make(chan struct{})
	go func() { cmd.Wait(); close(exited) }()
	t.Cleanup(func() { cmd.Process.Kill(); <-exited })
	started, _ := screenProcessStart(cmd.Process.Pid)
	t0 := time.Now()
	if err := terminateHostProcess(cmd.Process.Pid, started.UnixMilli(), 500*time.Millisecond); err != nil {
		t.Fatal(err)
	}
	if d := time.Since(t0); d < 500*time.Millisecond {
		t.Fatalf("killed after %v, before the wait", d)
	}
	select {
	case <-exited:
	case <-time.After(time.Second):
		t.Fatal("still running")
	}
}
