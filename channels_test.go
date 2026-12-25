package main

import (
	"os"
	"path/filepath"
	"strings"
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
