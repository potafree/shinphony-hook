package main

import (
	"encoding/json"
	"regexp"
	"strings"
	"time"
)

// tracePush is a private push as the phone opens it: the same shape as a
// testdata/pipeline fixture push.
func tracePush(e Event, p *e2ePlaintext, live *taskContext) map[string]any {
	push := map[string]any{"eventId": e.ID, "status": e.Status, "category": p.Category, "silent": p.Visibility == "silent",
		"details": traceData(p), "liveActivityRoute": nil}
	if live != nil {
		push["liveActivityRoute"] = traceData(live)
	}
	return push
}

// plainTracePush is a plaintext push in the same shape: the details travel as
// top-level fields and the route as `context`, which the Live Activity uses too.
func plainTracePush(e Event, details json.RawMessage, c taskContext, hasContext bool) map[string]any {
	var d eventDetails
	if details != nil {
		json.Unmarshal(details, &d)
	}
	p := &e2ePlaintext{Category: d.Category, Agent: d.Agent, Session: d.Session, Title: d.Title, Body: d.Body, Project: d.Project, Visibility: d.Visibility}
	var live *taskContext
	if hasContext {
		route := c
		route.Preview = ""
		p.Route, p.Lines, live = &route, e2ePreviewLines(c.Preview), &route
	}
	push := tracePush(e, p, live)
	if d.Visibility == "" {
		push["silent"] = false
	}
	return push
}

var relayFieldRE = regexp.MustCompile(`^(context|details|e2e|fields)\.[A-Za-z0-9_]{1,40}$`)

// readRelayAnswer reads the relay's JSON answer: {accepted, duplicate} or
// {error, reason}. Old relays send no reason; anything unexpected is ignored.
func readRelayAnswer(status int, data []byte) *relayAnswer {
	var body struct {
		Duplicate bool   `json:"duplicate"`
		Error     string `json:"error"`
		Reason    string `json:"reason"`
		Live      string `json:"live"`
	}
	json.Unmarshal(data, &body)
	a := &relayAnswer{Status: status, Duplicate: body.Duplicate}
	switch body.Live {
	case "took", "kept", "older_event":
		a.Live = body.Live
	}
	if identifier.MatchString(body.Error) {
		a.Error = body.Error
	}
	if relayFieldRE.MatchString(body.Reason) {
		a.Field = body.Reason
	}
	return a
}

// deliverTraceReason maps a delivery result code to the trace outcome and
// reason (trace-v1.md, step deliver).
func deliverTraceReason(r result) (outcome, reason string) {
	switch r.Code {
	case "accepted":
		return "ok", "deliver.accepted"
	case "relay_disabled", "free_daily_limit_cached", "actively_viewing", "pairing_reset", "relay_v1_silent_dropped", "rex_private_only":
		return "skip", "deliver." + r.Code
	case "free_daily_limit", "invalid_event", "credential_unavailable", "invalid_credential", "relay_v1_e2e_unsupported", "attempts_exhausted":
		return "fail", "deliver." + r.Code
	case "network_unavailable", "invalid_response":
		return "retry", "deliver." + r.Code
	}
	if strings.HasPrefix(r.Code, "http_") {
		if r.Retry {
			return "retry", "deliver.relay_unavailable"
		}
		return "fail", "deliver.relay_refused"
	}
	return "fail", "deliver.e2e_failed"
}

var relayRefusals = map[string]bool{"invalid_fields": true, "invalid_context": true, "invalid_details": true, "invalid_e2e": true,
	"e2e_too_large": true, "invalid_host_ref": true, "invalid_event": true, "unauthorized": true, "event_conflict": true, "rate_limit": true}

// traceDelivery records one send of a queued item: the delivery, the route
// trimmed for the Live Activity, and the relay's answer.
func (q *queue) traceDelivery(i item, r result, at time.Time) {
	if q.trace == nil {
		return
	}
	var d eventDetails
	json.Unmarshal([]byte(i.Payload), &d)
	rec := func(layer, step, outcome, reason string, data map[string]any) traceRecord {
		return traceRecord{V: 1, At: traceAt(at), Layer: layer, Event: i.ID, Session: d.Session, Step: step, Outcome: outcome, Reason: reason, Data: data}
	}
	var recs []traceRecord
	t := r.Trace
	if t != nil && len(t.Trimmed) > 0 {
		recs = append(recs, rec("hook", "route", "ok", "route.trimmed."+t.Trimmed[0], map[string]any{"trimmed": t.Trimmed}))
	}
	if t != nil && t.LiveDropped {
		recs = append(recs, rec("hook", "route", "fail", "route.live_route_dropped", nil))
	}
	outcome, reason := deliverTraceReason(r)
	data := map[string]any{"code": r.Code, "attempt": i.Attempts + 1}
	if i.AtMS > 0 {
		data["at"] = i.AtMS
	}
	if t != nil {
		data["pairing"] = t.Pairing
		if t.Host != "" {
			data["host"] = t.Host
		}
		if t.Push != nil {
			data["push"] = t.Push
		}
		if t.AtRefused {
			data["atRefused"] = true
		}
	}
	recs = append(recs, rec("hook", "deliver", outcome, reason, data))
	if t != nil && t.Relay != nil {
		a := t.Relay
		// The relay records name the pairing's host too, so a bundle can tell
		// which pairing's relay answered (several pairings deliver each event).
		host := func(data map[string]any) map[string]any {
			if t.Host != "" {
				data["host"] = t.Host
			}
			return data
		}
		if outcome == "ok" {
			data := host(map[string]any{"status": a.Status})
			if a.Duplicate {
				data["duplicate"] = true
			}
			why := ""
			if a.Live != "" {
				data["live"] = a.Live
			}
			if a.Live == "older_event" {
				// The relay took the event but kept the Live Activity on a newer one.
				why = "relay.live_older_event"
			}
			recs = append(recs, rec("relay", "accept", "ok", why, data))
		} else if a.Status >= 400 {
			why := "relay.other"
			switch {
			case a.Status >= 500 || a.Status == 408:
				why = "relay.unavailable"
			case a.Status == 429 && r.Code == "free_daily_limit":
				why = "relay.free_daily_limit"
			case a.Status == 429:
				why = "relay.rate_limit"
			case relayRefusals[a.Error]:
				why = "relay." + a.Error
			}
			data := host(map[string]any{"status": a.Status})
			if a.Error != "" {
				data["error"] = a.Error
			}
			if a.Field != "" {
				data["field"] = a.Field
			}
			recs = append(recs, rec("relay", "refuse", "fail", why, data))
		}
	}
	q.trace.add(recs...)
}
