package main

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"sync/atomic"
	"testing"
	"time"

	"net.potafree/shinphony/hook/internal/channels"
	"net.potafree/shinphony/hook/internal/notifier"
)

func TestFreshProfiles(t *testing.T) {
	manager := notifier.Manager{Directory: filepath.Join(privateTemp(t), "absent")}
	profiles, err := manager.Profiles()
	if err != nil || len(profiles) != 0 {
		t.Fatal("fresh machine should have zero profiles", err)
	}
}

func TestChannelFormatting(t *testing.T) {
	event := localChannelEvent(Event{ID: "one", Status: "attention"}, &eventDetails{Title: `<hc from="peer-a">Review please</hc>`, Body: "\x1b[31mHello\x1b[0m"}, time.Now())
	if strings.Contains(event.Title, "<hc") || !strings.Contains(event.Title, "Review please") || strings.Contains(event.Body, "\x1b") {
		t.Fatal("unsafe display")
	}
}

func TestLocalRelayPolicyPersists(t *testing.T) {
	dir := privateTemp(t)
	cfg := channels.Config{Version: 1, RelayEnabled: false}
	if err := saveChannels(dir, cfg); err != nil {
		t.Fatal(err)
	}
	if readChannels(dir).RelayEnabled {
		t.Fatal("relay enabled")
	}
	if err := os.Remove(filepath.Join(dir, "channels.json")); err != nil {
		t.Fatal(err)
	}
	if readChannels(dir).RelayEnabled {
		t.Fatal("missing channel file re-enabled relay")
	}
}

func TestDailyCapClassification(t *testing.T) {
	now := time.Date(2026, 1, 1, 12, 0, 0, 0, time.UTC)
	data := []byte(`{"error":"free_daily_limit","resetsAt":1767312000000}`)
	if at := dailyReset(data, now); !at.Equal(time.Date(2026, 1, 2, 0, 0, 0, 0, time.UTC)) {
		t.Fatal("daily reset not recognized", at)
	}
	for _, invalid := range []string{`{"error":"free_daily_limit"}`, `{"error":"rate_limit","resetsAt":1767312000000}`, `{"error":"free_daily_limit","resetsAt":1}`} {
		if !dailyReset([]byte(invalid), now).IsZero() {
			t.Fatal("invalid reset accepted")
		}
	}
}

func TestLocalSetupOptIn(t *testing.T) {
	if !(setupRequest{ID: "one", Agent: "auto", LocalOnly: true}).valid() {
		t.Fatal("local-only setup rejected")
	}
	if (setupRequest{ID: "one", Agent: "auto"}).valid() {
		t.Fatal("unpaired setup lacked explicit opt-in")
	}
}

func TestChannelSkill(t *testing.T) {
	raw, err := os.ReadFile("skills/shinphony-notify-channels/SKILL.md")
	if err != nil {
		t.Fatal(err)
	}
	for _, text := range []string{"name: shinphony-notify-channels", "description:", "channel test", "--direct", "--local-only", "fallback_on_429", "env:", "LaunchAgent", "systemd"} {
		if !strings.Contains(string(raw), text) {
			t.Errorf("skill missing %s", text)
		}
	}
}

func TestDailyCapProbe(t *testing.T) {
	var caps dailyCaps
	at := time.Now()
	until := at.Add(time.Hour)
	first := credentialGeneration(credential{Lane: "sandbox", Host: "one", Token: "sample-first"})
	second := credentialGeneration(credential{Lane: "production", Host: "one", Token: "sample-second"})
	caps.note("phone", first, at, until)
	if !caps.blocked("phone", first, at.Add(time.Minute), true) {
		t.Fatal("new event bypassed cache too soon")
	}
	if !caps.blocked("phone", first, at.Add(15*time.Minute), false) {
		t.Fatal("retry consumed the probe")
	}
	if caps.blocked("phone", first, at.Add(15*time.Minute), true) || !caps.blocked("phone", first, at.Add(15*time.Minute), true) {
		t.Fatal("probe was not exclusive")
	}
	if caps.blocked("phone", second, at.Add(16*time.Minute), true) {
		t.Fatal("new generation inherited cap")
	}
}

func TestDaemonLocalChannels(t *testing.T) {
	for _, tc := range []struct {
		name, mode    string
		paired, relay bool
	}{
		{"fresh-always", "always", false, true},
		{"fresh-only", "only", false, true},
		{"paired-host-disabled", "always", true, false},
		{"paired-only", "only", true, true},
	} {
		t.Run(tc.name, func(t *testing.T) {
			home := privateTemp(t)
			t.Setenv("HOME", home)
			t.Setenv("USERPROFILE", home)
			t.Setenv("CODEX_HOME", filepath.Join(home, "codex"))
			t.Setenv("CLAUDE_CONFIG_DIR", filepath.Join(home, "claude"))
			t.Setenv("DSH_HOME", filepath.Join(home, "dsh"))
			t.Setenv("HC_SOCKET", "")
			t.Setenv("XDG_STATE_HOME", "")
			dir, creds := filepath.Join(home, "state"), filepath.Join(home, "credentials")
			if err := prepareDir(dir); err != nil {
				t.Fatal(err)
			}
			if tc.paired {
				if err := prepareDir(creds); err != nil {
					t.Fatal(err)
				}
				if err := os.WriteFile(filepath.Join(creds, "phone.json"), e2eCredentialBody(t, false), 0600); err != nil {
					t.Fatal(err)
				}
			}
			var local, official atomic.Int32
			channel := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
				local.Add(1)
				w.WriteHeader(204)
			}))
			defer channel.Close()
			relay := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
				official.Add(1)
				w.Write([]byte(`{"accepted":true}`))
			}))
			defer relay.Close()
			prior, priorInv := deliveryRelayBase, inventoryRelayBase
			deliveryRelayBase = relay.URL
			// Event-level only does not disable the independent inventory publisher.
			if !tc.relay {
				inventoryRelayBase = relay.URL
			}
			defer func() { deliveryRelayBase, inventoryRelayBase = prior, priorInv }()
			cfg := channels.Config{Version: 1, RelayEnabled: tc.relay, Channels: []channels.ChannelConfig{{Name: "test", Type: "webhook", Mode: tc.mode, Enabled: true, URL: channel.URL, AllowInsecureHTTP: true}}}
			if err := saveChannels(dir, cfg); err != nil {
				t.Fatal(err)
			}
			// Pending rows predate the setting change and must also be gated.
			if !tc.relay {
				q, err := openQueue(filepath.Join(dir, "state.db"))
				if err != nil {
					t.Fatal(err)
				}
				if _, err = q.enqueue(Event{"phone", "old", "completed"}, time.Now().Unix()); err != nil {
					t.Fatal(err)
				}
				q.db.Close()
			}
			ctx, cancel := context.WithCancel(context.Background())
			done := make(chan error, 1)
			go func() { done <- serve(ctx, dir, deliver(creds, relay.Client()), creds) }()
			defer func() {
				cancel()
				if err := <-done; err != nil {
					t.Error(err)
				}
			}()
			client, closeClient := channelClient(dir)
			defer closeClient()
			deadline := time.Now().Add(10 * time.Second)
			for {
				resp, err := client.Get("http://local/v1/status")
				if err == nil {
					resp.Body.Close()
					break
				}
				if time.Now().After(deadline) {
					t.Fatal("daemon unavailable", err)
				}
				time.Sleep(20 * time.Millisecond)
			}
			var output bytes.Buffer
			if rc := notifyCLI(dir, []string{"--strict", "Backup done"}, strings.NewReader(""), &output); rc != 0 {
				t.Fatal(rc, output.String())
			}
			if err := testChannelCLI(dir, "test", false, &output); err != nil {
				t.Fatal(err)
			}
			if local.Load() != 2 {
				t.Fatal("local test count", local.Load())
			}
			// Daemon-side testing resolves credentials and rejects arbitrary URLs.
			if err := channelCLI(dir, []string{"add", "missing-env", "--type", "webhook", "--secret-env", "url=CHANNEL_TEST_MISSING"}, &output); err != nil {
				t.Fatal(err)
			}
			t.Setenv("CHANNEL_TEST_MISSING", "")
			if err := testChannelCLI(dir, "missing-env", false, &output); err == nil || err.Error() != "channel_missing_env" {
				t.Fatal("daemon environment test", err)
			}
			resp, err := client.Post("http://local/v1/channels/test", "application/json", strings.NewReader(`{"name":"test","url":"https://example.invalid"}`))
			if err != nil {
				t.Fatal(err)
			}
			resp.Body.Close()
			if resp.StatusCode != 400 {
				t.Fatal("arbitrary target accepted")
			}
			if err := channelCLI(dir, []string{"remove", "missing-env"}, &output); err != nil {
				t.Fatal(err)
			}
			if tc.name == "fresh-always" {
				// Local setup via the IPC opt-in installs an actual agent hook
				// using the sandboxed test home, without a pairing directory.
				j := setupRequest{ID: "local-setup", Agent: "claude", LocalOnly: true}
				raw, _ := json.Marshal(j)
				resp, err := client.Post("http://local/v1/setup", "application/json", bytes.NewReader(raw))
				if err != nil {
					t.Fatal(err)
				}
				resp.Body.Close()
				if resp.StatusCode != 200 {
					t.Fatal("local setup rejected", resp.StatusCode)
				}
				deadline := time.Now().Add(5 * time.Second)
				for {
					resp, err = client.Get("http://local/v1/setup/local-setup")
					if err != nil {
						t.Fatal(err)
					}
					var job setupResult
					json.NewDecoder(resp.Body).Decode(&job)
					resp.Body.Close()
					if job.State == "succeeded" {
						break
					}
					if job.State == "failed" || time.Now().After(deadline) {
						t.Fatal(job)
					}
					time.Sleep(20 * time.Millisecond)
				}
				raw, err = os.ReadFile(filepath.Join(home, "claude", "settings.json"))
				if err != nil || !strings.Contains(string(raw), managedPrefix) {
					t.Fatal("hook not installed", err)
				}
				if readChannels(dir).RelayEnabled {
					t.Fatal("local setup did not disable relay")
				}
			}
			if tc.paired {
				resp, err := client.Post("http://local/v1/notify", "application/json", strings.NewReader(`{"eventId":"silent","title":"silent event","silent":true}`))
				if err != nil {
					t.Fatal(err)
				}
				resp.Body.Close()
				resp, err = client.Post("http://local/v1/events", "application/json", strings.NewReader(`{"eventId":"ipc","profile":"phone","status":"completed"}`))
				if err != nil {
					t.Fatal(err)
				}
				resp.Body.Close()
				resp, err = client.Post("http://local/v1/hooks", "application/json", strings.NewReader(`{"eventId":"legacy","status":"attention"}`))
				if err != nil {
					t.Fatal(err)
				}
				resp.Body.Close()
			}
			if !tc.relay {
				if err := os.Remove(channelsPath(dir)); err != nil {
					t.Fatal(err)
				}
				if err := reloadChannelService(dir); err != nil {
					t.Fatal(err)
				}
				resp, err := client.Post("http://local/v1/events", "application/json", strings.NewReader(`{"eventId":"missing","profile":"phone","status":"completed"}`))
				if err != nil {
					t.Fatal(err)
				}
				resp.Body.Close()
			}
			// Give the independent publisher and outbox a scheduling pass.
			if tc.paired {
				time.Sleep(2500 * time.Millisecond)
			}
			if official.Load() != 0 {
				t.Fatal("official relay received traffic", official.Load())
			}
		})
	}
}

func TestDailyCapFallbackTerminal(t *testing.T) {
	dir := privateTemp(t)
	creds := privateTemp(t)
	if err := os.WriteFile(filepath.Join(creds, "phone.json"), []byte(`{"schema":1,"lane":"sandbox","hostId":"host","hostToken":"`+strings.Repeat("a", 43)+`"}`), 0600); err != nil {
		t.Fatal(err)
	}
	var requests atomic.Int32
	client := &http.Client{Transport: roundTrip(func(r *http.Request) (*http.Response, error) {
		requests.Add(1)
		return &http.Response{StatusCode: 429, Header: make(http.Header), Body: io.NopCloser(strings.NewReader(fmt.Sprintf(`{"error":"free_daily_limit","resetsAt":%d}`, time.Now().Add(time.Hour).UnixMilli())))}, nil
	})}
	send := deliver(creds, client)
	q := testQueue(t)
	done := make(chan string, 4)
	q.channels = &channelRuntime{dir: dir, dispatcher: channels.NewDispatcher(context.Background(), func(_ context.Context, _ channels.ChannelConfig, e channels.Event) string {
		done <- e.ID
		return "channel_sent"
	}, nil)}
	defer q.channels.dispatcher.Close()
	cfg := channels.Config{Version: 1, RelayEnabled: true, Channels: []channels.ChannelConfig{{Name: "fallback", Type: "webhook", Mode: "fallback_on_429", Enabled: true, URL: "https://example.invalid"}}}
	if err := saveChannels(dir, cfg); err != nil {
		t.Fatal(err)
	}
	now := time.Now()
	for _, id := range []string{"one", "two"} {
		if _, err := q.enqueue(Event{"phone", id, "completed"}, now.Unix()); err != nil {
			t.Fatal(err)
		}
		i, err := q.next(now.Unix())
		if err != nil {
			t.Fatal(err)
		}
		if err = q.attempt(context.Background(), i, send, now); err != nil {
			t.Fatal(err)
		}
		state, code, err := q.eventState(id)
		if err != nil || state != "failed" || !strings.HasPrefix(code, "free_daily_limit") {
			t.Fatal(state, code, err)
		}
		select {
		case got := <-done:
			if got != id {
				t.Fatal(got)
			}
		case <-time.After(time.Second):
			t.Fatal("missing fallback")
		}
	}
	if requests.Load() != 1 {
		t.Fatal("cached refusal reached relay", requests.Load())
	}
}

func TestChannelCLISecrets(t *testing.T) {
	dir := privateTemp(t)
	var out bytes.Buffer
	t.Setenv("TEST_CHANNEL_URL", "https://example.invalid/sample-secret")
	if err := channelCLI(dir, []string{"add", "test", "--type", "webhook", "--secret-env", "url=TEST_CHANNEL_URL"}, &out); err != nil {
		t.Fatal(err)
	}
	if err := channelCLI(dir, []string{"list"}, &out); err != nil {
		t.Fatal(err)
	}
	if strings.Contains(out.String(), "sample-secret") || strings.Contains(out.String(), "TEST_CHANNEL_URL") || strings.Contains(out.String(), "example.invalid") {
		t.Fatal("secret appeared in output")
	}
	if err := testChannelCLI(dir, "test", false, &out); err == nil || err.Error() != "channel_service_unavailable" {
		t.Fatal(err)
	}
	if err := privatePath(channelsPath(dir), false); err != nil {
		t.Fatal(err)
	}
}

func TestChannelTraceRecords(t *testing.T) {
	dir := privateTemp(t)
	q := testQueue(t)
	q.trace = fixedTrace(time.Now())
	q.channels = newChannelRuntime(context.Background(), dir, q)
	defer q.channels.dispatcher.Close()
	cfg := channels.Config{Version: 1, RelayEnabled: false, Channels: []channels.ChannelConfig{{Name: "test", Type: "webhook", Mode: "only", Enabled: true, URL: "env:CHANNEL_TRACE_MISSING"}}}
	t.Setenv("CHANNEL_TRACE_MISSING", "")
	if err := saveChannels(dir, cfg); err != nil {
		t.Fatal(err)
	}
	id := eventID("channel", "trace")
	n, suppressed := q.routeChannels(Event{ID: id, Status: "completed"}, nil, time.Now())
	if n != 1 || !suppressed {
		t.Fatal(n, suppressed)
	}
	deadline := time.Now().Add(time.Second)
	for {
		records := q.trace.records()
		if len(records) > 0 {
			for _, record := range records {
				if problem := validateRecord(record); problem != "" {
					t.Fatal(problem)
				}
				if record.Step != "channel" || record.Reason != "channel.missing_env" || record.Data["type"] != "webhook" || len(record.Data) != 2 {
					t.Fatal("unexpected channel trace")
				}
			}
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("missing channel trace")
		}
		time.Sleep(10 * time.Millisecond)
	}
}
