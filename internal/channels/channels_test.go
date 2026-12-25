package channels

import (
	"context"
	"crypto/hmac"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"io"
	"net/http"
	"net/http/httptest"
	"net/netip"
	"strings"
	"sync/atomic"
	"testing"
	"time"
)

func TestAdapters(t *testing.T) {
	event := Event{ID: "one", Status: "completed", Category: "task_complete", Title: "Backup done", At: time.Unix(100, 0)}
	for _, typ := range []string{"webhook", "telegram", "bark", "ntfy", "discord", "slack", "pushover"} {
		t.Run(typ, func(t *testing.T) {
			c := ChannelConfig{Name: "test", Type: typ, URL: "https://example.invalid/hook", ServerURL: "https://example.invalid/", Secret: "sample-secret", BotToken: "sample-token", ChatID: "123", TopicID: 42, DeviceKey: "sample-key", Topic: "sample-topic", AppToken: "sample-app", UserKey: "sample-user"}
			req, err := request(context.Background(), c, event)
			if err != nil {
				t.Fatal(err)
			}
			raw, err := io.ReadAll(req.Body)
			if err != nil {
				t.Fatal(err)
			}
			var data map[string]any
			if req.Method != "POST" || json.Unmarshal(raw, &data) != nil || len(data) == 0 {
				t.Fatal("invalid request")
			}
			switch typ {
			case "webhook":
				mac := hmac.New(sha256.New, []byte(c.Secret))
				mac.Write(raw)
				if req.Header.Get("X-Shinphony-Signature-256") != "sha256="+hex.EncodeToString(mac.Sum(nil)) || data["eventId"] != "one" {
					t.Fatal("signature or ID wrong")
				}
			case "telegram":
				if data["text"] != "Backup done" || data["message_thread_id"] != float64(42) {
					t.Fatal("message incorrect")
				}
			case "bark":
				if req.URL.Path != "/push" || data["device_key"] != c.DeviceKey {
					t.Fatal("Bark target incorrect")
				}
			case "ntfy":
				if req.URL.Path != "/" || data["topic"] != c.Topic || data["message"] != event.Title {
					t.Fatal("ntfy message incorrect")
				}
			case "discord":
				if !strings.Contains(string(raw), `"parse":[]`) || !strings.Contains(string(raw), event.Title) {
					t.Fatal("Discord message incorrect")
				}
			case "slack":
				if data["text"] != event.Title {
					t.Fatal("Slack message incorrect")
				}
			case "pushover":
				if data["message"] != event.Title || data["priority"] != float64(0) {
					t.Fatal("Pushover message incorrect")
				}
			}
		})
	}
}

func TestSlackEscapesMentions(t *testing.T) {
	req, err := request(context.Background(), ChannelConfig{Type: "slack", URL: "https://example.invalid"}, Event{Title: "<!channel> & <!here>"})
	if err != nil {
		t.Fatal(err)
	}
	var data map[string]any
	json.NewDecoder(req.Body).Decode(&data)
	if data["text"] != "&lt;!channel&gt; &amp; &lt;!here&gt;" {
		t.Fatal("unsafe text")
	}
}

type transportFunc func(*http.Request) (*http.Response, error)

func (f transportFunc) RoundTrip(r *http.Request) (*http.Response, error) { return f(r) }

func TestTransportErrorRedaction(t *testing.T) {
	client := &http.Client{Transport: transportFunc(func(r *http.Request) (*http.Response, error) {
		return nil, errors.New(r.URL.String())
	})}
	for _, typ := range []string{"telegram", "discord"} {
		c := ChannelConfig{Type: typ, BotToken: "sample-token", ChatID: "123", URL: "https://example.invalid/sample-token"}
		if got := doRequest(context.Background(), client, c, Event{Title: "test"}); got != "channel_network_error" {
			t.Fatal("unexpected transport result")
		}
	}
}

func TestAddressPolicy(t *testing.T) {
	for _, test := range []struct {
		ip                 string
		local, plain, want bool
	}{
		{"169.254.0.1", true, true, false}, {"fe80::1", true, false, false},
		{"::ffff:169.254.0.1", true, false, false},
		{"100.64.0.1", false, false, false}, {"100.64.0.1", true, true, true},
		{"127.0.0.1", false, false, false}, {"127.0.0.1", true, true, true},
		{"192.0.2.1", true, true, false}, {"192.0.2.1", false, false, true},
	} {
		if allowedAddress(netip.MustParseAddr(test.ip), test.local, test.plain) != test.want {
			t.Errorf("policy for %s", test.ip)
		}
	}
}

func TestConfigDefaultsAndOnlyPolicy(t *testing.T) {
	cfg, err := Decode(strings.NewReader(`{"version":1,"channels":[{"name":"test","type":"webhook","enabled":true,"mode":"only","url":"env:HOOK_URL"}]}`))
	if err != nil {
		t.Fatal(err)
	}
	event := Event{ID: "one", Status: "completed", Category: "task_started", Silent: true}
	if !cfg.RelayEnabled || !cfg.SuppressRelay(event) || cfg.Channels[0].Accepts(event, "") {
		t.Fatal("only must suppress relay before silence filter")
	}
	if _, err := Decode(strings.NewReader(`{"version":1,"channels":[{"name":"bad","type":"unknown"}]}`)); err == nil {
		t.Fatal("invalid type")
	}
}

func TestQuietHours(t *testing.T) {
	cfg, err := Decode(strings.NewReader(`{"version":1,"channels":[{"name":"test","type":"webhook","enabled":true,"mode":"always","url":"https://example.invalid","quietHours":{"start":"23:00","end":"08:00","tz":"UTC"}}]}`))
	if err != nil {
		t.Fatal(err)
	}
	event := Event{Status: "completed", At: time.Date(2026, 1, 1, 1, 0, 0, 0, time.UTC)}
	if cfg.Channels[0].Accepts(event, "") {
		t.Fatal("quiet hours ignored")
	}
	event.At = event.At.Add(12 * time.Hour)
	if !cfg.Channels[0].Accepts(event, "") {
		t.Fatal("daytime rejected")
	}
}

func TestMissingEnvironment(t *testing.T) {
	t.Setenv("CHANNEL_TEST_SECRET", "")
	c := ChannelConfig{Type: "webhook", URL: "env:CHANNEL_TEST_SECRET"}
	if _, err := request(context.Background(), c, Event{Title: "test"}); err == nil || err.Error() != "channel_missing_env" {
		t.Fatal("missing environment not reported")
	}
}

func TestDispatcherDedupAndBound(t *testing.T) {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	started := make(chan struct{}, 4)
	d := NewDispatcher(ctx, func(ctx context.Context, _ ChannelConfig, _ Event) string {
		started <- struct{}{}
		<-ctx.Done()
		return "channel_network_error"
	}, nil)
	defer d.Close()
	c := ChannelConfig{Name: "test", Type: "webhook"}
	for i := range 4 {
		d.Submit(c, Event{ID: string(rune('a' + i))})
		<-started
	}
	for i := range 128 {
		if !d.Submit(c, Event{ID: string(rune(1000 + i))}) {
			t.Fatal("queue rejected before capacity")
		}
	}
	if d.Submit(c, Event{ID: "overflow"}) {
		t.Fatal("overflow accepted")
	}
	if !d.Submit(c, Event{ID: "a"}) {
		t.Fatal("duplicate tracking lost")
	}
	if state, _ := d.State("overflow"); state != "failed" {
		t.Fatal("overflow not tracked")
	}
}

func TestGuardedDialChecksResolvedAddresses(t *testing.T) {
	dial := guardedDial(false, false)
	conn, err := dial(context.Background(), "tcp", "localhost:1")
	if conn != nil {
		conn.Close()
		t.Fatal("loopback connected without opt-in")
	}
	if !errors.Is(err, errBlocked) {
		t.Fatal("resolved loopback not blocked")
	}
}

func TestRedirectRefused(t *testing.T) {
	var received atomic.Int32
	destination := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) { received.Add(1) }))
	defer destination.Close()
	server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		http.Redirect(w, r, destination.URL, http.StatusTemporaryRedirect)
	}))
	defer server.Close()
	c := ChannelConfig{Type: "webhook", URL: server.URL, AllowInsecureHTTP: true}
	if code := Send(context.Background(), c, Event{Title: "test"}); code != "channel_blocked_host" || received.Load() != 0 {
		t.Fatal(code, received.Load())
	}
}

func TestFallbackTriggerPolicy(t *testing.T) {
	c := ChannelConfig{Enabled: true, Mode: "fallback_on_429"}
	e := Event{Status: "attention"}
	if c.Accepts(e, "") || c.Accepts(e, "rate_limited") || !c.Accepts(e, "free_daily_limit") {
		t.Fatal("fallback defaults wrong")
	}
	e.Silent = true
	if c.Accepts(e, "free_daily_limit") {
		t.Fatal("silent fallback alert")
	}
	c.IncludeSilent = true
	if !c.Accepts(e, "free_daily_limit") {
		t.Fatal("silent opt-in ignored")
	}
}

func TestReservedHeaders(t *testing.T) {
	for _, headers := range []map[string]string{
		{"Host": "example.invalid"}, {"content-type": "application/json"},
		{"x-shinphony-signature-256": "value"}, {"X-Test": "first", "x-test": "second"},
		{"X-Test": "invalid\r\nvalue"},
	} {
		c := ChannelConfig{Type: "webhook", URL: "https://example.invalid", Headers: headers}
		if _, err := request(context.Background(), c, Event{Title: "test"}); err == nil {
			t.Fatal("unsafe header accepted")
		}
	}
}
