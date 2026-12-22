//go:build windows

package main

// The Windows side of the screen host launch (docs/screen-host.md): find the
// Hook App, start it in the signed-in user's desktop session through a
// scheduled task (a process started from an SSH session has no desktop to
// capture), and read the console session's state from WTS.

import (
	"context"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"time"
	"unsafe"

	"golang.org/x/sys/windows"
)

// screenHostAppExe is the Hook App's executable (the Flutter runner).
const screenHostAppExe = "shinphony_hook_app.exe"

var (
	screenAppCandidates = func() []string {
		exe, _ := os.Executable()
		return defaultScreenAppCandidates(exe)
	}
	screenLaunchRun = func(name string, args ...string) ([]byte, error) {
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		cmd := exec.CommandContext(ctx, name, args...)
		cmd.SysProcAttr = &syscall.SysProcAttr{HideWindow: true, CreationFlags: windows.CREATE_NO_WINDOW}
		return cmd.CombinedOutput()
	}
	screenAppRunning = windowsProcessRunning
	screenUserID     = windowsCurrentAccount
)

// defaultScreenAppCandidates: next to the Hook (hook-app\ in the Hook's own
// folder), then the per-user install (%LOCALAPPDATA%\Programs\Shinphony Hook).
func defaultScreenAppCandidates(hookExe string) []string {
	if dir, set, err := appDirOverride(); set {
		// Tests/CI: only the app in that directory counts.
		if err != nil {
			return nil
		}
		return []string{filepath.Join(dir, "Shinphony Hook", screenHostAppExe)}
	}
	var out []string
	if hookExe != "" {
		out = append(out, filepath.Join(filepath.Dir(hookExe), "hook-app", screenHostAppExe))
	}
	if local := os.Getenv("LOCALAPPDATA"); local != "" {
		out = append(out, filepath.Join(local, "Programs", "Shinphony Hook", screenHostAppExe))
	}
	return out
}

// screenHostAppPath is the first candidate that is a regular file; links and
// other reparse points are not followed.
func screenHostAppPath() (string, bool) {
	for _, p := range screenAppCandidates() {
		if info, err := os.Lstat(p); err == nil && info.Mode().IsRegular() {
			return p, true
		}
	}
	return "", false
}

// launchScreenHost starts the Hook App in the signed-in session unless it is
// already running (a running host watches the tickets folder itself). The task
// is registered again each time so it always points at the current app.
func launchScreenHost(stateDir string) error {
	app, ok := screenHostAppPath()
	if !ok {
		return errors.New("screen host app not installed")
	}
	if screenAppRunning(app) {
		return nil
	}
	user, domain, err := screenUserID()
	if err != nil {
		return err
	}
	f, err := os.CreateTemp("", "shinphony-hook-app-*.xml")
	if err != nil {
		return err
	}
	path := f.Name()
	defer os.Remove(path)
	_, err = f.Write(screenHostTaskFile(screenHostTaskXML(app, domain+`\`+user, stateDir)))
	if e := f.Close(); err == nil {
		err = e
	}
	if err != nil {
		return err
	}
	schtasks := filepath.Join(windowsSystemDir(), "schtasks.exe")
	if out, err := screenLaunchRun(schtasks, "/create", "/tn", screenHostTaskName, "/xml", path, "/f"); err != nil {
		return fmt.Errorf("schtasks /create: %v: %s", err, strings.TrimSpace(string(out)))
	}
	if out, err := screenLaunchRun(schtasks, "/run", "/tn", screenHostTaskName); err != nil {
		return fmt.Errorf("schtasks /run: %v: %s", err, strings.TrimSpace(string(out)))
	}
	return nil
}

// screenConsoleDesktop reads the console session from WTS: active when it is
// this user's and unlocked, locked when locked, none otherwise.
func screenConsoleDesktop() string {
	user, domain, err := screenUserID()
	if err != nil {
		return "none"
	}
	s, ok := windowsConsoleSession()
	return screenDesktopFromSession(s, ok, user, domain)
}

func windowsSystemDir() string {
	if dir, err := windows.GetSystemDirectory(); err == nil && dir != "" {
		return dir
	}
	return filepath.Join(os.Getenv("SystemRoot"), "System32")
}

func windowsCurrentAccount() (string, string, error) {
	user, err := windows.GetCurrentProcessToken().GetTokenUser()
	if err != nil {
		return "", "", err
	}
	account, domain, _, err := user.User.Sid.LookupAccount("")
	return account, domain, err
}

var (
	modWtsapi32                     = windows.NewLazySystemDLL("wtsapi32.dll")
	procWTSQuerySessionInformationW = modWtsapi32.NewProc("WTSQuerySessionInformationW")
)

const wtsSessionInfoEx = 25 // WTS_INFO_CLASS WTSSessionInfoEx

func windowsConsoleSession() (wtsSession, bool) {
	id := windows.WTSGetActiveConsoleSessionId()
	if id == 0xFFFFFFFF {
		return wtsSession{}, false
	}
	var buf *byte
	var n uint32
	r, _, _ := procWTSQuerySessionInformationW.Call(0, uintptr(id), wtsSessionInfoEx,
		uintptr(unsafe.Pointer(&buf)), uintptr(unsafe.Pointer(&n)))
	if r == 0 || buf == nil {
		return wtsSession{}, false
	}
	defer windows.WTSFreeMemory(uintptr(unsafe.Pointer(buf)))
	s, err := parseWTSInfoEx(unsafe.Slice(buf, n))
	if err != nil {
		return wtsSession{}, false
	}
	return s, true
}

// windowsProcessRunning reports whether a process we can query runs the
// executable at path.
func windowsProcessRunning(path string) bool {
	snap, err := windows.CreateToolhelp32Snapshot(windows.TH32CS_SNAPPROCESS, 0)
	if err != nil {
		return false
	}
	defer windows.CloseHandle(snap)
	want := filepath.Base(path)
	var e windows.ProcessEntry32
	e.Size = uint32(unsafe.Sizeof(e))
	for err = windows.Process32First(snap, &e); err == nil; err = windows.Process32Next(snap, &e) {
		if !strings.EqualFold(windows.UTF16ToString(e.ExeFile[:]), want) {
			continue
		}
		h, err := windows.OpenProcess(windows.PROCESS_QUERY_LIMITED_INFORMATION, false, e.ProcessID)
		if err != nil {
			continue
		}
		var name [windows.MAX_LONG_PATH]uint16
		size := uint32(len(name))
		err = windows.QueryFullProcessImageName(h, 0, &name[0], &size)
		windows.CloseHandle(h)
		if err == nil && strings.EqualFold(windows.UTF16ToString(name[:size]), path) {
			return true
		}
	}
	return false
}

// launchScreenHostForeground: Windows asks for no permission (capture and
// input need no grant), so nothing is shown; the host is only started.
func launchScreenHostForeground(stateDir string) (bool, error) {
	return false, launchScreenHost(stateDir)
}
