package main

import (
	"bytes"
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"testing"
	"time"
)

const (
	testScreenToken = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
	testScreenNonce = "00112233aabbccdd"
	testScreenPID   = 4242
)

// fakeScreenOS stands in for the per-OS launch pieces and the process table.
// onLaunch runs in the background, like a Hook App that starts and answers on
// its own.
type fakeScreenOS struct {
	installed bool
	desktop   string
	launchErr error
	launched  int
	startedAt time.Time // start time of testScreenPID; zero = no such process
	onLaunch  func(stateDir string)
	env       map[string]string // the CLI's environment (SSH_CONNECTION, ...); never the test's own
}

func screenTestEnv(t *testing.T, f *fakeScreenOS) screenEnv {
	t.Helper()
	if f.desktop == "" {
		f.desktop = "active"
	}
	base, err := filepath.EvalSymlinks(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	dir := filepath.Join(base, "state")
	return screenEnv{
		stateDir: dir,
		appPath: func() (string, bool) {
			if f.installed {
				return "/Applications/Example.app", true
			}
			return "", false
		},
		launch: func() error {
			f.launched++
			if f.launchErr != nil {
				return f.launchErr
			}
			if f.onLaunch != nil {
				go f.onLaunch(dir)
			}
			return nil
		},
		desktop: func() string { return f.desktop },
		processStart: func(pid int) (time.Time, bool) {
			if pid == testScreenPID && !f.startedAt.IsZero() {
				return f.startedAt, true
			}
			return time.Time{}, false
		},
		getenv:  func(k string) string { return f.env[k] },
		ackWait: 2 * time.Second,
		poll:    5 * time.Millisecond,
	}
}

func runScreen(t *testing.T, env screenEnv, stdin string, args ...string) map[string]any {
	t.Helper()
	var out bytes.Buffer
	if err := screenCLIWith(env, args, strings.NewReader(stdin), &out); err != nil {
		t.Fatalf("%v: %v", args, err)
	}
	var m map[string]any
	if e := json.Unmarshal(out.Bytes(), &m); e != nil {
		t.Fatalf("output is not one JSON object: %q (%v)", out.String(), e)
	}
	return m
}

func armInput(token, nonce string) string {
	return `{"v":1,"token":"` + token + `","nonce":"` + nonce + `"}`
}

// hostStatus is a status.json a running host with testScreenPID would write.
func hostStatus(started time.Time) screenHostStatus {
	return screenHostStatus{V: 1, PID: testScreenPID, StartedAt: started.UnixMilli(), Enabled: true, Listening: true, Port: 47310,
		Permissions: screenPermissions{Screen: true, Input: true}, Desktop: "active"}
}

func writeHostStatus(t *testing.T, env screenEnv, s screenHostStatus) {
	t.Helper()
	dir := filepath.Join(env.stateDir, "screen-host")
	preparePrivateDirs(t, env.stateDir, dir)
	b, _ := json.Marshal(s)
	if err := os.WriteFile(filepath.Join(dir, "status.json"), b, 0600); err != nil {
		t.Fatal(err)
	}
}

// preparePrivateDirs creates the directories as the CLI does: a plain
// MkdirAll leaves an inherited ACL on Windows, which the CLI refuses.
func preparePrivateDirs(t *testing.T, dirs ...string) {
	t.Helper()
	for _, d := range dirs {
		if err := prepareDir(d); err != nil {
			t.Fatal(err)
		}
	}
}

func ticketsLeft(env screenEnv) []string {
	var names []string
	entries, _ := os.ReadDir(filepath.Join(env.stateDir, "screen-host", "tickets"))
	for _, e := range entries {
		names = append(names, e.Name())
	}
	return names
}

type seenTicket struct {
	raw  map[string]any
	mode os.FileMode
	dir  os.FileMode
}

// ackFor plays the host: it waits for the ticket, reads it, removes it and
// writes the ack atomically.
func ackFor(ack string, seen chan<- seenTicket) func(string) {
	return func(stateDir string) {
		tickets := filepath.Join(stateDir, "screen-host", "tickets")
		p := filepath.Join(tickets, testScreenNonce+".json")
		for i := 0; i < 400; i++ {
			b, err := os.ReadFile(p)
			if err == nil {
				var raw map[string]any
				if json.Unmarshal(b, &raw) == nil {
					if seen != nil {
						info, _ := os.Stat(p)
						dinfo, _ := os.Stat(tickets)
						seen <- seenTicket{raw: raw, mode: info.Mode().Perm(), dir: dinfo.Mode().Perm()}
					}
					os.Remove(p)
					tmp := filepath.Join(tickets, "."+testScreenNonce+".ack.tmp")
					os.WriteFile(tmp, []byte(ack), 0600)
					os.Rename(tmp, filepath.Join(tickets, testScreenNonce+".ack"))
					return
				}
			}
			time.Sleep(5 * time.Millisecond)
		}
	}
}

func TestScreenStatusNothingInstalled(t *testing.T) {
	env := screenTestEnv(t, &fakeScreenOS{desktop: "none"})
	m := runScreen(t, env, "", "status", "--json")
	if m["v"] != float64(1) || m["installed"] != false || m["running"] != false || m["enabled"] != false || m["desktop"] != "none" {
		t.Fatalf("status = %v", m)
	}
	perms, _ := m["permissions"].(map[string]any)
	if perms["screen"] != false || perms["input"] != false {
		t.Fatalf("permissions = %v", m["permissions"])
	}
	if ports, ok := m["ports"].([]any); !ok || len(ports) != 0 {
		t.Fatalf("ports = %v, want []", m["ports"])
	}
	if _, err := os.Stat(env.stateDir); err == nil {
		t.Fatal("status created the state directory")
	}
}

func TestScreenStatusRunningHost(t *testing.T) {
	started := time.Now().Add(-time.Hour)
	f := &fakeScreenOS{installed: true, startedAt: started.Add(2 * time.Second)}
	env := screenTestEnv(t, f)
	s := hostStatus(started)
	s.Permissions.Input = false
	writeHostStatus(t, env, s)
	m := runScreen(t, env, "", "status", "--json")
	if m["installed"] != true || m["running"] != true || m["enabled"] != true || m["desktop"] != "active" {
		t.Fatalf("status = %v", m)
	}
	if perms := m["permissions"].(map[string]any); perms["screen"] != true || perms["input"] != false {
		t.Fatalf("permissions = %v", perms)
	}
	if ports := m["ports"].([]any); len(ports) != 1 || ports[0] != float64(47310) {
		t.Fatalf("ports = %v", ports)
	}
}

func TestScreenStatusHostLockedWins(t *testing.T) {
	started := time.Now().Add(-time.Hour)
	env := screenTestEnv(t, &fakeScreenOS{installed: true, startedAt: started})
	s := hostStatus(started)
	s.Desktop = "locked"
	writeHostStatus(t, env, s)
	if m := runScreen(t, env, "", "status", "--json"); m["desktop"] != "locked" {
		t.Fatalf("status = %v", m)
	}
}

func TestScreenStatusNotListeningHasNoPort(t *testing.T) {
	started := time.Now().Add(-time.Hour)
	env := screenTestEnv(t, &fakeScreenOS{installed: true, startedAt: started})
	s := hostStatus(started)
	s.Listening = false
	writeHostStatus(t, env, s)
	if m := runScreen(t, env, "", "status", "--json"); m["running"] != true || len(m["ports"].([]any)) != 0 {
		t.Fatalf("status = %v", m)
	}
}

func TestScreenStatusReusedPIDIsNotRunning(t *testing.T) {
	started := time.Now().Add(-time.Hour)
	// Same PID, but the process started 6 s away from startedAt: another program.
	env := screenTestEnv(t, &fakeScreenOS{installed: true, startedAt: started.Add(6 * time.Second)})
	writeHostStatus(t, env, hostStatus(started))
	m := runScreen(t, env, "", "status", "--json")
	if m["running"] != false || len(m["ports"].([]any)) != 0 {
		t.Fatalf("status = %v", m)
	}
	// The last known switch and grants are still shown.
	if m["enabled"] != true || m["permissions"].(map[string]any)["screen"] != true {
		t.Fatalf("status = %v", m)
	}
}

func TestScreenStatusDeadPIDIsNotRunning(t *testing.T) {
	env := screenTestEnv(t, &fakeScreenOS{installed: true})
	writeHostStatus(t, env, hostStatus(time.Now()))
	if m := runScreen(t, env, "", "status", "--json"); m["running"] != false {
		t.Fatalf("status = %v", m)
	}
}

func TestScreenStatusIgnoresOtherVersions(t *testing.T) {
	started := time.Now().Add(-time.Hour)
	env := screenTestEnv(t, &fakeScreenOS{installed: true, startedAt: started})
	s := hostStatus(started)
	s.V = 2
	writeHostStatus(t, env, s)
	if m := runScreen(t, env, "", "status", "--json"); m["running"] != false || m["enabled"] != false {
		t.Fatalf("status = %v", m)
	}
}

func TestScreenArmRefusesBadInput(t *testing.T) {
	cases := map[string]string{
		"empty":       "",
		"not json":    "token",
		"version":     `{"v":2,"token":"` + testScreenToken + `","nonce":"` + testScreenNonce + `"}`,
		"short token": armInput(testScreenToken[:63], testScreenNonce),
		"upper token": armInput(strings.ToUpper(testScreenToken), testScreenNonce),
		"bad nonce":   armInput(testScreenToken, "../../etc/passwd"),
		"long nonce":  armInput(testScreenToken, testScreenNonce+"00"),
		"extra field": `{"v":1,"token":"` + testScreenToken + `","nonce":"` + testScreenNonce + `","x":1}`,
		"two objects": armInput(testScreenToken, testScreenNonce) + armInput(testScreenToken, testScreenNonce),
	}
	for name, in := range cases {
		f := &fakeScreenOS{installed: true}
		env := screenTestEnv(t, f)
		m := runScreen(t, env, in, "arm", "--json")
		if m["ok"] != false || m["reason"] != "bad-request" || f.launched != 0 {
			t.Fatalf("%s: %v, launched %d", name, m, f.launched)
		}
		if left := ticketsLeft(env); len(left) != 0 {
			t.Fatalf("%s: left %v", name, left)
		}
	}
}

func TestScreenArmTokenNeverInArgv(t *testing.T) {
	env := screenTestEnv(t, &fakeScreenOS{installed: true})
	if err := screenCLIWith(env, []string{"arm", "--json", testScreenToken}, strings.NewReader(""), &bytes.Buffer{}); err == nil {
		t.Fatal("arm accepted an argument; the token comes from stdin only")
	}
}

func TestScreenArmReasonsBeforeLaunch(t *testing.T) {
	started := time.Now().Add(-time.Hour)
	off := hostStatus(started)
	off.Enabled = false
	noGrant := hostStatus(started)
	noGrant.Permissions.Screen = false
	hostLocked := hostStatus(started)
	hostLocked.Desktop = "locked"
	cases := []struct {
		name      string
		installed bool
		desktop   string
		running   bool
		host      *screenHostStatus
		reason    string
	}{
		{"not installed", false, "active", false, nil, "not-installed"},
		{"switched off, host stopped", true, "active", false, &off, "host-off"},
		{"switched off, host running", true, "active", true, &off, "host-off"},
		{"nobody signed in", true, "none", false, nil, "no-desktop"},
		{"console locked", true, "locked", false, nil, "locked"},
		{"host saw lock", true, "active", true, &hostLocked, "locked"},
		{"no screen grant", true, "active", true, &noGrant, "permission-missing"},
	}
	for _, c := range cases {
		f := &fakeScreenOS{installed: c.installed, desktop: c.desktop}
		if c.running {
			f.startedAt = started
		}
		env := screenTestEnv(t, f)
		if c.host != nil {
			writeHostStatus(t, env, *c.host)
		}
		m := runScreen(t, env, armInput(testScreenToken, testScreenNonce), "arm", "--json")
		if m["ok"] != false || m["reason"] != c.reason || f.launched != 0 {
			t.Fatalf("%s: %v, launched %d", c.name, m, f.launched)
		}
		if left := ticketsLeft(env); len(left) != 0 {
			t.Fatalf("%s: left %v", c.name, left)
		}
	}
}

func TestScreenArmStoppedHostGrantsAreRechecked(t *testing.T) {
	// A stopped host's last grants are not trusted: the user may have granted
	// since. The host answers for itself after the launch.
	s := hostStatus(time.Now())
	s.Permissions.Screen = false
	f := &fakeScreenOS{installed: true}
	f.onLaunch = ackFor(`{"v":1,"ok":true}`, nil)
	env := screenTestEnv(t, f)
	writeHostStatus(t, env, s)
	if m := runScreen(t, env, armInput(testScreenToken, testScreenNonce), "arm", "--json"); m["ok"] != true || f.launched != 1 {
		t.Fatalf("arm = %v, launched %d", m, f.launched)
	}
}

func TestScreenArmWritesPrivateTicketAndWaitsForAck(t *testing.T) {
	seen := make(chan seenTicket, 1)
	f := &fakeScreenOS{installed: true}
	f.onLaunch = ackFor(`{"v":1,"ok":true}`, seen)
	env := screenTestEnv(t, f)
	m := runScreen(t, env, armInput(testScreenToken, testScreenNonce), "arm", "--json")
	if m["ok"] != true || len(m) != 1 || f.launched != 1 {
		t.Fatalf("arm = %v, launched %d", m, f.launched)
	}
	tk := <-seen
	if len(tk.raw) != 3 || tk.raw["v"] != float64(1) || tk.raw["token"] != testScreenToken || tk.raw["nonce"] != testScreenNonce {
		t.Fatalf("ticket = %v", tk.raw)
	}
	if runtime.GOOS != "windows" && (tk.mode != 0600 || tk.dir != 0700) {
		t.Fatalf("ticket mode = %v, dir mode = %v", tk.mode, tk.dir)
	}
	if left := ticketsLeft(env); len(left) != 0 {
		t.Fatalf("ack not cleaned up: %v", left)
	}
}

func TestScreenArmPassesHostRefusal(t *testing.T) {
	for _, reason := range []string{"host-off", "permission-missing", "locked"} {
		f := &fakeScreenOS{installed: true}
		f.onLaunch = ackFor(`{"v":1,"ok":false,"reason":"`+reason+`"}`, nil)
		env := screenTestEnv(t, f)
		if m := runScreen(t, env, armInput(testScreenToken, testScreenNonce), "arm", "--json"); m["ok"] != false || m["reason"] != reason {
			t.Fatalf("arm = %v", m)
		}
		if left := ticketsLeft(env); len(left) != 0 {
			t.Fatalf("left %v", left)
		}
	}
}

func TestScreenArmUnknownHostAnswerIsHostOff(t *testing.T) {
	for _, ack := range []string{`{"v":1,"ok":false,"reason":"<script>"}`, `{"v":2,"ok":true}`, `garbage`} {
		f := &fakeScreenOS{installed: true}
		f.onLaunch = ackFor(ack, nil)
		env := screenTestEnv(t, f)
		if m := runScreen(t, env, armInput(testScreenToken, testScreenNonce), "arm", "--json"); m["ok"] != false || m["reason"] != "host-off" {
			t.Fatalf("%s: arm = %v", ack, m)
		}
	}
}

func TestScreenArmTimeoutRemovesTicket(t *testing.T) {
	f := &fakeScreenOS{installed: true}
	env := screenTestEnv(t, f)
	env.ackWait = 50 * time.Millisecond
	start := time.Now()
	m := runScreen(t, env, armInput(testScreenToken, testScreenNonce), "arm", "--json")
	if m["ok"] != false || m["reason"] != "timeout" {
		t.Fatalf("arm = %v", m)
	}
	if time.Since(start) > time.Second {
		t.Fatalf("waited %v", time.Since(start))
	}
	if left := ticketsLeft(env); len(left) != 0 {
		t.Fatalf("ticket left after timeout: %v", left)
	}
}

func TestScreenArmDefaultWaitIsFiveSeconds(t *testing.T) {
	if defaultScreenEnv("/tmp/x").ackWait != 5*time.Second {
		t.Fatal("ack wait is not 5 s")
	}
}

func TestScreenArmLaunchFailure(t *testing.T) {
	f := &fakeScreenOS{installed: true, launchErr: errors.New("boom")}
	env := screenTestEnv(t, f)
	if m := runScreen(t, env, armInput(testScreenToken, testScreenNonce), "arm", "--json"); m["ok"] != false || m["reason"] != "host-off" {
		t.Fatalf("arm = %v", m)
	}
	if left := ticketsLeft(env); len(left) != 0 {
		t.Fatalf("ticket left after launch failure: %v", left)
	}
}

func TestScreenArmRefusesReusedNonce(t *testing.T) {
	f := &fakeScreenOS{installed: true}
	env := screenTestEnv(t, f)
	tickets := filepath.Join(env.stateDir, "screen-host", "tickets")
	preparePrivateDirs(t, env.stateDir, filepath.Dir(tickets), tickets)
	os.WriteFile(filepath.Join(tickets, testScreenNonce+".json"), []byte("{}"), 0600)
	m := runScreen(t, env, armInput(testScreenToken, testScreenNonce), "arm", "--json")
	if m["ok"] != false || m["reason"] != "bad-request" || f.launched != 0 {
		t.Fatalf("arm = %v, launched %d", m, f.launched)
	}
	// The other caller's ticket is not ours to remove.
	if _, err := os.Stat(filepath.Join(tickets, testScreenNonce+".json")); err != nil {
		t.Fatal("removed a ticket it did not write")
	}
}

func TestScreenUsage(t *testing.T) {
	env := screenTestEnv(t, &fakeScreenOS{})
	for _, args := range [][]string{nil, {"status"}, {"arm"}, {"nope", "--json"}, {"status", "--json", "x"}} {
		if err := screenCLIWith(env, args, strings.NewReader(""), &bytes.Buffer{}); err == nil {
			t.Fatalf("%v accepted", args)
		}
	}
}

func TestScreenProcessStartOfSelf(t *testing.T) {
	if runtime.GOOS != "darwin" && runtime.GOOS != "linux" && runtime.GOOS != "windows" {
		t.Skip("no process start time on this OS")
	}
	started, ok := screenProcessStart(os.Getpid())
	if !ok {
		t.Fatal("no start time for this process")
	}
	if d := time.Since(started); d < 0 || d > 10*time.Minute {
		t.Fatalf("start time %v is %v ago", started, d)
	}
	if _, ok := screenProcessStart(0x7ffffff0); ok {
		t.Fatal("start time for a process that does not exist")
	}
}

// A state directory reached through a symlink (macOS: /var -> /private/var)
// is resolved before the private-directory checks, which then run on the
// real path.
func TestScreenArmThroughSymlinkedStateDir(t *testing.T) {
	if runtime.GOOS == "windows" {
		t.Skip("symlinks need privileges on Windows")
	}
	real := privateTemp(t)
	link := filepath.Join(privateTemp(t), "link")
	if err := os.Symlink(real, link); err != nil {
		t.Fatal(err)
	}
	f := &fakeScreenOS{installed: true}
	host := ackFor(`{"v":1,"ok":true}`, nil)
	f.onLaunch = func(string) { host(filepath.Join(link, "state")) }
	env := screenTestEnv(t, f)
	env.stateDir = filepath.Join(link, "state")
	// The fake host watches the path the CLI was given; through the link it
	// is the same directory.
	m := runScreen(t, env, armInput(testScreenToken, testScreenNonce), "arm", "--json")
	if m["ok"] != true {
		t.Fatalf("arm through a symlinked state dir = %v", m)
	}
	if _, err := os.Stat(filepath.Join(real, "state", "screen-host", "tickets")); err != nil {
		t.Fatal("tickets not under the resolved directory")
	}
}

// A state directory that is still unsafe says so instead of host-off.
func TestScreenArmUnsafeStateDirSaysStateDir(t *testing.T) {
	if runtime.GOOS == "windows" {
		t.Skip("POSIX permissions")
	}
	state := filepath.Join(privateTemp(t), "state")
	if err := os.Mkdir(state, 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.Chmod(state, 0755); err != nil { // readable by others
		t.Fatal(err)
	}
	f := &fakeScreenOS{installed: true}
	env := screenTestEnv(t, f)
	env.stateDir = state
	m := runScreen(t, env, armInput(testScreenToken, testScreenNonce), "arm", "--json")
	if m["ok"] != false || m["reason"] != "state-dir" || f.launched != 0 {
		t.Fatalf("arm = %v, launched %d", m, f.launched)
	}
}
