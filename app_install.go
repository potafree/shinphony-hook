package main

// `shinphony-hook app status|install|update --json`: the Hook App as a target
// of Hook's own signed (TUF) release (`app/darwin-universal`,
// `app/windows-<arch>`).
//
// install/update: the target is downloaded and hash-checked by TUF, unpacked
// beside the installed app, verified per OS (macOS: bundle id, Developer ID
// team and notarization), the running app is asked to quit, the folders are
// swapped (the previous app is kept as .<name>.old), the new app is started
// with this CLI's state dir and must report through status.json within 30 s;
// otherwise the previous app is put back and started. Never during a remote
// screen session. Every answer is one JSON object; failures are {"error": code}.

import (
	"archive/zip"
	"context"
	"encoding/hex"
	"encoding/json"
	"errors"
	"io"
	"os"
	"path/filepath"
	"regexp"
	"runtime"
	"strings"
	"time"
)

const hookAppBundleID = "net.potafree.shinphony.hook"

var (
	appTeamPattern    = regexp.MustCompile(`^[A-Z0-9]{10}$`)
	appVersionPattern = regexp.MustCompile(`^[0-9]+(\.[0-9]+)*\+[0-9]+$`)
	appSHA256Pattern  = regexp.MustCompile(`^[0-9a-f]{64}$`)
)

// appRecord is what this CLI installed: written after a healthy install or
// update, and trusted only for the same path. An app without one (installed
// by hand) has an unknown identity, so the signed release is offered.
type appRecord struct {
	V        int    `json:"v"`
	Path     string `json:"path"`
	SHA256   string `json:"sha256"`
	Sequence int64  `json:"sequence"`
	Version  string `json:"version"`
}

const appRecordName = "hook-app.json"

func readAppRecord(ud, path string) (appRecord, bool) {
	var r appRecord
	if readPrivateJSON(filepath.Join(ud, appRecordName), &r) != nil || r.V != 1 || r.Path != path ||
		!appSHA256Pattern.MatchString(r.SHA256) || r.Sequence <= 0 {
		return appRecord{}, false
	}
	return r, true
}

func writeAppRecord(ud string, r appRecord) error {
	b, _ := json.Marshal(r)
	return writePrivateAtomic(ud, appRecordName, b)
}

// writePrivateAtomic writes name in dir as an owner-only file, atomically.
func writePrivateAtomic(dir, name string, b []byte) error {
	tmp := filepath.Join(dir, "."+name+".tmp")
	os.Remove(tmp)
	f, err := createPrivateFile(tmp)
	if err != nil {
		return err
	}
	_, err = f.Write(b)
	if e := f.Close(); err == nil {
		err = e
	}
	if err == nil {
		err = os.Rename(tmp, filepath.Join(dir, name))
	}
	if err != nil {
		os.Remove(tmp)
	}
	return err
}

// appTarget is the app target's custom metadata in the signed release.
// Version is the bundle's "<CFBundleShortVersionString>+<CFBundleVersion>"
// (its own build number, not the release sequence); Sequence is the Hook
// release that published it.
type appTarget struct {
	Kind       string `json:"kind"`
	Version    string `json:"version"`
	Sequence   int64  `json:"sequence"`
	APIVersion int    `json:"apiVersion"`
	Platform   string `json:"platform"`
	BundleID   string `json:"bundleId"`
	TeamID     string `json:"teamId,omitempty"`
	MinHook    int64  `json:"minHook,omitempty"`
}

// appSystem is everything per OS (and what tests replace).
type appSystem struct {
	installed   func() (path string, ok bool)
	version     func(path string) string // the installed bundle's version, "" unknown
	installPath func() (string, error)
	unpack      func(zip, dst string) error // nil: unzipApp
	stagedApp   func(unpacked string) string
	verify      func(app string, t appTarget) error
	quit        func(path string) error
	start       func(stateDir string) error
	health      func(since time.Time) bool
	session     func() bool
	screen      func() screenStatus // the screen snapshot ensure reports; nil: read the real one
}

// appDirOverride: SHINPHONY_HOOK_APP_DIR, for tests and CI only. When set,
// the Hook App is looked for, installed and launched in that directory and
// nowhere else. It must be an absolute path to an existing directory that is
// not a symlink; an unusable value is an error, never a fallback to the real
// locations.
func appDirOverride() (dir string, set bool, err error) {
	dir = os.Getenv("SHINPHONY_HOOK_APP_DIR")
	if dir == "" {
		return "", false, nil
	}
	if !filepath.IsAbs(dir) {
		return dir, true, errors.New("app_dir_invalid")
	}
	info, err := os.Lstat(dir)
	if err != nil || !info.IsDir() || info.Mode()&os.ModeSymlink != 0 {
		return dir, true, errors.New("app_dir_invalid")
	}
	return filepath.Clean(dir), true, nil
}

func appPlatform() string {
	if runtime.GOOS == "darwin" {
		return "darwin-universal"
	}
	return runtime.GOOS + "-" + runtime.GOARCH
}

func appCLI(dir string, args []string, out io.Writer) error {
	return appCLIWith(dir, defaultAppSystem(dir), args, out)
}

const appUsage = "usage: app status|check|install|update --json | app ensure [--enable] --json"

func appCLIWith(dir string, sys appSystem, args []string, out io.Writer) error {
	ensure, enable := false, false
	if len(args) > 0 && args[0] == "ensure" {
		var ok bool
		if ensure, enable, ok = parseEnsureArgs(args[1:]); !ok {
			return errors.New(appUsage)
		}
	} else if len(args) != 2 || args[1] != "--json" {
		return errors.New(appUsage)
	}
	enc := json.NewEncoder(out)
	fail := func(code string) error {
		enc.Encode(map[string]string{"error": code})
		return errors.New(code)
	}
	if _, set, err := appDirOverride(); set && err != nil {
		return fail("app_dir_invalid")
	}
	ud := filepath.Join(dir, "updates")
	path, installed := sys.installed()
	rec, known := appRecord{}, false
	if installed {
		rec, known = readAppRecord(ud, path)
	}
	mode := args[0]
	switch mode {
	case "ensure":
	case "status":
		res := map[string]any{"installed": installed, "platform": appPlatform()}
		if installed {
			res["path"], res["known"], res["version"] = path, known, sys.version(path)
			if known {
				res["sequence"], res["sha256"] = rec.Sequence, rec.SHA256
				// The app does not say: the version the CLI installed.
				if res["version"] == "" {
					res["version"] = rec.Version
				}
			}
		}
		var last map[string]any
		if readPrivateJSON(filepath.Join(ud, appLastName), &last) == nil {
			res["last"] = last
		}
		return enc.Encode(res)
	case "check", "install", "update":
	default:
		return errors.New(appUsage)
	}
	if mode == "install" && installed {
		return fail("app_installed")
	}
	if mode == "update" && !installed {
		return fail("app_not_installed")
	}
	// ensure checks for a session once it knows it must replace the app.
	if mode != "check" && mode != "ensure" && sys.session() {
		return fail("screen_session_active")
	}
	if prepareDir(dir) != nil || prepareDir(ud) != nil {
		return fail("state-dir")
	}
	if _, err := os.Lstat(filepath.Join(dir, "updates-disabled")); err == nil || !os.IsNotExist(err) {
		return fail("service_uninstalled")
	}
	_ = ensureUpdatesConfigured(dir)
	var policy updatePolicy
	if readPrivateJSON(filepath.Join(ud, "policy.json"), &policy) != nil {
		return fail("update_not_configured")
	}
	unlock, err := lockDir(ud)
	if err != nil {
		return fail("update_busy")
	}
	defer unlock()

	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Minute)
	defer cancel()
	u, err := tufUpdater(ctx, ud, policy, updateHTTPClient)
	if err != nil {
		return fail("update_check_failed")
	}
	target, err := u.GetTargetInfo("app/" + appPlatform())
	if err != nil {
		return fail("app_release_missing")
	}
	var tg appTarget
	sum := hex.EncodeToString(target.Hashes["sha256"])
	if target.Custom == nil || json.Unmarshal(*target.Custom, &tg) != nil || tg.Kind != "app" || !appVersionPattern.MatchString(tg.Version) ||
		!appSHA256Pattern.MatchString(sum) || tg.Sequence <= 0 || tg.APIVersion != 1 ||
		tg.Platform != appPlatform() || tg.BundleID != hookAppBundleID ||
		(runtime.GOOS == "darwin" && !appTeamPattern.MatchString(tg.TeamID)) || (tg.TeamID != "" && !appTeamPattern.MatchString(tg.TeamID)) ||
		target.Length <= 0 || target.Length > 512*1024*1024 {
		return fail("incompatible_release")
	}
	// Newer: another target than the one recorded, from a later release. An
	// unknown app (no record) gets the release.
	newer := !installed || !known || (sum != rec.SHA256 && tg.Sequence > rec.Sequence)
	if mode == "check" {
		res := map[string]any{"installed": installed, "known": known, "available": tg.Sequence,
			"availableVersion": tg.Version, "updateAvailable": newer}
		if known {
			res["sequence"] = rec.Sequence
		}
		return enc.Encode(res)
	}
	if tg.MinHook > sequence() {
		return fail("hook_too_old")
	}
	if installed && !newer {
		if ensure {
			if enable {
				if err = ensureEnabled(dir, sys, path); err != nil {
					return fail("switch_write_failed")
				}
			}
			return enc.Encode(ensureResult("unchanged", dir, sys, rec.Version, rec.Sequence, path))
		}
		return enc.Encode(map[string]any{"updated": false, "sequence": rec.Sequence, "version": rec.Version})
	}
	if ensure && sys.session() {
		return fail("screen_session_active")
	}
	// From here on the outcome is recorded: the app that asked may be gone.
	failed := fail
	fail = func(code string) error {
		result := "failed"
		if code == "app_unhealthy_rolled_back" {
			result = "rolled_back"
		}
		writeAppLast(ud, result, code, tg.Sequence, tg.Version)
		return failed(code)
	}
	zipPath, _, err := u.FindCachedTarget(target, "")
	if err == nil && zipPath == "" {
		zipPath, _, err = u.DownloadTarget(target, "", "")
	}
	if err != nil {
		return fail("app_download_failed")
	}

	dest, err := sys.installPath()
	if err != nil {
		return fail("app_location")
	}
	parent, name := filepath.Dir(dest), filepath.Base(dest)
	if err = os.MkdirAll(parent, 0700); err != nil {
		return fail("app_location")
	}
	staging := filepath.Join(parent, "."+name+".new")
	old := filepath.Join(parent, "."+name+".old")
	os.RemoveAll(staging)
	defer os.RemoveAll(staging)
	unpack := sys.unpack
	if unpack == nil {
		unpack = unzipApp
	}
	if err = unpack(zipPath, staging); err != nil {
		return fail("app_unpack_failed")
	}
	app := sys.stagedApp(staging)
	if err = sys.verify(app, tg); err != nil {
		return fail("app_signature_refused")
	}

	if enable {
		// Before the app starts, so its host listens at once.
		if _, err = writeScreenSwitch(dir, true); err != nil {
			return fail("switch_write_failed")
		}
	}
	if installed {
		_ = sys.quit(dest)
		os.RemoveAll(old)
		if err = renameRetry(dest, old); err != nil {
			sys.start(dir)
			return fail("app_swap_failed")
		}
	}
	if err = renameRetry(app, dest); err != nil {
		if installed {
			renameRetry(old, dest)
			sys.start(dir)
		}
		return fail("app_swap_failed")
	}
	since := time.Now()
	startErr := sys.start(dir)
	if startErr == nil && sys.health(since) {
		key := "installed"
		if installed {
			key = "updated"
		}
		if err = writeAppRecord(ud, appRecord{V: 1, Path: dest, SHA256: sum, Sequence: tg.Sequence, Version: tg.Version}); err != nil {
			return fail("app_record_failed")
		}
		writeAppLast(ud, key, "", tg.Sequence, tg.Version)
		if ensure {
			return enc.Encode(ensureResult(key, dir, sys, tg.Version, tg.Sequence, dest))
		}
		return enc.Encode(map[string]any{key: true, "sequence": tg.Sequence, "version": tg.Version, "path": dest})
	}
	// Not healthy: put the previous app back.
	_ = sys.quit(dest)
	os.RemoveAll(dest)
	if !installed {
		return fail("app_unhealthy")
	}
	// The record still describes the previous app.
	if renameRetry(old, dest) == nil {
		_ = sys.start(dir)
	}
	return fail("app_unhealthy_rolled_back")
}

// renameRetry renames, retrying for a few seconds: Windows refuses to rename
// a folder while a file inside is open (the exe image just after its process
// exited, a virus scanner reading the new files).
func renameRetry(from, to string) error {
	err := os.Rename(from, to)
	for i := 0; err != nil && runtime.GOOS == "windows" && i < 50; i++ {
		time.Sleep(100 * time.Millisecond)
		err = os.Rename(from, to)
	}
	return err
}

const appLastName = "app-last.json"

// writeAppLast records the outcome of the last app install/update for the
// restarted app (`app status` → last).
func writeAppLast(ud, result, code string, seq int64, version string) {
	b, _ := json.Marshal(map[string]any{"result": result, "code": code, "sequence": seq, "version": version, "at": time.Now().Unix()})
	_ = writePrivateAtomic(ud, appLastName, b)
}

// unzipApp unpacks a release zip into dst, refusing anything that would land
// outside it. Symlinks inside the tree (macOS frameworks) are kept as links
// when they stay inside.
func unzipApp(src, dst string) error {
	r, err := zip.OpenReader(src)
	if err != nil {
		return err
	}
	defer r.Close()
	if err = os.MkdirAll(dst, 0700); err != nil {
		return err
	}
	root, err := filepath.Abs(dst)
	if err != nil {
		return err
	}
	inside := func(p string) bool {
		return p == root || strings.HasPrefix(p, root+string(filepath.Separator))
	}
	for _, f := range r.File {
		target := filepath.Join(root, filepath.FromSlash(f.Name))
		if !inside(target) {
			return errors.New("zip entry outside the app")
		}
		mode := f.Mode()
		switch {
		case mode.IsDir():
			if err = os.MkdirAll(target, 0700); err != nil {
				return err
			}
			continue
		case mode&os.ModeSymlink != 0:
			rc, e := f.Open()
			if e != nil {
				return e
			}
			link, e := io.ReadAll(io.LimitReader(rc, 4096))
			rc.Close()
			if e != nil {
				return e
			}
			resolved := filepath.Join(filepath.Dir(target), string(link))
			if filepath.IsAbs(string(link)) || !inside(resolved) {
				return errors.New("zip link outside the app")
			}
			if err = os.MkdirAll(filepath.Dir(target), 0700); err != nil {
				return err
			}
			if err = os.Symlink(string(link), target); err != nil {
				return err
			}
			continue
		}
		if err = os.MkdirAll(filepath.Dir(target), 0700); err != nil {
			return err
		}
		perm := os.FileMode(0600)
		if mode&0111 != 0 {
			perm = 0700
		}
		rc, err := f.Open()
		if err != nil {
			return err
		}
		w, err := os.OpenFile(target, os.O_WRONLY|os.O_CREATE|os.O_EXCL, perm)
		if err != nil {
			rc.Close()
			return err
		}
		_, err = io.Copy(w, io.LimitReader(rc, 512*1024*1024))
		rc.Close()
		if e := w.Close(); err == nil {
			err = e
		}
		if err != nil {
			return err
		}
	}
	return nil
}

// appHealthy: the app's host rewrote status.json from a process that started
// after `since` and is alive, within 30 s.
func appHealthy(dir string, since time.Time) bool {
	env := defaultScreenEnv(resolveStateDir(dir))
	deadline := time.Now().Add(30 * time.Second)
	for time.Now().Before(deadline) {
		if s, known, running := env.readHost(); known && running && time.UnixMilli(s.StartedAt).After(since.Add(-2*time.Second)) {
			return true
		}
		time.Sleep(500 * time.Millisecond)
	}
	return false
}

// appSessionActive: a running host says a remote screen session is open.
func appSessionActive(dir string) bool {
	s, known, running := defaultScreenEnv(resolveStateDir(dir)).readHost()
	return known && running && s.Session
}

// parseEnsureArgs: `--json`, with an optional `--enable`, in either order.
func parseEnsureArgs(args []string) (ensure, enable, ok bool) {
	json := false
	for _, a := range args {
		switch a {
		case "--json":
			json = true
		case "--enable":
			enable = true
		default:
			return false, false, false
		}
	}
	return true, enable, json
}

// ensureEnabled makes sure the user's switch is on and the app that reads it
// is running: a stopped app is started; a running one reads the switch only at
// start, so it is restarted when the file changed (unless a phone is on it).
func ensureEnabled(dir string, sys appSystem, path string) error {
	changed, err := writeScreenSwitch(dir, true)
	if err != nil {
		return err
	}
	_, known, running := defaultScreenEnv(resolveStateDir(dir)).readHost()
	if known && running {
		if !changed || sys.session() {
			return nil
		}
		_ = sys.quit(path)
	}
	_ = sys.start(dir)
	return nil
}

// ensureResult is what `app ensure` prints: what was done, and the screen
// status the phone needs next.
func ensureResult(action string, dir string, sys appSystem, version string, sequence int64, path string) map[string]any {
	on, _ := readScreenSwitch(dir)
	snapshot := sys.screen
	if snapshot == nil {
		snapshot = func() screenStatus { return screenReadStatus(defaultScreenEnv(resolveStateDir(dir))) }
	}
	return map[string]any{"installed": true, "action": action, "version": version, "sequence": sequence,
		"path": path, "enabled": on, "screen": snapshot()}
}
