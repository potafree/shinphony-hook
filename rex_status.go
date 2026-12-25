package main

import (
	"bufio"
	"context"
	"encoding/json"
	"fmt"
	"regexp"
	"strings"
	"time"
)

var rexStatusIDRE = regexp.MustCompile(`^([A-Za-z0-9_.+-]{1,32}(/[A-Za-z0-9_.+-]{1,32}){0,7})?$`)

var rexStatusStates = map[string]bool{"idle": true, "working": true, "blocked": true, "done": true, "error": true}

type rexStatusRecord struct {
	State        string `json:"state"`
	Kind         string `json:"kind"`
	App          string `json:"app"`
	EffectiveApp string `json:"effective_app"`
	Msg          string `json:"msg"`
	UpdatedAt    string `json:"updated_at"`
	Owner        struct {
		Name string `json:"name"`
	} `json:"owner"`
}

type rexBlockEvent struct {
	Type    string `json:"type"`
	Payload struct {
		SessionID string `json:"session_id"`
		Event     struct {
			Type    string `json:"type"`
			Payload struct {
				BlockID string `json:"block_id"`
				Name    string `json:"name"`
				Payload struct {
					ID     *string         `json:"id"`
					IDs    []string        `json:"ids"`
					Record rexStatusRecord `json:"record"`
					Reason string          `json:"reason"`
				} `json:"payload"`
			} `json:"payload"`
		} `json:"event"`
	} `json:"payload"`
}

var rexHookedAgents = map[string]bool{"claude": true, "codex": true, "dsh": true, "agy": true, "antigravity": true, "pi": true, "omp": true}

func rexHookedName(app string) bool {
	name := strings.ToLower(strings.TrimSpace(app))
	name = name[strings.LastIndexAny(name, `/\`)+1:]
	for _, ext := range []string{".exe", ".cmd"} {
		name = strings.TrimSuffix(name, ext)
	}
	return rexHookedAgents[name]
}

func rexHookedAgent(r rexStatusRecord) string {
	switch {
	case rexHookedName(r.App) || rexHookedName(r.EffectiveApp):
		return "app"
	case rexHookedName(r.Owner.Name):
		return "owner_name"
	}
	return ""
}

func (q *queue) noteRexOwner(e agentEvent, now time.Time) {
	if e.Source == nil || !rexBlockRE.MatchString(e.Source.RexBlock) {
		return
	}
	if e.Kind == "session_end" {
		q.db.Exec("DELETE FROM rex_owners WHERE block=?", e.Source.RexBlock)
		return
	}
	q.db.Exec("INSERT INTO rex_owners VALUES(?,?) ON CONFLICT(block) DO UPDATE SET updated=excluded.updated", e.Source.RexBlock, now.Unix())
}

func (q *queue) rexOwned(block string, now time.Time) bool {
	var n int
	return q.db.QueryRow("SELECT count(*) FROM rex_owners WHERE block=? AND updated>?", block, now.Unix()-86400).Scan(&n) == nil && n > 0
}

func rexStatusCategory(r rexStatusRecord) (category, status, visibility string) {
	switch r.State {
	case "working":
		return "task_started", "completed", "silent"
	case "blocked":
		if r.Kind == "question" {
			return "question", "attention", "banner"
		}
		return "approval_required", "attention", "banner"
	case "done":
		return "task_complete", "completed", "silent"
	case "error":
		return "error", "failed", "banner"
	}
	return "", "", ""
}

func (h agentEventsHandler) rexStatus(ctx context.Context, line []byte, instance string, at time.Time) {
	var ev rexBlockEvent
	if json.Unmarshal(line, &ev) != nil || ev.Type != "session_event" || ev.Payload.Event.Type != "block_event" {
		return
	}
	b := ev.Payload.Event.Payload
	if !rexBlockRE.MatchString(b.BlockID) || !rexSessionRE.MatchString(ev.Payload.SessionID) || !rexInstanceRE.MatchString(instance) {
		return
	}
	thread := strings.TrimPrefix(b.BlockID, "block:")
	tr := &eventTrace{store: h.q.trace, session: sessionKey("rex", thread)}
	event := ""
	defer func() { tr.flush(event, line, at) }()
	switch b.Name {
	case "program_status_removed":
		for _, id := range b.Payload.IDs {
			if rexStatusIDRE.MatchString(id) {
				h.q.db.Exec("DELETE FROM rex_status WHERE block=? AND (id=? OR id LIKE ?)", b.BlockID, id, id+"/%")
				if id == "" {
					h.q.db.Exec("DELETE FROM rex_status WHERE block=?", b.BlockID)
				}
			}
		}
		tr.add(at, "rex", "ok", "rex.status_removed", map[string]any{"block": b.BlockID, "reason": excerpt(b.Payload.Reason, 32, false), "rexSession": ev.Payload.SessionID, "instance": instance})
		return
	case "program_status_changed":
	default:
		return
	}
	r := b.Payload.Record
	if b.Payload.ID == nil || !rexStatusIDRE.MatchString(*b.Payload.ID) || !rexStatusStates[r.State] {
		return
	}
	id := *b.Payload.ID
	app := r.EffectiveApp
	if app == "" {
		app = r.App
	}
	app = excerpt(app, 32, false)
	data := map[string]any{"block": b.BlockID, "id": id, "state": r.State, "instance": instance, "rexSession": ev.Payload.SessionID, "updatedAt": excerpt(r.UpdatedAt, 40, false)}
	if r.Kind != "" {
		data["kind"] = excerpt(r.Kind, 16, false)
	}
	if app != "" {
		data["app"] = app
	}
	var previous string
	var started int64
	h.q.db.QueryRow("SELECT state, started FROM rex_status WHERE block=? AND id=?", b.BlockID, id).Scan(&previous, &started)
	if previous == r.State {
		tr.add(at, "rex", "skip", "rex.status_repeated", data)
		return
	}
	if r.State == "working" || started == 0 {
		started = at.Unix()
	}
	h.q.db.Exec("INSERT INTO rex_status VALUES(?,?,?,?,?) ON CONFLICT(block,id) DO UPDATE SET state=excluded.state,started=excluded.started,updated=excluded.updated", b.BlockID, id, r.State, started, at.Unix())
	by := rexHookedAgent(r)
	if by == "owner_name" {
		data["owner"] = excerpt(r.Owner.Name, 64, false)
	}
	if by == "" && h.q.rexOwned(b.BlockID, at) {
		by = "agent_session"
	}
	if by != "" {
		data["shadowedBy"] = by
		tr.add(at, "rex", "skip", "rex.status_shadowed", data)
		return
	}
	category, status, visibility := rexStatusCategory(r)
	if category == "" {
		tr.add(at, "rex", "skip", "rex.status_idle", data)
		return
	}
	s := loadSettings(h.dir)
	if r.State == "done" && (s.TurnCompletePush == "all" || (s.TurnCompletePush == "long" && at.Unix()-started >= int64(s.LongTurnSeconds))) {
		visibility = "banner"
	}
	binary, ok := runningBinaryDigest()
	if !ok {
		tr.add(at, "rex", "fail", "route.no_managed_binary", data)
		return
	}
	event = eventID("rex-status", instance, b.BlockID, id, r.State, r.UpdatedAt)
	tr.event = event
	title := hcExcerpt(r.Msg, 80, false)
	if title == "" {
		title = app
	}
	label := rexSessionLabel(ctx, ev.Payload.SessionID)
	d := &eventDetails{Category: category, Agent: "rex", Session: sessionKey("rex", thread), Title: title, Project: excerpt(app, 64, false), Visibility: visibility}
	c := &localSnapshot{taskContext: taskContext{Version: 1, Agent: "rex", Thread: thread, Title: excerpt(label+" · "+app, 120, false), Multiplexer: "rex", Session: label, Window: b.BlockID, Route: event, Binary: binary,
		Rex: &rexRoute{Instance: instance, Session: ev.Payload.SessionID, Block: b.BlockID}}, SessionID: ev.Payload.SessionID, PaneID: b.BlockID}
	if err := h.q.saveContext(c, at.Unix()); err != nil {
		tr.add(at, "route", "fail", "route.storage_unavailable", nil)
		return
	}
	tr.add(at, "rex", "ok", "rex.status", data)
	tr.add(at, "decision", "ok", "", map[string]any{"status": status, "category": category, "visibility": visibility, "title": d.Title, "project": d.Project})
	tr.add(at, "route", "ok", "", routeTraceData(c))
	payload, _ := json.Marshal(d)
	defer h.q.channels.guard()()
	local, suppress := h.q.routeChannels(Event{ID: event, Status: status}, d, at)
	if suppress {
		tr.add(at, "deliver", "skip", "deliver.relay_disabled", map[string]any{"destinations": local})
		return
	}
	profiles, err := h.profiles()
	if err != nil {
		tr.add(at, "deliver", "fail", "deliver.pairings_unavailable", nil)
		return
	}
	h.q.profileMu.Lock()
	defer h.q.profileMu.Unlock()
	for _, profile := range profiles {
		if _, err = h.q.enqueueAt(Event{profile, event, status}, string(payload), at); err != nil {
			tr.add(at, "deliver", "fail", "deliver.enqueue_failed", map[string]any{"code": enqueueErrorCode(err)})
			return
		}
	}
	tr.add(at, "deliver", "ok", "deliver.queued", map[string]any{"destinations": len(profiles) + local})
	h.wake()
}

func rexSessionLabel(ctx context.Context, session string) string {
	if raw, err := rexCall(ctx, "ls", "--json"); err == nil {
		var l struct {
			Sessions []struct {
				ID    string `json:"session_id"`
				Label string `json:"label"`
			} `json:"sessions"`
		}
		if json.Unmarshal([]byte(raw), &l) == nil {
			for _, x := range l.Sessions {
				if x.ID == session && cleanLabel(x.Label, 80) != "" {
					return cleanLabel(x.Label, 80)
				}
			}
		}
	}
	return session
}

var rexEventStream = func(ctx context.Context, lines func([]byte)) error {
	cmd := rexCommand(ctx, "--autostart=false", "events", "--all", "--json")
	out, err := cmd.StdoutPipe()
	if err != nil {
		return err
	}
	stderr := &cappedBuffer{limit: 4096}
	cmd.Stderr = stderr
	cmd.WaitDelay = time.Second
	if err = cmd.Start(); err != nil {
		return err
	}
	scanner := bufio.NewScanner(out)
	scanner.Buffer(make([]byte, 64*1024), 1<<20)
	for scanner.Scan() {
		lines(scanner.Bytes())
	}
	if err = rexExitError(cmd.Wait(), stderr); err == nil {
		err = &rexExit{}
	}
	return err
}

var (
	rexProbeTimeout  = 20 * time.Second
	rexRetryInterval = 30 * time.Second
)

func (h agentEventsHandler) traceRex(outcome, reason string, data map[string]any) {
	at := h.now()
	tr := &eventTrace{store: h.q.trace}
	tr.add(at, "rex", outcome, reason, data)
	tr.flush("", []byte(reason+fmt.Sprint(data)), at)
}

func (h agentEventsHandler) watchRexStatus(ctx context.Context) {
	last := ""
	for ctx.Err() == nil {
		_, source := rexLocate()
		probe, cancel := context.WithTimeout(ctx, rexProbeTimeout)
		started := time.Now()
		st, err := rexProbe(probe)
		var why map[string]any
		if err != nil {
			why = rexFailure(probe, err)
			why["stage"], why["ms"] = "probe", time.Since(started).Milliseconds()
		}
		cancel()
		if err == nil {
			last = ""
			h.traceRex("ok", "rex.subscribed", map[string]any{"instance": st.InstanceID, "rex": source})
			stream, stop := context.WithCancel(ctx)
			err = rexEventStream(stream, func(line []byte) {
				call, cancel := context.WithTimeout(ctx, 2*time.Second)
				h.rexStatus(call, line, st.InstanceID, h.now())
				cancel()
			})
			if ctx.Err() == nil {
				why = rexFailure(stream, err)
				why["stage"] = "stream"
			}
			stop()
		}
		if why != nil && ctx.Err() == nil {
			why["rex"] = source
			if key := fmt.Sprint(why["stage"], why["cause"], why["exitCode"], why["errno"], source); key != last {
				last = key
				h.traceRex("fail", "rex.unavailable", why)
			}
		}
		select {
		case <-ctx.Done():
		case <-time.After(rexRetryInterval):
		}
	}
}
