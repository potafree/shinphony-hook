package main

// Event traces (iter-20261119-1600-trace-replay). One event gets one trace:
// a record per step, in the public format testdata/schema/trace-v1.md.
//
// H2: a trace never changes behavior. The store is a bounded ring written by
// its own goroutine; a full channel or a write error is counted, never returned
// to the event path.
import (
	"bufio"
	"bytes"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
	"unicode/utf8"
)

const (
	traceFileName   = "trace.jsonl"
	traceMaxRecords = 2000
	traceMaxBytes   = 2 << 20
	traceMaxAge     = 7 * 24 * time.Hour
)

// traceOK is the reason of a successful return in a function that reports a
// reason for every early return (traceReason lint, trace_lint_test.go).
const traceOK = ""

type traceRecord struct {
	V       int            `json:"v"`
	At      string         `json:"at"`
	Layer   string         `json:"layer"`
	Event   string         `json:"event"`
	Session string         `json:"session,omitempty"`
	Step    string         `json:"step"`
	Outcome string         `json:"outcome"`
	Reason  string         `json:"reason,omitempty"`
	Data    map[string]any `json:"data,omitempty"`
}

// The closed lists of trace-v1.md. trace_schema_test.go keeps them equal to
// the JSON Schema's x-reasons.
var traceHookReasons = map[string][]string{
	"input":      {"input.invalid_json", "input.invalid_event"},
	"normalized": {"normalized.no_source", "normalized.route_facts_dropped"},
	"decision": {"decision.stale_execution", "decision.duplicate_session_start", "decision.late_session_start", "decision.stale_invocation",
		"decision.already_running", "decision.stale_event", "decision.stale_step", "decision.duplicate_event", "decision.duplicate_question",
		"decision.already_stopped", "decision.background_running", "decision.rate_limited", "decision.not_waiting", "decision.other_call",
		"decision.tool_open", "decision.tool_closed"},
	"watch": {"watch.agy_db_unknown", "watch.agy_status_unknown", "watch.limit"},
	"route": {"route.no_source", "route.not_requested", "route.invalid_thread", "route.no_managed_binary", "route.hc_invalid_address",
		"route.hc_invalid_socket", "route.hc_unavailable", "route.hc_hello_failed", "route.not_in_mux", "route.agent_not_under_pane",
		"route.agent_start_unknown", "route.hc_target_invalid", "route.tmux_invalid_pane", "route.tmux_invalid_env", "route.tmux_invalid_socket",
		"route.tmux_unavailable", "route.tmux_bad_reply", "route.tmux_pane_mismatch", "route.storage_unavailable",
		"route.rex_invalid_block", "route.rex_unavailable", "route.rex_bad_reply",
		"route.trimmed.parentTitle", "route.trimmed.space", "route.trimmed.parent", "route.trimmed.title", "route.trimmed.rex", "route.trimmed.session",
		"route.live_route_dropped"},
	"presence":  {"presence.active", "presence.inactive", "presence.expired"},
	"rex":       {"rex.status", "rex.status_shadowed", "rex.status_repeated", "rex.status_idle", "rex.status_removed", "rex.subscribed", "rex.unavailable"},
	"state_dir": {"state_dir.repaired"},
	"update":    {"update.checked", "update.skipped", "update.failed"},
	"channel":   {"channel.sent", "channel.timeout", "channel.http_4xx", "channel.http_5xx", "channel.network_error", "channel.missing_env", "channel.blocked_host", "channel.invalid_config", "channel.invalid_response", "channel.queue_full", "channel.shutdown"},
	"deliver": {"deliver.free_daily_limit", "deliver.free_daily_limit_cached", "deliver.relay_disabled", "deliver.queued", "deliver.accepted", "deliver.viewing_silent", "deliver.actively_viewing", "deliver.pairing_reset", "deliver.relay_v1_silent_dropped", "deliver.rex_private_only",
		"deliver.pairings_unavailable", "deliver.enqueue_failed", "deliver.invalid_event", "deliver.credential_unavailable",
		"deliver.invalid_credential", "deliver.e2e_failed", "deliver.relay_v1_e2e_unsupported", "deliver.relay_refused",
		"deliver.attempts_exhausted", "deliver.pairing_retired", "deliver.network_unavailable", "deliver.invalid_response", "deliver.relay_unavailable"},
}
var traceRelayReasons = map[string][]string{
	"accept": {"relay.live_older_event"},
	"refuse": {"relay.invalid_fields", "relay.invalid_context", "relay.invalid_details", "relay.invalid_e2e", "relay.e2e_too_large",
		"relay.invalid_host_ref", "relay.invalid_event", "relay.unauthorized", "relay.event_conflict", "relay.rate_limit",
		"relay.free_daily_limit", "relay.unavailable", "relay.other"},
}

var (
	traceEventRE   = regexp.MustCompile(`^([a-f0-9]{64}|in-[a-f0-9]{16})$`)
	traceSessionRE = regexp.MustCompile(`^[a-f0-9]{32}$`)
)

// The App owns this list (Shinphony lib/src/tap_trace.dart, TapReason).
var traceAppReasons = map[string][]string{
	"push":    {"push.invalid", "push.context_mismatch", "push.answer_dropped", "push.host_unknown"},
	"row":     {"row.recorded", "row.replaced", "row.late", "row.expired", "row.gone", "row.read", "row.read_older", "row.snapshot", "row.snapshot_refused", "row.no_event", "row.entry_read"},
	"tap":     {"tap.notification", "tap.live_activity", "tap.row"},
	"plan":    {"plan.plain_context", "plan.route_opened", "plan.context_json", "plan.no_route", "plan.route_unopened", "plan.route_unreadable", "plan.private_no_route"},
	"decide":  {"decide.host_unknown", "decide.front_pane", "decide.list_pane", "decide.front_route", "decide.session", "decide.session_gone", "decide.unreachable", "decide.front_live", "decide.list_live", "decide.list_private", "decide.dialog"},
	"execute": {"execute.opened", "execute.front", "execute.list", "execute.tab_closed", "execute.ignored", "execute.dialog_declined", "execute.gated", "execute.not_alive", "execute.host_removed"},
	"connect": {"connect.alive", "connect.mosh", "connect.probe_failed", "connect.reconnected", "connect.elsewhere", "connect.not_front", "connect.needs_prompt", "connect.failed", "connect.host_wait", "connect.host_unreachable", "connect.open_gone", "connect.attach_refused", "connect.target_dropped", "connect.entitlement_wait", "connect.ensure", "connect.ssh_failed"},
	"shown":   {"shown.tab_focused", "shown.workspace", "shown.list", "shown.list_with_note", "shown.auto_pick", "shown.picker_choice", "shown.question_sheet", "shown.answer_typed", "shown.dialog"},
	"revoke":  {"revoke.sent", "revoke.failed", "revoke.held"},
	"notify":  {"notify.sweep", "notify.held", "notify.cleared", "notify.kept_newer", "notify.kept_unknown", "notify.kept_no_session", "notify.kept_still_asks", "notify.remove_failed"},
	"unlock":  {"unlock.prompted", "unlock.reused", "unlock.refused", "unlock.cancelled", "unlock.system_prompted"},
	"app":     {"app.launched", "app.background", "app.foreground"},
	"device":  {"device.locked", "device.unlocked"},
}

func knownTraceReason(layer, step, reason string) bool {
	lists := traceHookReasons
	switch layer {
	case "relay":
		lists = traceRelayReasons
	case "app":
		lists = traceAppReasons
	}
	for _, r := range lists[step] {
		if r == reason {
			return true
		}
	}
	return false
}

// traceStore is the ring of one state directory. path "" keeps it in memory
// only (tests and replay).
type traceStore struct {
	path     string
	ch       chan []traceRecord
	closeMu  sync.RWMutex // held for reading while sending on ch, for writing to close it
	closed   bool
	mu       sync.Mutex
	lines    [][]byte
	ats      []time.Time
	size     int
	now      func() time.Time
	failures atomic.Int64
	done     chan struct{}
	errMu    sync.Mutex
	lastErr  string
	reported map[string]bool
}

// openTraceStore loads the ring and starts its writer. It never fails: a ring
// that cannot be read starts empty and the error is counted.
func openTraceStore(dir string) *traceStore {
	s := &traceStore{path: filepath.Join(dir, traceFileName), ch: make(chan []traceRecord, 256), now: time.Now, done: make(chan struct{})}
	s.load()
	go s.run()
	return s
}

func newMemoryTrace() *traceStore { return &traceStore{now: time.Now} }

func (s *traceStore) run() {
	defer close(s.done)
	for recs := range s.ch {
		s.write(recs)
	}
}

// close drains the writer. Only the daemon's shutdown calls it.
// Records added during or after close are dropped: late tracers (goroutines
// shutdown does not wait for) must never send on the closed channel.
func (s *traceStore) close() {
	if s == nil || s.ch == nil {
		return
	}
	s.closeMu.Lock()
	already := s.closed
	if !already {
		s.closed = true
		close(s.ch)
	}
	s.closeMu.Unlock()
	<-s.done
}

// add never blocks: with a full channel the records are dropped and counted.
func (s *traceStore) add(recs ...traceRecord) {
	if s == nil || len(recs) == 0 {
		return
	}
	if s.ch == nil {
		s.write(recs)
		return
	}
	s.closeMu.RLock()
	defer s.closeMu.RUnlock()
	if s.closed {
		return
	}
	select {
	case s.ch <- recs:
	default:
		s.fail("queue", nil)
	}
}

func (s *traceStore) fail(op string, err error) {
	s.failures.Add(1)
	code := op + "_" + traceErrorCause(err)
	s.errMu.Lock()
	s.lastErr = code
	first := !s.reported[code]
	if first {
		if s.reported == nil {
			s.reported = map[string]bool{}
		}
		s.reported[code] = true
	}
	s.errMu.Unlock()
	if first {
		fmt.Fprintln(traceStderr, "trace_write_failed: "+code)
	}
}

func traceErrorCause(err error) string {
	var errno syscall.Errno
	switch {
	case err == nil:
		return "full"
	case errors.Is(err, fs.ErrNotExist):
		return "not_found"
	case errors.Is(err, fs.ErrPermission):
		return "access_denied"
	case errors.As(err, &errno):
		return "errno_" + strconv.Itoa(int(errno))
	}
	return "other"
}

var traceStderr io.Writer = os.Stderr

type traceStatus struct {
	Failures int64  `json:"failures"`
	Error    string `json:"error,omitempty"`
}

func (s *traceStore) status() traceStatus {
	if s == nil {
		return traceStatus{}
	}
	s.errMu.Lock()
	defer s.errMu.Unlock()
	return traceStatus{Failures: s.failed(), Error: s.lastErr}
}

func (s *traceStore) failed() int64 {
	if s == nil {
		return 0
	}
	return s.failures.Load()
}

// records is a copy of the ring, oldest first.
func (s *traceStore) records() []traceRecord {
	if s == nil {
		return nil
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	out := make([]traceRecord, 0, len(s.lines))
	for _, line := range s.lines {
		var r traceRecord
		if json.Unmarshal(line, &r) == nil {
			out = append(out, r)
		}
	}
	return out
}

func (s *traceStore) load() {
	f, err := os.Open(s.path)
	if err != nil {
		if !os.IsNotExist(err) {
			s.fail("read", err)
		}
		return
	}
	lines, ats := readTraceLines(f)
	f.Close()
	s.mu.Lock()
	defer s.mu.Unlock()
	s.lines, s.ats = lines, ats
	for _, l := range lines {
		s.size += len(l) + 1
	}
	if s.prune(0, 0) || privatePath(s.path, false) != nil {
		s.rewrite()
	}
}

func readTraceLines(f *os.File) (lines [][]byte, ats []time.Time) {
	sc := bufio.NewScanner(f)
	sc.Buffer(make([]byte, 64*1024), traceMaxBytes)
	for sc.Scan() {
		var r struct {
			At string `json:"at"`
		}
		line := append([]byte(nil), sc.Bytes()...)
		if json.Unmarshal(line, &r) != nil {
			continue
		}
		at, err := time.Parse(time.RFC3339Nano, r.At)
		if err != nil {
			continue
		}
		lines, ats = append(lines, line), append(ats, at)
	}
	return lines, ats
}

// prune drops records older than seven days, and makes room for n more
// records of size bytes. Over a limit it trims to three quarters, so the file
// is rewritten once per many events, not once per record.
func (s *traceStore) prune(n, bytes int) bool {
	drop := 0
	cut := s.now().Add(-traceMaxAge)
	for drop < len(s.ats) && s.ats[drop].Before(cut) {
		drop++
	}
	size := s.size
	for i := 0; i < drop; i++ {
		size -= len(s.lines[i]) + 1
	}
	if len(s.lines)-drop+n > traceMaxRecords || size+bytes > traceMaxBytes {
		for drop < len(s.lines) && (len(s.lines)-drop+n > traceMaxRecords*3/4 || size+bytes > traceMaxBytes*3/4) {
			size -= len(s.lines[drop]) + 1
			drop++
		}
	}
	if drop == 0 {
		return false
	}
	s.lines, s.ats, s.size = append([][]byte(nil), s.lines[drop:]...), append([]time.Time(nil), s.ats[drop:]...), size
	return true
}

func (s *traceStore) write(recs []traceRecord) {
	var buf bytes.Buffer
	var lines [][]byte
	var ats []time.Time
	for _, r := range recs {
		b, err := json.Marshal(r)
		if err != nil || len(b) > traceMaxBytes/4 {
			s.fail("encode", err)
			continue
		}
		at, _ := time.Parse(time.RFC3339Nano, r.At)
		lines, ats = append(lines, b), append(ats, at)
		buf.Write(b)
		buf.WriteByte('\n')
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	pruned := s.prune(len(lines), buf.Len())
	s.lines, s.ats, s.size = append(s.lines, lines...), append(s.ats, ats...), s.size+buf.Len()
	if s.path == "" {
		return
	}
	if pruned {
		s.rewrite()
		return
	}
	f, err := os.OpenFile(s.path, os.O_WRONLY|os.O_APPEND, 0)
	if err != nil {
		if !os.IsNotExist(err) {
			s.fail("append", err)
		}
		s.rewrite()
		return
	}
	_, err = f.Write(buf.Bytes())
	if e := f.Close(); err == nil {
		err = e
	}
	if err != nil {
		s.fail("append", err)
		s.rewrite()
	}
}

func (s *traceStore) rewrite() {
	if s.path == "" {
		return
	}
	var buf bytes.Buffer
	for _, l := range s.lines {
		buf.Write(l)
		buf.WriteByte('\n')
	}
	tmp := s.path + ".tmp"
	os.Remove(tmp)
	f, err := createPrivateFile(tmp)
	if err != nil {
		s.fail("create", err)
		return
	}
	_, err = f.Write(buf.Bytes())
	if e := f.Close(); err == nil {
		err = e
	}
	if err != nil {
		os.Remove(tmp)
		s.fail("write", err)
		return
	}
	if err = os.Rename(tmp, s.path); err != nil {
		os.Remove(tmp)
		s.fail("rename", err)
	}
}

// eventTrace collects the records of one event on the handler path and stores
// them at once, with the event ID the decision gave.
type eventTrace struct {
	store   *traceStore
	session string
	recs    []traceRecord
	// event: the queued event's ID, once decided (agentEventsHandler.process).
	event string
}

func traceAt(t time.Time) string { return t.UTC().Format(time.RFC3339Nano) }

func (t *eventTrace) add(at time.Time, step, outcome, reason string, data map[string]any) {
	t.recs = append(t.recs, traceRecord{V: 1, At: traceAt(at), Layer: "hook", Step: step, Outcome: outcome, Reason: reason, Data: data})
}

// flush stores the records under the event ID, or under an input ID when the
// input never became an event.
func (t *eventTrace) flush(event string, input []byte, at time.Time) {
	if t.store == nil || len(t.recs) == 0 {
		return
	}
	if event == "" {
		sum := sha256.Sum256(append([]byte(strconv.FormatInt(at.UnixNano(), 10)+"\x00"), input...))
		event = "in-" + hex.EncodeToString(sum[:8])
	}
	for i := range t.recs {
		t.recs[i].Event, t.recs[i].Session = event, t.session
	}
	t.store.add(t.recs...)
	t.recs = nil
}

// traceData turns a value into the generic form records carry.
func traceData(v any) map[string]any {
	b, err := json.Marshal(v)
	if err != nil {
		return nil
	}
	var m map[string]any
	if json.Unmarshal(b, &m) != nil {
		return nil
	}
	return m
}

// routeTraceData is a route record's data: the projection the phone gets.
func routeTraceData(c *localSnapshot) map[string]any {
	tc := c.taskContext
	data := traceData(tc)
	// The route's own event and binary are the event ID and the daemon's digest:
	// neither tells the phone anything the record does not already say.
	for _, k := range []string{"version", "preview", "route", "binary"} {
		delete(data, k)
	}
	if c.Hc != nil {
		data["hc"] = map[string]any{"createdMs": c.Hc.CreatedMS}
	}
	if c.AgentStartSource == "cache" {
		// ps could not read the agent's start now: the one read for an
		// earlier event of the same process and thread was used.
		data["agentStart"] = "cache"
	}
	return data
}

// --- Redaction (trace-v1.md, M84) ---

type traceRedaction struct {
	home        string
	includeText bool
}

var traceHostRE = regexp.MustCompile(`^[0-9a-f]{12}$`)

var traceTextKeys = map[string]bool{"title": true, "body": true, "preview": true, "lines": true}
var tracePathKeys = map[string]bool{"hcSocket": true, "codexHome": true, "socket": true, "artifacts": true}

func redactText(s string) any {
	sum := sha256.Sum256([]byte(s))
	return map[string]any{"len": utf8.RuneCountInString(s), "sha": hex.EncodeToString(sum[:4])}
}

func (r traceRedaction) path(p string) string {
	if p == "" {
		return p
	}
	if r.home != "" && (p == r.home || strings.HasPrefix(p, r.home+string(filepath.Separator))) {
		return "<home>" + strings.TrimPrefix(p, r.home)
	}
	sum := sha256.Sum256([]byte(p))
	return "<path:" + hex.EncodeToString(sum[:4]) + ">"
}

func (r traceRedaction) value(key string, v any, inRoute bool) any {
	switch x := v.(type) {
	case map[string]any:
		_, route := x["multiplexer"]
		out := map[string]any{}
		for k, val := range x {
			out[k] = r.value(k, val, route)
		}
		return out
	case []any:
		out := make([]any, len(x))
		for i, val := range x {
			out[i] = r.value(key, val, inRoute)
		}
		return out
	case string:
		switch {
		case tracePathKeys[key]:
			return r.path(x)
		case key == "tmux":
			// socket,pid,index: the socket is a path.
			if i := strings.LastIndex(x, ","); i > 0 {
				if j := strings.LastIndex(x[:i], ","); j > 0 {
					return r.path(x[:j]) + x[j:]
				}
			}
			return r.path(x)
		case key == "host" && traceHostRE.MatchString(x):
			// Already the pairing's trace host (12 hex of SHA-256 of its host
			// id): it names no machine and joins records to world.pairings.
			return x
		case key == "host":
			return "example-host"
		case key == "user":
			return "user"
		case traceTextKeys[key] && x != "" && !r.includeText && !(inRoute && key == "title"):
			// A route's title is a terminal label, not conversation text.
			return redactText(x)
		}
	}
	return v
}

func (r traceRedaction) record(rec traceRecord) traceRecord {
	if rec.Data != nil {
		rec.Data, _ = r.value("", rec.Data, false).(map[string]any)
	}
	return rec
}
