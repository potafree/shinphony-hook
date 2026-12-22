package main

import (
	"encoding/json"
	"io"
	"net/netip"
	"os"
	"path/filepath"
	"strings"
)

// UDP media v1 (docs/screen-protocol.md, "UDP media"): screen arm tells the
// host which address the phone reached it on, so the host binds its media
// socket there and nowhere else.

const (
	screenConfigName = "config.json" // <state>/screen-host/config.json, written by the user
	// screenUDPPortsMax bounds a configured range: a firewall rule for a
	// handful of ports, not a scan target.
	screenUDPPortsMax = 100
)

// screenTicket is <nonce>.json. bindIp and the port range are only for a
// host whose status says "udp":1: an older host refuses unknown keys.
type screenTicket struct {
	V          int    `json:"v"`
	Token      string `json:"token"`
	Nonce      string `json:"nonce"`
	BindIP     string `json:"bindIp,omitempty"`
	UDPPortMin int    `json:"udpPortMin,omitempty"`
	UDPPortMax int    `json:"udpPortMax,omitempty"`
}

// screenUDPBindIP is the server address of SSH_CONNECTION ("client port
// server port") in canonical form, or "" when there is none to bind: not a
// literal (a name, a zone), unspecified, multicast, or loopback. Loopback
// means sshd took the session from a tunnel (frp, cloudflared, autossh -R)
// that UDP cannot follow; allowLoopback is for local test runs only.
func screenUDPBindIP(sshConnection string, allowLoopback bool) string {
	f := strings.Fields(sshConnection)
	if len(f) != 4 {
		return ""
	}
	a, err := netip.ParseAddr(f[2])
	if err != nil || a.Zone() != "" {
		return ""
	}
	a = a.Unmap()
	if a.IsUnspecified() || a.IsMulticast() || (a.IsLoopback() && !allowLoopback) {
		return ""
	}
	return a.String()
}

// screenUDPPorts is the "udpPorts":[min,max] range from config.json, or
// zeros (an ephemeral port) when there is none or it is not a sane range.
func (env screenEnv) screenUDPPorts() (int, int) {
	f, err := os.Open(filepath.Join(env.hostDir(), screenConfigName))
	if err != nil {
		return 0, 0
	}
	defer f.Close()
	b, err := io.ReadAll(io.LimitReader(f, 64<<10))
	if err != nil {
		return 0, 0
	}
	var c struct {
		UDPPorts []int `json:"udpPorts"`
	}
	if json.Unmarshal(b, &c) != nil || len(c.UDPPorts) != 2 {
		return 0, 0
	}
	lo, hi := c.UDPPorts[0], c.UDPPorts[1]
	if lo < 1024 || hi > 65535 || lo > hi || hi-lo+1 > screenUDPPortsMax {
		return 0, 0
	}
	return lo, hi
}

// ticketFor is the ticket for this arm: the UDP binding when the host speaks
// UDP media and the session came over SSH on a routable address.
func (env screenEnv) ticketFor(in screenArmInput, host screenHostStatus, known bool) screenTicket {
	t := screenTicket{V: in.V, Token: in.Token, Nonce: in.Nonce}
	if !known || host.UDP != 1 || env.getenv == nil {
		return t
	}
	t.BindIP = screenUDPBindIP(env.getenv("SSH_CONNECTION"), env.getenv("SHS_ALLOW_LOOPBACK_UDP") == "1")
	if t.BindIP != "" {
		t.UDPPortMin, t.UDPPortMax = env.screenUDPPorts()
	}
	return t
}
