package main

import (
	"bytes"
	"context"
	"encoding/json"
	"io"
	"net/http"
	"time"
)

// agentEventsHandler is POST /v1/agent-events: decide, capture the tap route,
// enqueue for every pairing. Its collaborators are fields so the event-pipeline
// harness (pipeline_test.go) drives this exact code with a fixed clock, a fake
// hc core and a fake tmux.
type agentEventsHandler struct {
	dir           string
	q             *queue
	turns         *tracker
	profiles      func() ([]string, error)
	now           func() time.Time
	wake          func()
	wakeInventory func()
	// steps watches agy's open tool steps for a permission prompt
	// (agy_steps.go); nil: no watching (tests that do not need it).
	steps *agyStepWatcher
}

func (h agentEventsHandler) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	// Every return below leaves a trace record with its reason (H1). The trace
	// is collected here and stored at the end; it never changes an answer (H2).
	at := h.now()
	tr := &eventTrace{store: h.q.trace}
	event := ""
	var raw []byte
	defer func() { tr.flush(event, raw, at) }()
	r.Body = http.MaxBytesReader(w, r.Body, 4096)
	raw, readErr := io.ReadAll(r.Body)
	d := json.NewDecoder(bytes.NewReader(raw))
	d.DisallowUnknownFields()
	var e agentEvent
	if readErr != nil || d.Decode(&e) != nil || d.Decode(new(any)) != io.EOF {
		tr.add(at, "input", "fail", "input.invalid_json", map[string]any{"bytes": len(raw)})
		http.Error(w, "invalid_event", 400)
		return
	}
	tr.session = e.Session
	tr.add(at, "input", "ok", "", map[string]any{"event": traceData(e)})
	// Route facts are optional join data: drop the ones that are malformed
	// instead of refusing the notification they travel with.
	before := traceData(e.Source)
	e.cleanRoute()
	if !e.valid() {
		tr.add(at, "input", "fail", "input.invalid_event", nil)
		http.Error(w, "invalid_event", 400)
		return
	}
	normalized := map[string]any{"agent": e.Agent, "kind": e.Kind, "mux": e.Mux, "source": e.Source != nil}
	switch dropped := droppedRouteFacts(before, traceData(e.Source)); {
	case e.Source == nil:
		tr.add(at, "normalized", "ok", "normalized.no_source", normalized)
	case len(dropped) > 0:
		normalized["dropped"] = dropped
		tr.add(at, "normalized", "ok", "normalized.route_facts_dropped", normalized)
	default:
		tr.add(at, "normalized", "ok", "", normalized)
	}
	// Any agent event may change the inventory — including a session
	// start or stop that never notifies. The signal is non-blocking: the
	// rebuild happens in the publisher's goroutine, three seconds later.
	h.wakeInventory()
	code, answer := h.process(r.Context(), tr, e, at)
	event = tr.event
	if code == http.StatusOK {
		json.NewEncoder(w).Encode(answer)
	} else {
		http.Error(w, answer["error"].(string), code)
	}
}

// process decides one valid event, captures its tap route and queues it for
// every pairing: the part of POST /v1/agent-events after parsing, shared with
// the events the daemon itself derives (agy_steps.go). It answers the HTTP code
// and body; tr.event is the queued event's ID.
func (h agentEventsHandler) process(ctx context.Context, tr *eventTrace, e agentEvent, at time.Time) (int, map[string]any) {
	now := at
	h.q.noteRexOwner(e, now)
	dec := h.turns.decide(e, loadSettings(h.dir), now)
	markWaiting(h.dir, e, dec)
	if h.steps != nil {
		h.steps.follow(h, e)
	}
	if dec.Status == "" {
		tr.add(at, "decision", "skip", "decision."+dec.Reason, nil)
		return http.StatusOK, map[string]any{"queued": false, "reason": dec.Reason}
	}
	tr.event = dec.ID
	tr.add(at, "decision", "ok", "", map[string]any{"status": dec.Status, "category": dec.Details.Category, "visibility": dec.Details.Visibility,
		"title": dec.Details.Title, "body": dec.Details.Body, "project": dec.Details.Project})
	// hc and Rex always; a tmux pane for questions, so tapping the notification
	// attaches to the agent's own pane and the phone can answer there.
	question := dec.Details != nil && dec.Details.Category == "question"
	switch {
	case e.Source == nil:
		tr.add(at, "route", "skip", "route.no_source", nil)
	case e.Source.HcAddress != "" || e.Source.HcSocket != "" || e.Source.RexBlock != "" || (question && e.Source.Tmux != "" && e.Source.Pane != ""):
		c, why := captureContextWhy(ctx, e.Source, dec.ID, h.dir)
		if c == nil {
			tr.add(at, "route", "fail", why, nil)
			break
		}
		c.Preview = cleanText(e.Title, 700)
		if question && dec.Details.Body != "" {
			c.Preview = cleanText(dec.Details.Title+"\n"+dec.Details.Body, 700)
		}
		changed := h.q.binaryChanged(c, now.Unix())
		if err := h.q.saveContext(c, now.Unix()); err != nil {
			tr.add(at, "route", "fail", "route.storage_unavailable", nil)
			return 503, map[string]any{"error": "context_storage_unavailable"}
		}
		data := routeTraceData(c)
		data["binaryChanged"] = changed
		tr.add(at, "route", "ok", "", data)
	default:
		tr.add(at, "route", "skip", "route.not_requested", nil)
	}
	payload, _ := json.Marshal(dec.Details)
	defer h.q.channels.guard()()
	local, suppress := h.q.routeChannels(Event{ID: dec.ID, Status: dec.Status}, dec.Details, now)
	if suppress {
		tr.add(at, "deliver", "skip", "deliver.relay_disabled", map[string]any{"destinations": local})
		return http.StatusOK, map[string]any{"queued": local > 0, "destinations": local}
	}
	h.q.profileMu.Lock()
	defer h.q.profileMu.Unlock()
	profiles, err := h.profiles()
	if err != nil && local > 0 {
		return http.StatusOK, map[string]any{"queued": true, "destinations": local}
	}
	if err != nil {
		tr.add(at, "deliver", "fail", "deliver.pairings_unavailable", nil)
		return 503, map[string]any{"error": "pairings_unavailable"}
	}
	for _, profile := range profiles {
		if _, err = h.q.enqueueAt(Event{profile, dec.ID, dec.Status}, string(payload), now); err != nil {
			tr.add(at, "deliver", "fail", "deliver.enqueue_failed", map[string]any{"code": enqueueErrorCode(err)})
			return 409, map[string]any{"error": enqueueErrorCode(err)}
		}
	}
	tr.add(at, "deliver", "ok", "deliver.queued", map[string]any{"destinations": len(profiles) + local})
	h.wake()
	return http.StatusOK, map[string]any{"queued": true, "destinations": len(profiles) + local, "visibility": dec.Details.Visibility}
}

// droppedRouteFacts names the source fields cleanRoute emptied.
func droppedRouteFacts(before, after map[string]any) []string {
	var out []string
	for _, k := range []string{"hcAddress", "hcSocket", "hcSession", "pane", "rexBlock"} {
		if before[k] != nil && after[k] == nil {
			out = append(out, k)
		}
	}
	return out
}

// deliveryCall attaches what the sender needs for one queued item: the tap
// route recorded for its event and the v2 details it was queued with.
func (q *queue) deliveryCall(call context.Context, i item, now time.Time) (context.Context, *localSnapshot) {
	c := q.contextForEventAt(i.ID, now)
	if c != nil {
		call = context.WithValue(call, taskContextKey{}, c.taskContext)
	}
	if i.Payload != "" {
		call = context.WithValue(call, agentDetailsKey{}, json.RawMessage(i.Payload))
	}
	if i.AtMS > 0 {
		call = context.WithValue(call, eventAtKey{}, i.AtMS)
	}
	return call, c
}
