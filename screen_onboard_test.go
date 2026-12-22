package main

import (
	"bytes"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"testing"
	"time"
)

type fakeOnboard struct {
	quits      int
	foreground int
	prompted   bool
	fgErr      error
}

// onboardEnv is screenTestEnv with the quit and foreground pieces faked.
func onboardEnv(t *testing.T, f *fakeScreenOS, o *fakeOnboard) screenEnv {
	t.Helper()
	env := screenTestEnv(t, f)
	env.ackWait = 100 * time.Millisecond
	env.quit = func() error { o.quits++; return nil }
	env.foreground = func() (bool, error) { o.foreground++; return o.prompted, o.fgErr }
	return env
}

func readSwitch(t *testing.T, env screenEnv) (map[string]any, os.FileMode, bool) {
	t.Helper()
	return switchSeen(t, env.hostDir()[:len(env.hostDir())-len(screenHostDirName)-1])
}

func TestScreenEnableWritesThePrivateSwitchStartsTheHostAndReturnsStatus(t *testing.T) {
	started := time.Now().Add(-time.Second)
	f := &fakeScreenOS{installed: true, startedAt: started}
	o := &fakeOnboard{}
	env := onboardEnv(t, f, o)
	f.onLaunch = func(string) { writeHostStatus(t, env, hostStatus(started)) }
	m := runScreen(t, env, "", "enable", "--json")
	sw, mode, ok := readSwitch(t, env)
	if !ok || sw["v"] != float64(1) || sw["enabled"] != true || (runtime.GOOS != "windows" && mode != 0600) {
		t.Fatalf("switch.json = %v %v %v", sw, mode, ok)
	}
	if f.launched != 1 || o.quits != 0 {
		t.Fatalf("launched %d, quits %d", f.launched, o.quits)
	}
	if m["v"] != float64(1) || m["installed"] != true || m["running"] != true || m["enabled"] != true {
		t.Fatalf("not the fresh screen status: %v", m)
	}
}

func TestScreenDisableWritesTheSwitchAndStopsARunningHost(t *testing.T) {
	started := time.Now().Add(-time.Hour)
	f := &fakeScreenOS{installed: true, startedAt: started}
	o := &fakeOnboard{}
	env := onboardEnv(t, f, o)
	writeHostStatus(t, env, hostStatus(started))
	m := runScreen(t, env, "", "disable", "--json")
	sw, _, ok := readSwitch(t, env)
	if !ok || sw["enabled"] != false || sw["v"] != float64(1) {
		t.Fatalf("switch.json = %v %v", sw, ok)
	}
	if o.quits != 1 || f.launched != 0 {
		t.Fatalf("quits %d, launched %d", o.quits, f.launched)
	}
	if m["v"] != float64(1) || m["installed"] != true {
		t.Fatalf("not a screen status: %v", m)
	}
}

func TestScreenDisableWithNoHostRunningOnlyWritesTheSwitch(t *testing.T) {
	f := &fakeScreenOS{installed: true}
	o := &fakeOnboard{}
	env := onboardEnv(t, f, o)
	runScreen(t, env, "", "disable", "--json")
	if _, _, ok := readSwitch(t, env); !ok || o.quits != 0 || f.launched != 0 {
		t.Fatalf("quits %d, launched %d", o.quits, f.launched)
	}
}

func TestScreenEnableWithoutTheAppStillWritesTheSwitchButStartsNothing(t *testing.T) {
	f := &fakeScreenOS{}
	o := &fakeOnboard{}
	env := onboardEnv(t, f, o)
	m := runScreen(t, env, "", "enable", "--json")
	if sw, _, ok := readSwitch(t, env); !ok || sw["enabled"] != true {
		t.Fatal("switch.json not written")
	}
	if f.launched != 0 || m["installed"] != false {
		t.Fatalf("launched %d, status %v", f.launched, m)
	}
}

func TestScreenEnableRestartsARunningHostSoItReadsTheSwitch(t *testing.T) {
	started := time.Now().Add(-time.Hour)
	f := &fakeScreenOS{installed: true, startedAt: started}
	o := &fakeOnboard{}
	env := onboardEnv(t, f, o)
	off := hostStatus(started)
	off.Enabled = false
	writeHostStatus(t, env, off)
	runScreen(t, env, "", "enable", "--json")
	if o.quits != 1 || f.launched != 1 {
		t.Fatalf("quits %d, launched %d", o.quits, f.launched)
	}
}

func TestScreenPromptPermissionsRefusals(t *testing.T) {
	cases := []struct {
		name      string
		installed bool
		desktop   string
		reason    string
	}{
		{"not installed", false, "active", "not-installed"},
		{"nobody signed in", true, "none", "no-desktop"},
		{"console locked", true, "locked", "locked"},
	}
	for _, c := range cases {
		f := &fakeScreenOS{installed: c.installed, desktop: c.desktop}
		o := &fakeOnboard{prompted: true}
		env := onboardEnv(t, f, o)
		m := runScreen(t, env, "", "prompt-permissions", "--json")
		if m["ok"] != false || m["reason"] != c.reason || o.foreground != 0 || f.launched != 0 {
			t.Fatalf("%s: %v, foreground %d, launched %d", c.name, m, o.foreground, f.launched)
		}
		if _, err := os.Stat(filepath.Join(env.hostDir(), "show-permissions")); err == nil {
			t.Fatalf("%s: left a show-permissions request", c.name)
		}
	}
}

func TestScreenPromptPermissionsOpensTheAppInTheForeground(t *testing.T) {
	f := &fakeScreenOS{installed: true}
	o := &fakeOnboard{prompted: true}
	env := onboardEnv(t, f, o)
	m := runScreen(t, env, "", "prompt-permissions", "--json")
	if m["ok"] != true || m["prompted"] != true || o.foreground != 1 || f.launched != 0 {
		t.Fatalf("%v, foreground %d, background launches %d", m, o.foreground, f.launched)
	}
	// A running app is told through a private request file.
	info, err := os.Stat(filepath.Join(env.hostDir(), "show-permissions"))
	if err != nil || (runtime.GOOS != "windows" && info.Mode().Perm() != 0600) {
		t.Fatalf("request file: %v %v", info, err)
	}
}

func TestScreenPromptPermissionsWhereNoDialogIsNeeded(t *testing.T) {
	f := &fakeScreenOS{installed: true}
	o := &fakeOnboard{prompted: false}
	env := onboardEnv(t, f, o)
	m := runScreen(t, env, "", "prompt-permissions", "--json")
	if m["ok"] != true || m["prompted"] != false {
		t.Fatalf("%v", m)
	}
	if _, err := os.Stat(filepath.Join(env.hostDir(), "show-permissions")); err == nil {
		t.Fatal("request file left where nothing is shown")
	}
}

func TestScreenPromptPermissionsLaunchFailure(t *testing.T) {
	f := &fakeScreenOS{installed: true}
	o := &fakeOnboard{fgErr: errScreenHostUnsupported}
	env := onboardEnv(t, f, o)
	m := runScreen(t, env, "", "prompt-permissions", "--json")
	if m["ok"] != false || m["reason"] != "host-off" {
		t.Fatalf("%v", m)
	}
}

func TestScreenOnboardingUsage(t *testing.T) {
	env := onboardEnv(t, &fakeScreenOS{installed: true}, &fakeOnboard{})
	for _, args := range [][]string{{"enable"}, {"disable"}, {"prompt-permissions"}, {"enable", "--json", "x"}, {"prompt-permissions", "--now", "--json"}} {
		var out bytes.Buffer
		if err := screenCLIWith(env, args, strings.NewReader(""), &out); err == nil {
			t.Fatalf("%v accepted", args)
		}
	}
}
