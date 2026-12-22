package main

import (
	"bytes"
	"encoding/json"
	"os"
	"path/filepath"
	"runtime"
	"testing"
)

// switchSeen reads <state>/screen-host/switch.json and its mode.
func switchSeen(t *testing.T, dir string) (map[string]any, os.FileMode, bool) {
	t.Helper()
	p := filepath.Join(dir, "screen-host", "switch.json")
	info, err := os.Stat(p)
	if err != nil {
		return nil, 0, false
	}
	b, err := os.ReadFile(p)
	if err != nil {
		t.Fatal(err)
	}
	var m map[string]any
	if json.Unmarshal(b, &m) != nil {
		t.Fatalf("switch.json is not JSON: %q", b)
	}
	return m, info.Mode().Perm(), true
}

func TestAppEnsureUsage(t *testing.T) {
	dir := privateTemp(t)
	f := &fakeAppOS{root: privateTemp(t)}
	for _, args := range [][]string{{"ensure"}, {"ensure", "--enable"}, {"ensure", "--json", "x"}, {"ensure", "--on", "--json"}} {
		if err := appCLIWith(dir, f.system(t), args, &bytes.Buffer{}); err == nil {
			t.Fatalf("%v accepted", args)
		}
	}
}

func TestAppEnsureInstallsWhenMissingAndSeedsTheSwitchBeforeStart(t *testing.T) {
	dir, f, sum := appTestSetup(t, 2026120301, "v2", nil)
	sys := f.system(t)
	var atStart map[string]any
	var atStartMode os.FileMode
	start := sys.start
	sys.start = func(stateDir string) error {
		atStart, atStartMode, _ = switchSeen(t, dir)
		return start(stateDir)
	}
	m, err := runAppCLI(t, dir, sys, "ensure", "--enable", "--json")
	if err != nil || m["installed"] != true || m["action"] != "installed" || m["enabled"] != true ||
		m["version"] != "0.1.0+2" || m["sequence"] != float64(2026120301) {
		t.Fatalf("ensure = %v, %v", m, err)
	}
	if _, ok := m["screen"].(map[string]any); !ok {
		t.Fatalf("no screen snapshot in %v", m)
	}
	if atStart == nil || atStart["v"] != float64(1) || atStart["enabled"] != true {
		t.Fatalf("switch.json when the app started = %v", atStart)
	}
	if runtime.GOOS != "windows" && atStartMode != 0600 {
		t.Fatalf("switch.json mode %v", atStartMode)
	}
	if readMarker(t, f.path()) != "v2" || readRecord(t, dir).SHA256 != sum {
		t.Fatal("not installed")
	}
}

func TestAppEnsureWithoutEnableLeavesTheSwitchAlone(t *testing.T) {
	dir, f, _ := appTestSetup(t, 2026120301, "v2", nil)
	m, err := runAppCLI(t, dir, f.system(t), "ensure", "--json")
	if err != nil || m["action"] != "installed" || m["enabled"] != false {
		t.Fatalf("ensure = %v, %v", m, err)
	}
	if _, _, ok := switchSeen(t, dir); ok {
		t.Fatal("switch.json written without --enable")
	}
}

func TestAppEnsureUpdatesAnOutdatedApp(t *testing.T) {
	dir, f, sum := appTestSetup(t, 2026120301, "v2", nil)
	installedApp(t, dir, f, "v1", oldSum, 2026113001)
	m, err := runAppCLI(t, dir, f.system(t), "ensure", "--enable", "--json")
	if err != nil || m["action"] != "updated" || m["enabled"] != true {
		t.Fatalf("ensure = %v, %v", m, err)
	}
	if want := "verify quit start health"; joinSteps(f.steps) != want {
		t.Fatalf("steps %q, want %q", joinSteps(f.steps), want)
	}
	if readMarker(t, f.path()) != "v2" || readRecord(t, dir).SHA256 != sum {
		t.Fatal("not updated")
	}
}

func TestAppEnsureUpdatesAnUnmanagedApp(t *testing.T) {
	dir, f, _ := appTestSetup(t, 2026120301, "v2", nil)
	installedApp(t, dir, f, "v1", "", 0)
	m, err := runAppCLI(t, dir, f.system(t), "ensure", "--json")
	if err != nil || m["action"] != "updated" || readMarker(t, f.path()) != "v2" {
		t.Fatalf("ensure = %v, %v", m, err)
	}
}

func TestAppEnsureUpToDateTouchesNothing(t *testing.T) {
	dir, f, sum := appTestSetup(t, 2026120301, "v2", nil)
	installedApp(t, dir, f, "v2", sum, 2026120301)
	m, err := runAppCLI(t, dir, f.system(t), "ensure", "--json")
	if err != nil || m["action"] != "unchanged" || m["installed"] != true || m["sequence"] != float64(2026120301) {
		t.Fatalf("ensure = %v, %v", m, err)
	}
	if len(f.steps) != 0 {
		t.Fatalf("an up-to-date app was touched: %v", f.steps)
	}
	if _, _, ok := switchSeen(t, dir); ok {
		t.Fatal("switch.json written without --enable")
	}
}

func TestAppEnsureUpToDateWithEnableSeedsTheSwitchAndWakesTheApp(t *testing.T) {
	dir, f, sum := appTestSetup(t, 2026120301, "v2", nil)
	installedApp(t, dir, f, "v2", sum, 2026120301)
	m, err := runAppCLI(t, dir, f.system(t), "ensure", "--enable", "--json")
	if err != nil || m["action"] != "unchanged" || m["enabled"] != true {
		t.Fatalf("ensure = %v, %v", m, err)
	}
	sw, mode, ok := switchSeen(t, dir)
	if !ok || sw["enabled"] != true || sw["v"] != float64(1) || (runtime.GOOS != "windows" && mode != 0600) {
		t.Fatalf("switch.json = %v %v %v", sw, mode, ok)
	}
	if want := "start"; joinSteps(f.steps) != want {
		t.Fatalf("steps %q, want %q (the binary stays, the app is woken)", joinSteps(f.steps), want)
	}
	if readMarker(t, f.path()) != "v2" {
		t.Fatal("binary replaced")
	}
	// Idempotent: a second run changes nothing and says the same.
	f.steps = nil
	m2, err := runAppCLI(t, dir, f.system(t), "ensure", "--enable", "--json")
	if err != nil || m2["action"] != "unchanged" || m2["enabled"] != true {
		t.Fatalf("second ensure = %v, %v", m2, err)
	}
}

func TestAppEnsureRefusedDuringAScreenSessionWhenItWouldReplace(t *testing.T) {
	dir, f, _ := appTestSetup(t, 2026120301, "v2", nil)
	installedApp(t, dir, f, "v1", oldSum, 1)
	f.session = true
	m, err := runAppCLI(t, dir, f.system(t), "ensure", "--enable", "--json")
	if err == nil || m["error"] != "screen_session_active" || len(f.steps) != 0 {
		t.Fatalf("ensure = %v, %v, steps %v", m, err, f.steps)
	}
}
