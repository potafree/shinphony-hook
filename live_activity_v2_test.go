package main

import (
	"context"
	"encoding/json"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func TestLiveActivityV2HookCounts(t *testing.T) {
	dir := privateTemp(t)
	q, err := openQueue(filepath.Join(dir, "state.db"))
	if err != nil {
		t.Fatal(err)
	}
	defer q.db.Close()
	now := time.Unix(1800000000, 0)
	h := agentEventsHandler{dir: dir, q: q, turns: newTracker(), profiles: func() ([]string, error) { return []string{"phone"}, nil }, wake: func() {}}
	for i, event := range []agentEvent{
		{Agent: "pi", Session: "one", Kind: "prompt", Title: "Build"},
		{Agent: "omp", Session: "two", Kind: "approval", Title: "Allow?"},
		{Agent: "claude", Session: "three", Kind: "failure", Title: "Failed"},
		{Agent: "codex", Session: "four", Kind: "stop", Title: "Done"},
	} {
		event.Session = sessionKey(event.Agent, event.Session)
		if !event.valid() {
			t.Fatalf("valid agent rejected: %s", event.Agent)
		}
		at := now.Add(time.Duration(i) * time.Second)
		if code, result := h.process(context.Background(), &eventTrace{}, event, at); code != 200 || result["queued"] != true {
			t.Fatalf("event %d: %d %v", i, code, result)
		}
	}
	var payload string
	if err := q.db.QueryRow("SELECT payload FROM outbox ORDER BY created DESC LIMIT 1").Scan(&payload); err != nil {
		t.Fatal(err)
	}
	for _, mode := range []string{"private", "lines", "plain"} {
		credential := e2eCredentialBody(t, mode == "lines")
		if mode == "plain" {
			credential = []byte(`{"schema":1,"lane":"sandbox","hostId":"host","hostToken":"` + strings.Repeat("a", 43) + `"}`)
		}
		if err := os.WriteFile(filepath.Join(dir, "phone.json"), credential, 0600); err != nil {
			t.Fatal(err)
		}
		var got map[string]any
		client := &http.Client{Transport: roundTrip(func(r *http.Request) (*http.Response, error) {
			raw, err := io.ReadAll(r.Body)
			if err != nil || len(raw) > 4096 {
				t.Fatalf("body: %d %v", len(raw), err)
			}
			if err := json.Unmarshal(raw, &got); err != nil {
				t.Fatal(err)
			}
			return &http.Response{StatusCode: 202, Body: io.NopCloser(strings.NewReader(`{"accepted":true}`))}, nil
		})}
		call := context.WithValue(context.Background(), agentDetailsKey{}, json.RawMessage(payload))
		call = context.WithValue(call, taskContextKey{}, e2eContext())
		if r := deliver(dir, client)(call, Event{"phone", "event", "completed"}); r.Code != "accepted" {
			t.Fatal(r)
		}
		counts, ok := got["counts"].(map[string]any)
		if !ok || len(counts) != 4 || got["totalCount"] != float64(4) {
			t.Fatalf("counts missing or incorrect: %v", got)
		}
		for _, key := range []string{"working", "attention", "failed", "completed"} {
			if counts[key] != float64(1) {
				t.Fatalf("%s: %v", key, counts)
			}
		}
		if mode == "private" {
			for _, key := range []string{"session", "agent", "title", "body", "project", "lines", "items", "context"} {
				if _, ok := got[key]; ok {
					t.Fatalf("plaintext field %s", key)
				}
			}
		}
	}
}

func TestLiveActivityV2CountsExpireAndEnd(t *testing.T) {
	tr, now := newTracker(), time.Unix(1800000000, 0)
	s := settings{RateLimitPerMinute: 600}
	tr.decide(agentEvent{Agent: "pi", Session: "one", Kind: "prompt"}, s, now)
	tr.decide(agentEvent{Agent: "omp", Session: "two", Kind: "failure"}, s, now)
	d := tr.decide(agentEvent{Agent: "pi", Session: "one", Kind: "session_end"}, s, now.Add(time.Second))
	if d.Details.Counts == nil || *d.Details.TotalCount != 1 || d.Details.Counts.Failed != 1 {
		t.Fatalf("ended session still counted: %+v", d.Details)
	}
	d = tr.decide(agentEvent{Agent: "pi", Session: "three", Kind: "session_start"}, s, now.Add(2*time.Hour))
	if d.Details.Counts == nil || *d.Details.TotalCount != 0 || d.Details.Counts.total() != 0 {
		t.Fatalf("expired session still counted: %+v", d.Details)
	}
}

func TestLiveActivityV2DeliveryFitsCap(t *testing.T) {
	dir := privateTemp(t)
	counts, total := &liveActivityCounts{Working: 1}, 1
	details, err := json.Marshal(eventDetails{Category: "question", Agent: "pi", Session: strings.Repeat("a", 32),
		Title: strings.Repeat("界", 80), Body: strings.Repeat("界", 200), Project: strings.Repeat("界", 64),
		Visibility: "banner", Counts: counts, TotalCount: &total})
	if err != nil {
		t.Fatal(err)
	}
	route := e2eContext()
	route.Preview = strings.Repeat("界", 232)
	route.Title = strings.Repeat("界", 40)
	route.Session = strings.Repeat("界", 26)
	for _, lines := range []bool{false, true} {
		if err := os.WriteFile(filepath.Join(dir, "phone.json"), e2eCredentialBody(t, lines), 0600); err != nil {
			t.Fatal(err)
		}
		client := &http.Client{Transport: roundTrip(func(r *http.Request) (*http.Response, error) {
			raw, err := io.ReadAll(r.Body)
			if err != nil || len(raw) > 4096 {
				t.Fatalf("body: %d %v", len(raw), err)
			}
			var got map[string]any
			if err := json.Unmarshal(raw, &got); err != nil {
				t.Fatal(err)
			}
			if got["totalCount"] != float64(1) || got["e2e"] == nil || got["routeE2E"] == nil {
				t.Fatal("counts or sealed payload missing")
			}
			return &http.Response{StatusCode: 202, Body: io.NopCloser(strings.NewReader(`{"accepted":true}`))}, nil
		})}
		call := context.WithValue(context.Background(), agentDetailsKey{}, json.RawMessage(details))
		call = context.WithValue(call, taskContextKey{}, route)
		if r := deliver(dir, client)(call, Event{"phone", "event", "attention"}); r.Code != "accepted" {
			t.Fatal(r.Code)
		}
	}
}
