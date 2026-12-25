package channels

import (
	"context"
	"errors"
	"io"
	"net"
	"net/http"
	"net/netip"
	"net/url"
	"strings"
	"time"
)

var errBlocked = errors.New("channel_blocked_host")
var cgnat = netip.MustParsePrefix("100.64.0.0/10")
var zeroNet = netip.MustParsePrefix("0.0.0.0/8")

func allowedAddress(ip netip.Addr, local, plain bool) bool {
	ip = ip.Unmap()
	if !ip.IsValid() || ip.IsLinkLocalUnicast() || ip.IsLinkLocalMulticast() || ip.IsMulticast() || ip.IsUnspecified() || zeroNet.Contains(ip) {
		return false
	}
	private := ip.IsPrivate() || ip.IsLoopback() || cgnat.Contains(ip)
	if private {
		return local
	}
	return ip.IsGlobalUnicast() && !plain
}

func validateURL(raw string, local bool) (*url.URL, error) {
	u, err := url.Parse(raw)
	if err != nil || u.Hostname() == "" || u.User != nil || u.Fragment != "" || (u.Scheme != "https" && !(local && u.Scheme == "http")) {
		return nil, errBlocked
	}
	host := strings.TrimSuffix(strings.ToLower(u.Hostname()), ".")
	if host == "notify.potafree.net" {
		return nil, errBlocked
	}
	if ip, err := netip.ParseAddr(host); err == nil && !allowedAddress(ip, local, u.Scheme == "http") {
		return nil, errBlocked
	}
	return u, nil
}

// Resolve once, validate every address, then connect to a numeric address.
// No proxy or redirects: both would bypass destination policy.
func guardedDial(local, plain bool) func(context.Context, string, string) (net.Conn, error) {
	return func(ctx context.Context, network, address string) (net.Conn, error) {
		host, port, err := net.SplitHostPort(address)
		if err != nil {
			return nil, errBlocked
		}
		ips, err := net.DefaultResolver.LookupNetIP(ctx, "ip", host)
		if err != nil {
			return nil, err
		}
		if len(ips) == 0 {
			return nil, errBlocked
		}
		for _, ip := range ips {
			if !allowedAddress(ip, local, plain) {
				return nil, errBlocked
			}
		}
		dialer := net.Dialer{Timeout: 5 * time.Second}
		var last error
		for _, ip := range ips {
			conn, err := dialer.DialContext(ctx, network, net.JoinHostPort(ip.String(), port))
			if err == nil {
				return conn, nil
			}
			last = err
		}
		return nil, last
	}
}

func Send(ctx context.Context, c ChannelConfig, event Event) string {
	// The request is prepared before creating the transport so the actual
	// resolved URL, including env references, defines the HTTP policy.
	req, err := request(ctx, c, event)
	if err != nil {
		return err.Error()
	}
	tr := &http.Transport{DialContext: guardedDial(c.AllowInsecureHTTP, req.URL.Scheme == "http"), DisableKeepAlives: true}
	defer tr.CloseIdleConnections()
	client := &http.Client{Transport: tr, Timeout: 5 * time.Second, CheckRedirect: func(*http.Request, []*http.Request) error { return errBlocked }}
	return execute(client, req, c.Type)
}

func doRequest(ctx context.Context, client *http.Client, c ChannelConfig, event Event) string {
	req, err := request(ctx, c, event)
	if err != nil {
		return err.Error()
	}
	return execute(client, req, c.Type)
}

func execute(client *http.Client, req *http.Request, kind string) string {
	resp, err := client.Do(req)
	if err != nil {
		if errors.Is(err, errBlocked) {
			return "channel_blocked_host"
		}
		var timeout net.Error
		if errors.Is(err, context.DeadlineExceeded) || (errors.As(err, &timeout) && timeout.Timeout()) {
			return "channel_timeout"
		}
		return "channel_network_error"
	}
	defer resp.Body.Close()
	if resp.StatusCode >= 400 && resp.StatusCode < 500 {
		return "channel_http_4xx"
	}
	if resp.StatusCode >= 500 {
		return "channel_http_5xx"
	}
	if resp.StatusCode < 200 || resp.StatusCode >= 300 {
		return "channel_network_error"
	}
	body, err := io.ReadAll(io.LimitReader(resp.Body, 8193))
	if err != nil || len(body) > 8192 {
		return "channel_network_error"
	}
	if !providerAccepted(kind, body) {
		return "channel_invalid_response"
	}
	return "channel_sent"
}
