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
	for _, liveLines := range []bool{false, true} {
		if err := os.WriteFile(filepath.Join(dir, "phone.json"), e2eCredentialBody(t, liveLines), 0600); err != nil {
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
		if !liveLines {
			for _, key := range []string{"session", "agent", "title", "body", "project", "lines", "items", "context"} {
				if _, ok := got[key]; ok {
					t.Fatalf("plaintext field %s", key)
				}
			}
		}
	}
}
