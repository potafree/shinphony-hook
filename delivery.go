package main

import (
	"bytes"
	"context"
	"encoding/json"
	"io"
	"net/http"
	"strconv"
	"strings"
	"time"
)

type result struct {
	Code     string
	Retry    bool
	After    time.Duration
	Fallback string
	// Trace only (trace.go): never read by the outbox.
	Trace *deliveryTrace
}

// deliveryTrace is what one send saw, for the trace: the pairing kind, the push
// as the phone opens it, the route fields trimmed for the Live Activity and the
// relay's answer.
type deliveryTrace struct {
	Pairing string
	// Host is traceHost(hostId): which pairing this send went to.
	Host        string
	Push        map[string]any
	Trimmed     []string
	LiveDropped bool
	Relay       *relayAnswer
	// AtRefused: the relay refused `at` (it predates it); the event went
	// again without it.
	AtRefused bool
}

type relayAnswer struct {
	Status    int
	Error     string
	Field     string
	Duplicate bool
	// Live is the relay's Live Activity decision: "took", "kept", or
	// "older_event" when it kept the activity on a newer event than this one
	// (it arrived late).
	Live string
}

// eventAtKey carries the event's own time (ms) to deliver, which sends it as
// `at`.
type eventAtKey struct{}

// atRefusedKey marks the resend without `at` (traced as atRefused).
type atRefusedKey struct{}
type sender func(context.Context, Event) result

// taskContextOf reads the projection any caller may have attached.
func taskContextOf(ctx context.Context) (taskContext, bool) {
	switch value := ctx.Value(taskContextKey{}).(type) {
	case taskContext:
		return value, true
	case *taskContext:
		if value != nil {
			return *value, true
		}
	case *localSnapshot:
		if value != nil {
			return value.taskContext, true
		}
	}
	return taskContext{}, false
}

type agentDetailsKey struct{}
type activityCountsRefusedKey struct{}
type credential struct {
	Schema int    `json:"schema"`
	Lane   string `json:"lane"`
	Host   string `json:"hostId"`
	Token  string `json:"hostToken"`
	// Private notifications: the phone's key. `liveActivityLines` asks for the
	// Live Activity to keep today's plaintext title and terminal lines; off (the
	// default, and the only mode an older App can mean) keeps it to state, time
	// and hostRef.
	E2E               *e2eKey `json:"e2e,omitempty"`
	LiveActivityLines bool    `json:"liveActivityLines,omitempty"`
}

var deliveryRelayBase = "https://notify.potafree.net"

func deliver(dir string, client *http.Client) sender {
	var send sender
	var caps dailyCaps
	send = func(ctx context.Context, e Event) result {
		if !e.valid() {
			return result{Code: "invalid_event"}
		}
		c, code := loadCredential(dir, e.Profile)
		if code != "" {
			return result{Code: code}
		}
		generation := credentialGeneration(c)
		attempt, _ := ctx.Value(deliveryAttemptKey{}).(int)
		if ctx.Value(dailyCheckedKey{}) != true {
			if caps.blocked(e.Profile, generation, time.Now(), attempt == 0) {
				return result{Code: "free_daily_limit_cached", Fallback: "free_daily_limit"}
			}
			ctx = context.WithValue(ctx, dailyCheckedKey{}, true)
		}
		var phonePub []byte
		if c.E2E != nil {
			phonePub, _ = e2ePublicKey(c.E2E.Pub)
		}
		prefix := ""
		switch c.Lane {
		case "sandbox":
		case "production", "testflight":
			prefix = "/" + c.Lane
		default:
			return result{Code: "invalid_credential"}
		}
		fields := map[string]any{"eventId": e.ID, "status": e.Status}
		trace := &deliveryTrace{Pairing: "plain", Host: traceHost(c.Host), AtRefused: ctx.Value(atRefusedKey{}) == true}
		snapshot, hasContext := taskContextOf(ctx)
		// v2 agent-event details are top-level fields of the relay request.
		details, hasDetails := ctx.Value(agentDetailsKey{}).(json.RawMessage)
		var d eventDetails
		if hasDetails && json.Unmarshal(details, &d) != nil {
			return result{Code: "invalid_event"}
		}
		if c.E2E == nil && hasContext && snapshot.Agent == "rex" {
			return result{Code: "rex_private_only", Trace: trace}
		}
		if c.E2E != nil {
			// Private: the text is sealed to the phone and only the routing the
			// relay needs stays readable.
			var context *taskContext
			if hasContext {
				context = &snapshot
			}
			private, sealed, err := e2eFieldsTrace(randomReader, phonePub, e2eHostRef(e.Profile), &d, context)
			if err != nil {
				if identifier.MatchString(err.Error()) {
					return result{Code: err.Error()}
				}
				return result{Code: "e2e_failed"}
			}
			trace.Pairing, trace.Trimmed, trace.LiveDropped = "private", sealed.trimmed, context != nil && sealed.live == nil
			trace.Push = tracePush(e, sealed.plain, sealed.live)
			for key, value := range private {
				fields[key] = value
			}
			if c.LiveActivityLines && !(hasContext && snapshot.Multiplexer == "rex") {
				// Opted in: today's title and terminal lines travel in the clear for
				// the Live Activity. The alert is still the sealed envelope above.
				for _, field := range []struct{ name, value string }{
					{"agent", d.Agent}, {"session", d.Session}, {"title", d.Title}, {"body", d.Body}, {"project", d.Project},
				} {
					if field.value != "" {
						fields[field.name] = field.value
					}
				}
				if hasContext {
					fields["context"] = context
				}
				fields["liveLines"] = true
				trace.Pairing = "private+lines"
			}
			delete(fields, "visibility")
		} else {
			if hasContext && snapshot.Multiplexer != "rex" {
				fields["context"] = snapshot
			}
			if hasDetails && json.Unmarshal(details, &fields) != nil {
				return result{Code: "invalid_event"}
			}
			trace.Push = plainTracePush(e, details, snapshot, hasContext)
		}
		fields["eventId"], fields["status"] = e.ID, e.Status
		at, _ := ctx.Value(eventAtKey{}).(int64)
		if at > 0 {
			fields["at"] = at
		}
		// Only the fixed numeric projection is added to a private request.
		delete(fields, "counts")
		delete(fields, "totalCount")
		if d.Counts != nil && d.TotalCount != nil && d.Counts.valid(*d.TotalCount) && ctx.Value(activityCountsRefusedKey{}) != true {
			fields["counts"], fields["totalCount"] = d.Counts, *d.TotalCount
		}
		body, _ := json.Marshal(fields)
		if len(body) > 4096 && fields["liveLines"] == true {
			// The sealed alert and route are complete. Fit the optional clear
			// display text into the request without losing the aggregate.
			if context, ok := fields["context"].(*taskContext); ok {
				previewless := *context
				previewless.Preview = ""
				fields["context"] = &previewless
				body, _ = json.Marshal(fields)
			}
			for _, key := range []string{"context", "project", "body", "title"} {
				if len(body) <= 4096 {
					break
				}
				delete(fields, key)
				body, _ = json.Marshal(fields)
			}
		}
		if len(body) > 4096 && fields["counts"] != nil {
			delete(fields, "counts")
			delete(fields, "totalCount")
			body, _ = json.Marshal(fields)
		}
		if len(body) > 4096 {
			return result{Code: "invalid_event", Trace: trace}
		}
		req, _ := http.NewRequestWithContext(ctx, "POST", deliveryRelayBase+prefix+"/v1/events", bytes.NewReader(body))
		req.Header.Set("Content-Type", "application/json")
		req.Header.Set("Authorization", "Bearer "+c.Token)
		resp, err := client.Do(req)
		if err != nil {
			// Traced with its pairing: the request may have reached the relay
			// and only the answer was lost (the retry then comes back duplicate).
			return result{Code: "network_unavailable", Retry: true, Trace: trace}
		}
		defer resp.Body.Close()
		data, err := io.ReadAll(io.LimitReader(resp.Body, 8193))
		trace.Relay = readRelayAnswer(resp.StatusCode, data)
		if resp.StatusCode == 200 || resp.StatusCode == 202 {
			var r struct {
				Accepted bool `json:"accepted"`
			}
			if err == nil && len(data) <= 8192 && json.Unmarshal(data, &r) == nil && r.Accepted {
				caps.note(e.Profile, generation, time.Now(), time.Time{})
				return result{Code: "accepted", Trace: trace}
			}
			return result{Code: "invalid_response", Retry: true, Trace: trace}
		}
		if resp.StatusCode == 400 && fields["counts"] != nil && trace.Relay.Error == "invalid_fields" &&
			(trace.Relay.Field == "fields.counts" || trace.Relay.Field == "fields.totalCount") {
			return send(context.WithValue(ctx, activityCountsRefusedKey{}, true), e)
		}
		if resp.StatusCode == 400 && c.E2E != nil {
			// A relay without e2e support. Never degrade a private event to the
			// plaintext path: the user chose encryption, so it is dropped instead.
			return result{Code: "relay_v1_e2e_unsupported", Trace: trace}
		}
		if resp.StatusCode == 400 && at > 0 && trace.Relay.Error == "invalid_fields" && (trace.Relay.Field == "fields.at" || trace.Relay.Field == "") {
			// A relay from before `at`: send it once more without the time. The
			// Live Activity order is a nicety; the delivery is not.
			return send(context.WithValue(context.WithValue(ctx, eventAtKey{}, int64(0)), atRefusedKey{}, true), e)
		}
		if resp.StatusCode == 400 && hasDetails {
			var r struct {
				Error string `json:"error"`
			}
			if json.Unmarshal(data, &r) == nil && r.Error == "invalid_fields" {
				// A relay without v2 support. A banner degrades to the old
				// event; a silent one is dropped, since v1 can only alert.
				if fields["visibility"] == "silent" {
					return result{Code: "relay_v1_silent_dropped", Trace: trace}
				}
				return send(context.WithValue(ctx, agentDetailsKey{}, nil), e)
			}
		}
		trigger := ""
		if resp.StatusCode == 429 && err == nil && len(data) <= 8192 {
			now := time.Now()
			if reset := dailyReset(data, now); !reset.IsZero() {
				caps.note(e.Profile, generation, now, reset)
				return result{Code: "free_daily_limit", Fallback: "free_daily_limit", Trace: trace}
			}
			var refusal struct {
				Error  string `json:"error"`
				Reason string `json:"reason"`
			}
			if json.Unmarshal(data, &refusal) == nil && refusal.Error == "rate_limit" && refusal.Reason == "rate_limited" {
				trigger = "rate_limited"
			}
		}
		retry := resp.StatusCode == 408 || resp.StatusCode == 429 || resp.StatusCode >= 500
		after := time.Duration(0)
		header := strings.TrimSpace(resp.Header.Get("Retry-After"))
		if n, err := strconv.ParseInt(header, 10, 32); err == nil && n > 0 {
			after = time.Duration(n) * time.Second
		} else if t, err := http.ParseTime(header); err == nil {
			after = time.Until(t)
		}
		return result{Code: "http_" + strconv.Itoa(resp.StatusCode), Retry: retry, After: after, Trace: trace, Fallback: trigger}
	}
	return send
}
