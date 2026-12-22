package main

import (
	"encoding/json"
	"os"
	"path/filepath"
	"testing"
	"time"
)

// armWithSSH arms through a fake host that writes the given status first
// (udp: whether it speaks UDP media) and returns the ticket it read.
func armWithSSH(t *testing.T, env map[string]string, udpHost bool, config string) map[string]any {
	t.Helper()
	seen := make(chan seenTicket, 1)
	started := time.Now().Add(-time.Hour)
	f := &fakeScreenOS{installed: true, startedAt: started, env: env}
	f.onLaunch = ackFor(`{"v":1,"ok":true}`, seen)
	e := screenTestEnv(t, f)
	s := hostStatus(started)
	if udpHost {
		s.UDP = 1
	}
	writeHostStatus(t, e, s)
	if config != "" {
		if err := os.WriteFile(filepath.Join(e.stateDir, "screen-host", "config.json"), []byte(config), 0600); err != nil {
			t.Fatal(err)
		}
	}
	if m := runScreen(t, e, armInput(testScreenToken, testScreenNonce), "arm", "--json"); m["ok"] != true {
		t.Fatalf("arm = %v", m)
	}
	select {
	case tk := <-seen:
		return tk.raw
	case <-time.After(5 * time.Second):
		t.Fatal("no ticket")
	}
	return nil
}

func sshConn(server string) map[string]string {
	return map[string]string{"SSH_CONNECTION": "198.51.100.9 50022 " + server + " 22"}
}

func TestScreenArmBindIPFromSSHConnection(t *testing.T) {
	for _, ip := range []string{"192.0.2.25", "2001:db8::5", "203.0.113.42", "2001:db8:1::42"} {
		raw := armWithSSH(t, sshConn(ip), true, "")
		if raw["bindIp"] != ip || len(raw) != 4 {
			t.Fatalf("%s: ticket = %v", ip, raw)
		}
	}
}

// L1-7 case 2: sshd accepted the session on loopback (frp, cloudflared,
// ngrok, autossh -R): UDP cannot follow, so the ticket has no bindIp and
// the host binds nothing.
func TestScreenArmLoopbackSSHConnectionSkipsUDP(t *testing.T) {
	for _, ip := range []string{"127.0.0.1", "::1", "127.0.0.53", "::ffff:127.0.0.1"} {
		raw := armWithSSH(t, sshConn(ip), true, "")
		if _, ok := raw["bindIp"]; ok || len(raw) != 3 {
			t.Fatalf("%s: ticket = %v", ip, raw)
		}
	}
	// Test mode only: loopback UDP for local end-to-end runs.
	env := sshConn("127.0.0.1")
	env["SHS_ALLOW_LOOPBACK_UDP"] = "1"
	if raw := armWithSSH(t, env, true, ""); raw["bindIp"] != "127.0.0.1" {
		t.Fatalf("test mode: ticket = %v", raw)
	}
}

func TestScreenArmIgnoresBadSSHConnection(t *testing.T) {
	for _, v := range []string{"", "198.51.100.9 50022", "198.51.100.9 50022 example.invalid 22",
		"198.51.100.9 50022 fe80::1%en0 22", "198.51.100.9 50022 0.0.0.0 22", "198.51.100.9 50022 :: 22",
		"a b c d e", "198.51.100.9 50022 192.0.2.300 22", "198.51.100.9 50022 224.0.0.1 22"} {
		raw := armWithSSH(t, map[string]string{"SSH_CONNECTION": v}, true, "")
		if _, ok := raw["bindIp"]; ok {
			t.Fatalf("%q: ticket = %v", v, raw)
		}
	}
	// Not over SSH at all.
	if raw := armWithSSH(t, nil, true, ""); len(raw) != 3 {
		t.Fatalf("no SSH: ticket = %v", raw)
	}
}

// A host that does not say it speaks UDP media (an older Hook App) refuses
// any ticket key it does not know, so it gets the old ticket.
func TestScreenArmOldHostGetsTheOldTicket(t *testing.T) {
	raw := armWithSSH(t, sshConn("192.0.2.25"), false, `{"udpPorts":[47320,47329]}`)
	if len(raw) != 3 {
		t.Fatalf("ticket = %v", raw)
	}
}

func TestScreenArmUDPPortRangeFromConfig(t *testing.T) {
	raw := armWithSSH(t, sshConn("192.0.2.25"), true, `{"udpPorts":[47320,47329]}`)
	if raw["bindIp"] != "192.0.2.25" || raw["udpPortMin"] != float64(47320) || raw["udpPortMax"] != float64(47329) {
		t.Fatalf("ticket = %v", raw)
	}
	// A bad range is ignored (ephemeral port), the address still goes.
	for _, c := range []string{`{"udpPorts":[47329,47320]}`, `{"udpPorts":[0,10]}`, `{"udpPorts":[1,70000]}`,
		`{"udpPorts":[47320]}`, `{"udpPorts":"47320"}`, `not json`, `{"udpPorts":[1024,9999]}`} {
		raw := armWithSSH(t, sshConn("192.0.2.25"), true, c)
		if raw["bindIp"] != "192.0.2.25" || raw["udpPortMin"] != nil || raw["udpPortMax"] != nil {
			t.Fatalf("%s: ticket = %v", c, raw)
		}
	}
}

func TestScreenUDPBindIP(t *testing.T) {
	cases := map[string]string{
		"198.51.100.9 50022 192.0.2.25 22":  "192.0.2.25",
		"198.51.100.9 50022 2001:DB8::5 22": "2001:db8::5", // canonical text
		"198.51.100.9 50022 ::1 22":         "",
		"198.51.100.9 50022 127.0.0.1 22":   "",
		"":                                  "",
	}
	for in, want := range cases {
		if got := screenUDPBindIP(in, false); got != want {
			t.Errorf("screenUDPBindIP(%q) = %q, want %q", in, got, want)
		}
	}
	if got := screenUDPBindIP("198.51.100.9 50022 ::1 22", true); got != "::1" {
		t.Errorf("loopback allowed: %q", got)
	}
}

func TestScreenHostStatusUDPField(t *testing.T) {
	var s screenHostStatus
	if err := json.Unmarshal([]byte(`{"v":1,"udp":1}`), &s); err != nil || s.UDP != 1 {
		t.Fatalf("status = %+v, %v", s, err)
	}
}
