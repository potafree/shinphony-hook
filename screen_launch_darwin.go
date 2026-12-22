//go:build darwin

package main

import (
	"bytes"
	"context"
	"encoding/xml"
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"syscall"
	"time"
)

// screenHostBundleID is the Hook App's bundle id; Screen Recording and
// Accessibility grants are tied to it.
const screenHostBundleID = "net.potafree.shinphony.hook"

// screenHostAppName is where the installer puts the Hook App; any other name
// with the same bundle id is found by a scan.
const screenHostAppName = "Shinphony Hook.app"

var (
	screenLaunchRun = func(name string, args ...string) ([]byte, error) {
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		return exec.CommandContext(ctx, name, args...).Output()
	}
	screenAppRoots = func() []string {
		roots := []string{"/Applications"}
		if home, err := os.UserHomeDir(); err == nil {
			roots = append(roots, filepath.Join(home, "Applications"))
		}
		return roots
	}
	consoleOwner = func() (int, bool) {
		info, err := os.Lstat("/dev/console")
		if err != nil {
			return 0, false
		}
		st, ok := info.Sys().(*syscall.Stat_t)
		if !ok {
			return 0, false
		}
		return int(st.Uid), true
	}
)

// screenHostAppPath finds the Hook App by its bundle id in /Applications,
// then ~/Applications. Links are not followed: an installed app is a real
// bundle directory there.
func screenHostAppPath() (string, bool) {
	if dir, set, err := appDirOverride(); set {
		// Tests/CI: only the bundle in that directory counts.
		app := filepath.Join(dir, screenHostAppName)
		if info, e := os.Lstat(app); err != nil || e != nil || !info.IsDir() || bundleIdentifier(app) != screenHostBundleID {
			return "", false
		}
		return app, true
	}
	for _, root := range screenAppRoots() {
		names := []string{screenHostAppName}
		if entries, err := os.ReadDir(root); err == nil {
			var others []string
			for _, e := range entries {
				if strings.HasSuffix(e.Name(), ".app") && e.Name() != screenHostAppName {
					others = append(others, e.Name())
				}
			}
			sort.Strings(others)
			names = append(names, others...)
		}
		for _, name := range names {
			app := filepath.Join(root, name)
			if info, err := os.Lstat(app); err != nil || !info.IsDir() {
				continue
			}
			if bundleIdentifier(app) == screenHostBundleID {
				return app, true
			}
		}
	}
	return "", false
}

// bundleIdentifier reads CFBundleIdentifier from the bundle's Info.plist
// (XML, or binary through plutil).
func bundleIdentifier(app string) string {
	path := filepath.Join(app, "Contents", "Info.plist")
	info, err := os.Lstat(path)
	if err != nil || !info.Mode().IsRegular() || info.Size() > 1<<20 {
		return ""
	}
	data, err := os.ReadFile(path)
	if err != nil {
		return ""
	}
	if bytes.HasPrefix(data, []byte("bplist")) {
		if data, err = screenLaunchRun("/usr/bin/plutil", "-convert", "xml1", "-o", "-", path); err != nil {
			return ""
		}
	}
	root, err := decodePlist(data)
	if err != nil {
		return ""
	}
	dict, _ := root.(map[string]any)
	id, _ := dict["CFBundleIdentifier"].(string)
	return id
}

// launchScreenHostForeground opens the Hook App in front of the user on its
// permission guide (`--show-permissions`, no `-g`, no `--background`); an app
// that already runs comes to the front and finds the request file the CLI
// wrote. macOS shows the Screen Recording list and prompt.
func launchScreenHostForeground(stateDir string) (bool, error) {
	app, ok := screenHostAppPath()
	if !ok {
		return false, errors.New("hook app not installed")
	}
	args := []string{"-a", app, "--args", "--show-permissions", "--state-dir", stateDir}
	if _, set, _ := appDirOverride(); set {
		args = append([]string{"-n"}, args...)
	}
	out, err := screenLaunchRun("/usr/bin/open", args...)
	if err != nil {
		return false, fmt.Errorf("open %s: %v: %s", app, err, strings.TrimSpace(string(out)))
	}
	return true, nil
}

// launchScreenHost starts the installed Hook App (the one screenHostAppPath
// finds) in this user's desktop session with this CLI's state dir, or wakes
// it when it runs (a running app keeps its own state dir); -g keeps it in the
// background. Opening by path, not by bundle id, never wakes a dev build that
// carries the same id.
func launchScreenHost(stateDir string) error {
	app, ok := screenHostAppPath()
	if !ok {
		return errors.New("hook app not installed")
	}
	args := []string{"-g", "-a", app, "--args", "--background", "--state-dir", stateDir}
	if _, set, _ := appDirOverride(); set {
		// Tests/CI: a separate instance; the user's app may run with the same id.
		args = append([]string{"-n"}, args...)
	}
	out, err := screenLaunchRun("/usr/bin/open", args...)
	if err != nil {
		return fmt.Errorf("open %s: %v: %s", app, err, strings.TrimSpace(string(out)))
	}
	return nil
}

// screenConsoleDesktop is active when this user's session is on the console,
// locked when that session's screen is locked, none otherwise (nobody signed
// in, another user, or switched away). Falls back to the console owner.
func screenConsoleDesktop() string {
	if out, err := screenLaunchRun("/usr/sbin/ioreg", "-n", "Root", "-d1", "-a"); err == nil {
		if desktop, err := consoleDesktopFromIOReg(out, os.Getuid()); err == nil {
			return desktop
		}
	}
	if uid, ok := consoleOwner(); ok && uid == os.Getuid() {
		return "active"
	}
	return "none"
}

// consoleDesktopFromIOReg reads IOConsoleUsers from `ioreg -n Root -d1 -a`.
func consoleDesktopFromIOReg(out []byte, uid int) (string, error) {
	root, err := decodePlist(out)
	if err != nil {
		return "", err
	}
	dict, ok := root.(map[string]any)
	if !ok {
		return "", errors.New("ioreg: not a dictionary")
	}
	users, ok := dict["IOConsoleUsers"].([]any)
	if !ok {
		if _, present := dict["IOConsoleUsers"]; present {
			return "", errors.New("ioreg: IOConsoleUsers is not an array")
		}
		return "none", nil
	}
	for _, u := range users {
		user, _ := u.(map[string]any)
		id, _ := user["kCGSSessionUserIDKey"].(int64)
		if int(id) != uid || user["kCGSSessionOnConsoleKey"] != true {
			continue
		}
		if user["CGSSessionScreenIsLocked"] == true {
			return "locked", nil
		}
		return "active", nil
	}
	return "none", nil
}

// decodePlist decodes an XML property list: dict, array, string, integer,
// true and false; real, date and data stay strings.
func decodePlist(data []byte) (any, error) {
	d := xml.NewDecoder(bytes.NewReader(data))
	d.Strict = true
	for {
		tok, err := d.Token()
		if err != nil {
			return nil, fmt.Errorf("plist: %w", err)
		}
		if start, ok := tok.(xml.StartElement); ok {
			if start.Name.Local != "plist" {
				return nil, errors.New("plist: no plist element")
			}
			for {
				tok, err := d.Token()
				if err != nil {
					return nil, fmt.Errorf("plist: %w", err)
				}
				if s, ok := tok.(xml.StartElement); ok {
					return plistValue(d, s)
				}
			}
		}
	}
}

func plistValue(d *xml.Decoder, start xml.StartElement) (any, error) {
	switch start.Name.Local {
	case "dict":
		m := map[string]any{}
		key := ""
		for {
			tok, err := d.Token()
			if err != nil {
				return nil, err
			}
			switch t := tok.(type) {
			case xml.StartElement:
				if t.Name.Local == "key" {
					if key, err = plistText(d); err != nil {
						return nil, err
					}
					continue
				}
				v, err := plistValue(d, t)
				if err != nil {
					return nil, err
				}
				m[key] = v
			case xml.EndElement:
				return m, nil
			}
		}
	case "array":
		var a []any
		for {
			tok, err := d.Token()
			if err != nil {
				return nil, err
			}
			switch t := tok.(type) {
			case xml.StartElement:
				v, err := plistValue(d, t)
				if err != nil {
					return nil, err
				}
				a = append(a, v)
			case xml.EndElement:
				return a, nil
			}
		}
	case "true", "false":
		if err := d.Skip(); err != nil {
			return nil, err
		}
		return start.Name.Local == "true", nil
	case "integer":
		s, err := plistText(d)
		if err != nil {
			return nil, err
		}
		return strconv.ParseInt(strings.TrimSpace(s), 10, 64)
	default:
		return plistText(d)
	}
}

// plistText reads character data up to the element's end.
func plistText(d *xml.Decoder) (string, error) {
	var b strings.Builder
	for {
		tok, err := d.Token()
		if err == io.EOF {
			return "", io.ErrUnexpectedEOF
		}
		if err != nil {
			return "", err
		}
		switch t := tok.(type) {
		case xml.CharData:
			b.Write(t)
		case xml.StartElement:
			if err := d.Skip(); err != nil {
				return "", err
			}
		case xml.EndElement:
			return b.String(), nil
		}
	}
}
