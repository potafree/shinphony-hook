package main

// `screen status --json` and `screen arm --json`: the phone-facing side of the
// remote screen host that runs inside the Hook App (docs/screen-host.md).
//
// The CLI never talks to the host directly. It reads the host's status file,
// hands a one-time token over as a private ticket file, starts or wakes the
// Hook App in the user's desktop session and waits for the host's ack. The
// launch pieces are per OS: screenHostAppPath, launchScreenHost and
// screenConsoleDesktop (screen_launch_*.go); the process start time that
// guards against PID reuse is screenProcessStart (screen_proc_*.go).

import (
	"bytes"
	"encoding/json"
	"errors"
	"io"
	"os"
	"path/filepath"
	"regexp"
	"time"
)

const (
	screenHostDirName   = "screen-host"
	screenTicketDirName = "tickets"
	screenStatusName    = "status.json"
	// A host whose process started further than this from its recorded
	// startedAt is another program that got the same PID.
	screenStartSlack = 5 * time.Second
	screenInputLimit = 4096
)

var (
	screenTokenPattern = regexp.MustCompile(`^[0-9a-f]{64}$`)
	screenNoncePattern = regexp.MustCompile(`^[0-9a-f]{16}$`)
	// Reasons a host may put in its ack. Anything else reads as host-off.
	screenAckReasons = map[string]bool{"host-off": true, "permission-missing": true, "locked": true}
)

type screenPermissions struct {
	Screen bool `json:"screen"`
	Input  bool `json:"input"`
}

// screenHostStatus is <state>/screen-host/status.json, written by the host.
type screenHostStatus struct {
	V           int               `json:"v"`
	PID         int               `json:"pid"`
	StartedAt   int64             `json:"startedAt"` // unix ms
	Enabled     bool              `json:"enabled"`
	Listening   bool              `json:"listening"`
	Port        int               `json:"port"`
	Permissions screenPermissions `json:"permissions"`
	Desktop     string            `json:"desktop"`
	// Session: a phone is connected right now (the app is not replaced then).
	Session bool `json:"session"`
	// UDP: 1 when the host speaks UDP media v1 and takes a ticket's bindIp.
	UDP int `json:"udp,omitempty"`
}

// screenStatus is what `screen status --json` prints.
type screenStatus struct {
	V           int               `json:"v"`
	Installed   bool              `json:"installed"`
	Running     bool              `json:"running"`
	Enabled     bool              `json:"enabled"`
	Permissions screenPermissions `json:"permissions"`
	Desktop     string            `json:"desktop"`
	Ports       []int             `json:"ports"`
}

type screenArmResult struct {
	OK     bool   `json:"ok"`
	Reason string `json:"reason,omitempty"`
}

type screenArmInput struct {
	V     int    `json:"v"`
	Token string `json:"token"`
	Nonce string `json:"nonce"`
}

// screenEnv is everything the screen commands touch outside the state
// directory, so tests replace the OS.
type screenEnv struct {
	stateDir     string
	appPath      func() (string, bool)
	launch       func() error
	quit         func() error         // the app quits (a normal quit); nil: nothing to stop
	foreground   func() (bool, error) // the app opens in front on its permission guide; reports whether a dialog may follow
	desktop      func() string
	processStart func(pid int) (time.Time, bool)
	ackWait      time.Duration
	poll         time.Duration
	getenv       func(string) string // SSH_CONNECTION and the loopback test switch
}

func defaultScreenEnv(stateDir string) screenEnv {
	return screenEnv{
		stateDir: stateDir,
		appPath:  screenHostAppPath,
		launch:   func() error { return launchScreenHost(stateDir) },
		quit: func() error {
			sys := defaultAppSystem(stateDir)
			path, ok := sys.installed()
			if !ok {
				return nil
			}
			return sys.quit(path)
		},
		foreground:   func() (bool, error) { return launchScreenHostForeground(stateDir) },
		desktop:      screenConsoleDesktop,
		processStart: screenProcessStart,
		ackWait:      5 * time.Second,
		poll:         50 * time.Millisecond,
		getenv:       os.Getenv,
	}
}

func screenCLI(stateDir string, args []string, stdin io.Reader, stdout io.Writer) error {
	// Resolved first, so the app is started on the same path the CLI checks.
	return screenCLIWith(defaultScreenEnv(resolveStateDir(stateDir)), args, stdin, stdout)
}

// resolveStateDir follows symlinks in the state directory's path (macOS
// temp dirs live under /var -> /private/var), so the private-directory checks
// then run on the real path. A directory that does not exist yet is resolved
// through its parent.
func resolveStateDir(dir string) string {
	if r, err := filepath.EvalSymlinks(dir); err == nil {
		return r
	}
	if r, err := filepath.EvalSymlinks(filepath.Dir(dir)); err == nil {
		return filepath.Join(r, filepath.Base(dir))
	}
	return dir
}

const screenUsage = "usage: " + commandName + " screen status|arm|enable|disable|prompt-permissions --json"

func screenCLIWith(env screenEnv, args []string, stdin io.Reader, stdout io.Writer) error {
	env.stateDir = resolveStateDir(env.stateDir)
	if len(args) != 2 || args[1] != "--json" {
		return errors.New(screenUsage)
	}
	enc := json.NewEncoder(stdout)
	switch args[0] {
	case "status":
		return enc.Encode(screenReadStatus(env))
	case "arm":
		return enc.Encode(screenArm(env, stdin))
	case "enable":
		return enc.Encode(screenSetEnabled(env, true))
	case "disable":
		return enc.Encode(screenSetEnabled(env, false))
	case "prompt-permissions":
		return enc.Encode(screenPromptPermissions(env))
	}
	return errors.New(screenUsage)
}

func (env screenEnv) hostDir() string   { return filepath.Join(env.stateDir, screenHostDirName) }
func (env screenEnv) ticketDir() string { return filepath.Join(env.hostDir(), screenTicketDirName) }

// readHost returns the host's last status, and whether that host is running
// now. A missing, unreadable or other-version file is no host at all.
func (env screenEnv) readHost() (screenHostStatus, bool, bool) {
	var s screenHostStatus
	f, err := os.Open(filepath.Join(env.hostDir(), screenStatusName))
	if err != nil {
		return s, false, false
	}
	defer f.Close()
	b, err := io.ReadAll(io.LimitReader(f, 64<<10))
	if err != nil || json.Unmarshal(b, &s) != nil || s.V != 1 {
		return screenHostStatus{}, false, false
	}
	running := false
	if s.PID > 0 {
		if started, ok := env.processStart(s.PID); ok {
			d := started.Sub(time.UnixMilli(s.StartedAt))
			running = d <= screenStartSlack && d >= -screenStartSlack
		}
	}
	return s, true, running
}

func screenReadStatus(env screenEnv) screenStatus {
	_, installed := env.appPath()
	out := screenStatus{V: 1, Installed: installed, Desktop: env.desktop(), Ports: []int{}}
	host, known, running := env.readHost()
	if known {
		// The switch and grants are the host's last word, even when it stopped.
		out.Enabled = host.Enabled
		out.Permissions = host.Permissions
	}
	out.Running = running
	if running {
		if host.Listening && host.Port > 0 {
			out.Ports = []int{host.Port}
		}
		if out.Desktop != "none" && host.Desktop == "locked" {
			out.Desktop = "locked"
		}
	}
	return out
}

func screenRefused(reason string) screenArmResult { return screenArmResult{Reason: reason} }

func screenParseArm(stdin io.Reader) (screenArmInput, bool) {
	var in screenArmInput
	b, err := io.ReadAll(io.LimitReader(stdin, screenInputLimit+1))
	if err != nil || len(b) > screenInputLimit {
		return in, false
	}
	dec := json.NewDecoder(bytes.NewReader(b))
	dec.DisallowUnknownFields()
	if dec.Decode(&in) != nil || dec.More() {
		return in, false
	}
	var rest json.RawMessage
	if dec.Decode(&rest) != io.EOF {
		return in, false
	}
	return in, in.V == 1 && screenTokenPattern.MatchString(in.Token) && screenNoncePattern.MatchString(in.Nonce)
}

func screenArm(env screenEnv, stdin io.Reader) screenArmResult {
	in, ok := screenParseArm(stdin)
	if !ok {
		return screenRefused("bad-request")
	}
	if _, installed := env.appPath(); !installed {
		return screenRefused("not-installed")
	}
	host, known, running := env.readHost()
	if known && !host.Enabled {
		// The user switched it off: do not start the app just to hear that.
		return screenRefused("host-off")
	}
	switch env.desktop() {
	case "none":
		return screenRefused("no-desktop")
	case "locked":
		return screenRefused("locked")
	}
	if running {
		if host.Desktop == "locked" {
			return screenRefused("locked")
		}
		// A stopped host's grants may be out of date; it answers for itself.
		if !host.Permissions.Screen {
			return screenRefused("permission-missing")
		}
	}

	ticket := filepath.Join(env.ticketDir(), in.Nonce+".json")
	ack := filepath.Join(env.ticketDir(), in.Nonce+".ack")
	if reason := env.writeTicket(env.ticketFor(in, host, known), ticket); reason != "" {
		return screenRefused(reason)
	}
	if env.launch() != nil {
		os.Remove(ticket)
		return screenRefused("host-off")
	}
	deadline := time.Now().Add(env.ackWait)
	for {
		if b, err := screenReadAck(ack); err == nil {
			os.Remove(ack)
			os.Remove(ticket) // normally the host already took it
			return screenAckResult(b)
		}
		if !time.Now().Before(deadline) {
			os.Remove(ticket)
			return screenRefused("timeout")
		}
		time.Sleep(env.poll)
	}
}

// writeTicket writes the ticket atomically into the private tickets directory
// and returns a refusal reason, or "" when the ticket is in place.
func (env screenEnv) writeTicket(in screenTicket, ticket string) string {
	for _, d := range []string{env.stateDir, env.hostDir(), env.ticketDir()} {
		if prepareDir(d) != nil {
			return "state-dir" // not private, or not ours: say so, not host-off
		}
	}
	if _, err := os.Lstat(ticket); err == nil {
		return "bad-request" // a nonce in use is never written twice
	}
	tmp := filepath.Join(env.ticketDir(), "."+in.Nonce+".tmp")
	f, err := createPrivateFile(tmp)
	if err != nil {
		return "bad-request" // another arm with this nonce is writing it
	}
	b, _ := json.Marshal(in)
	_, err = f.Write(b)
	if e := f.Close(); err == nil {
		err = e
	}
	if err == nil {
		err = os.Rename(tmp, ticket)
	}
	if err != nil {
		os.Remove(tmp)
		return "host-off"
	}
	return ""
}

func screenReadAck(path string) ([]byte, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	return io.ReadAll(io.LimitReader(f, screenInputLimit))
}

func screenAckResult(b []byte) screenArmResult {
	var a struct {
		V      int    `json:"v"`
		OK     bool   `json:"ok"`
		Reason string `json:"reason"`
	}
	if json.Unmarshal(b, &a) != nil || a.V != 1 {
		return screenRefused("host-off")
	}
	if a.OK {
		return screenArmResult{OK: true}
	}
	if !screenAckReasons[a.Reason] {
		return screenRefused("host-off")
	}
	return screenRefused(a.Reason)
}
