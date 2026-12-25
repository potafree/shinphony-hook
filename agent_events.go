package main

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"

	"net.potafree/shinphony/hook/internal/notifier"
)

// Session-level agent events. Like moshi-hook, every turn boundary is
// reported and the daemon decides how loudly: a banner, or a silent push that
// only updates the inbox. Bounded excerpts (reply as title, prompt as body,
// as Moshi does) travel with the event; nothing else from the session does.
type agentEvent struct {
	Source  *hookSource `json:"source,omitempty"`
	Agent   string      `json:"agent"`
	Kind    string      `json:"kind"`
	Session string      `json:"session"`
	Mux     string      `json:"mux,omitempty"`
	Armed   bool        `json:"armed,omitempty"`
	Title   string      `json:"title,omitempty"`
	Body    string      `json:"body,omitempty"`
	Project string      `json:"project,omitempty"`
	// Antigravity's documented per-event identities. Nil means the payload did
	// not carry the field, which is different from zero: only a strictly newer
	// counter may start or reopen work.
	Invocation *int `json:"invocation,omitempty"`
	Steps      *int `json:"steps,omitempty"`
	Step       *int `json:"step,omitempty"`
	Execution  *int `json:"execution,omitempty"`
	// Call ties a codex ask to the tool call it is about, and an answer to
	// the call it ended (codexCall): an opaque digest, never the raw ids or
	// command.
	Call string `json:"call,omitempty"`
	// Artifacts: agy's artifactDirectoryPath on a tool_start, where the daemon
	// finds the conversation db it watches (agy_steps.go).
	Artifacts string `json:"artifacts,omitempty"`
}

var agentEventKinds = map[string]bool{"session_start": true, "prompt": true, "stop": true, "approval": true, "question": true, "session_end": true,
	// Antigravity reports a model call, a finished question tool, continuing
	// background work and a failed stop separately from a user turn.
	"invocation": true, "resume": true, "background": true, "failure": true,
	// Antigravity's other tool steps open and close (the daemon watches the
	// step's status for a permission prompt), and a denied permission ends the
	// turn (round 04, G2).
	"tool_start": true, "tool_end": true, "denied": true}

func (e agentEvent) valid() bool {
	// Every agent may carry the route facts of its terminal; a source that
	// describes another agent or another session is still refused.
	if e.Source != nil && (e.Source.Agent != e.Agent || !identifier.MatchString(e.Source.Thread) || e.Session != sessionKey(e.Agent, e.Source.Thread) || e.Source.ParentPID <= 1) {
		return false
	}
	if e.Call != "" && !callKeyPattern.MatchString(e.Call) {
		return false
	}
	if e.Artifacts != "" && (e.Agent != "agy" || e.Kind != "tool_start" || !filepath.IsAbs(e.Artifacts) || len(e.Artifacts) > 1024 || strings.ContainsAny(e.Artifacts, "\x00\n\r")) {
		return false
	}
	if (e.Kind == "tool_start" || e.Kind == "tool_end" || e.Kind == "denied") && (e.Agent != "agy" || e.Step == nil) {
		return false
	}
	for _, counter := range []*int{e.Invocation, e.Steps, e.Step, e.Execution} {
		if counter != nil && (*counter < 0 || *counter > 1_000_000_000) {
			return false
		}
	}
	return (e.Agent == "claude" || e.Agent == "dsh" || e.Agent == "codex" || e.Agent == "agy" || e.Agent == "pi" || e.Agent == "omp") && agentEventKinds[e.Kind] &&
		identifier.MatchString(e.Session) && (e.Mux == "" || e.Mux == "hc" || e.Mux == "rex" || e.Mux == "tmux" || e.Mux == "zellij" || e.Mux == "herdr" || e.Mux == "screen") &&
		excerpt(e.Title, 80, false) == e.Title && excerpt(e.Body, 200, true) == e.Body && excerpt(e.Project, 64, false) == e.Project
}

// excerpt keeps the first chars characters (not bytes) of s without control
// or bidi characters; single-line unless multiline (then at most six lines).
func excerpt(s string, chars int, multiline bool) string {
	s = cleanText(s, len(s))
	if !multiline {
		s = strings.Join(strings.Fields(s), " ")
	} else {
		s = strings.ReplaceAll(s, "\t", " ")
		if lines := strings.Split(s, "\n"); len(lines) > 6 {
			s = strings.Join(lines[:6], "\n")
		}
	}
	if r := []rune(s); len(r) > chars {
		s = string(r[:chars])
	}
	return strings.TrimSpace(s)
}

// armRE matches an explicit request to be notified when this turn ends:
// a standalone `!n` or `#notify`, or a short phrase.
var armRE = regexp.MustCompile(`(?i)(^|\s)(!n|#notify)(\s|$)|完成后通知我|做完通知我|好了通知我|notify me when (done|finished)`)

func wantsNotify(prompt string) bool { return armRE.MatchString(prompt) }

// harnessRE matches blocks Claude Code injects into the prompt of a
// UserPromptSubmit event (background task results, reminders). They are not
// what the user typed and must not become the task summary.
// Codex adds send_user_message_question_reply: the answer to its own
// request_user_input question, recorded as a user message.
var harnessRE = regexp.MustCompile(`(?s)<(task-notification|system-reminder|local-command-caveat|local-command-stdout|local-command-stderr|send_user_message_question_reply)>.*?</(task-notification|system-reminder|local-command-caveat|local-command-stdout|local-command-stderr|send_user_message_question_reply)>`)

var questionReplyRE = regexp.MustCompile(`(?s)<send_user_message_question_reply>(.*?)</send_user_message_question_reply>`)

// questionReplies reads Codex's answer blocks: a JSON array of
// {question, answer, questionItemId}. Malformed blocks yield nothing.
func questionReplies(prompt string) (out []struct{ Question, Answer string }) {
	for _, m := range questionReplyRE.FindAllStringSubmatch(prompt, -1) {
		var items []struct {
			Question string `json:"question"`
			Answer   string `json:"answer"`
		}
		if json.Unmarshal([]byte(strings.TrimSpace(m[1])), &items) != nil {
			continue
		}
		for _, it := range items {
			if q, a := strings.TrimSpace(it.Question), strings.TrimSpace(it.Answer); q != "" || a != "" {
				out = append(out, struct{ Question, Answer string }{q, a})
			}
		}
	}
	return out
}

// injectedOnly reports a prompt that is one unknown tag-wrapped block
// (`<some_tag>…</some_tag>`): something an agent injected, never shown raw.
func injectedOnly(prompt string) bool {
	p := strings.TrimSpace(prompt)
	m := injectedTagRE.FindStringSubmatch(p)
	return m != nil && strings.HasSuffix(p, "</"+m[1]+">")
}

var injectedTagRE = regexp.MustCompile(`^<([a-z][a-z0-9_:-]{2,63})>`)

var (
	taskNoteRE   = regexp.MustCompile(`(?s)<task-notification>(.*?)</task-notification>`)
	taskFieldRE  = regexp.MustCompile(`(?s)<(status|summary)>(.*?)</(?:status|summary)>`)
	quotedNameRE = regexp.MustCompile(`"([^"]{1,120})"`)
)

// harnessSummary turns Claude Code's background-task notifications into a
// short readable line, e.g. `Background command "Build the app" completed
// (exit code 0)` → "Background task done: Build the app". Several finished
// tasks are counted. Anything unrecognised gets a neutral line.
func harnessSummary(prompt string) string {
	notes := taskNoteRE.FindAllStringSubmatch(prompt, -1)
	if len(notes) == 0 {
		return "Continuing on its own"
	}
	var lines []string
	failed := 0
	for _, n := range notes {
		fields := map[string]string{}
		for _, f := range taskFieldRE.FindAllStringSubmatch(n[1], -1) {
			fields[f[1]] = strings.TrimSpace(f[2])
		}
		status := strings.ToLower(fields["status"])
		summary := fields["summary"]
		name := summary
		if m := quotedNameRE.FindStringSubmatch(summary); m != nil {
			name = m[1]
		}
		bad := status == "failed" || status == "killed" || strings.Contains(summary, "failed") ||
			(strings.Contains(summary, "exit code") && !strings.Contains(summary, "exit code 0)"))
		verb := "done"
		if bad {
			verb = "failed"
			failed++
		} else if status != "" && status != "completed" {
			verb = status
		}
		if name == "" {
			lines = append(lines, "Background task "+verb)
		} else {
			lines = append(lines, "Background task "+verb+": "+name)
		}
	}
	if len(lines) == 1 {
		return lines[0]
	}
	head := fmt.Sprintf("%d background tasks finished", len(lines))
	if failed > 0 {
		head += fmt.Sprintf(" (%d failed)", failed)
	}
	return head + "\n" + strings.Join(lines, "\n")
}

// questionOptions lists the suggested answers ("1. Yes\n2. No"); several
// questions list their texts instead.
func questionOptions(qs []notifier.Question) string {
	var lines []string
	if len(qs) > 1 {
		for i, q := range qs {
			lines = append(lines, fmt.Sprintf("%d. %s", i+1, q.Text))
		}
		return strings.Join(lines, "\n")
	}
	for i, o := range qs[0].Options {
		lines = append(lines, fmt.Sprintf("%d. %s", i+1, o))
	}
	return strings.Join(lines, "\n")
}

// userPromptText is the part of a prompt the user actually typed.
func userPromptText(prompt string) string {
	return strings.TrimSpace(harnessRE.ReplaceAllString(prompt, ""))
}

// multiplexer reports the terminal multiplexer the agent runs in, if any;
// outside one there is no pane a notification could open.
func multiplexer(getenv func(string) string) string {
	switch {
	case getenv("REX_BLOCK") != "" && getenv("TERM_PROGRAM") == "rex":
		return "rex"
	case getenv("HC_TERMINAL_ID") != "" && getenv("HC_TERMINAL_SOCKET") != "":
		return "hc"
	case getenv("TMUX_PANE") != "" && getenv("TMUX") != "":
		return "tmux"
	case getenv("ZELLIJ") != "":
		return "zellij"
	case getenv("HERDR_ENV") != "":
		return "herdr"
	case getenv("STY") != "":
		return "screen"
	}
	return ""
}

// attachRouteFacts gives every agent's event the same route facts a tap route
// uses: the hc terminal and core session, or the tmux pane and its socket. The
// inventory joins on these; nothing in the notification reads them.
func attachRouteFacts(e *agentEvent, thread string, pid int, getenv func(string) string) {
	e.Source = hookSourceFromEnv(e.Agent, thread, pid, getenv)
	e.Source.cleanRoute()
}

// cleanRoute drops route facts that do not look like what they claim to be. It
// never drops the event: a malformed pane costs the inventory a join, not the
// user a notification. Values are allow-listed, so nothing to strip survives.
func (e *agentEvent) cleanRoute() {
	if e.Source != nil {
		e.Source.cleanRoute()
	}
}

func (s *hookSource) cleanRoute() {
	if s == nil {
		return
	}
	if !hcAddressRE.MatchString(s.HcAddress) {
		s.HcAddress = ""
	}
	if !validHcSocket(s.HcSocket) || len(s.HcSocket) > 1024 {
		s.HcSocket = ""
	}
	if !hcSessionNameRE.MatchString(s.HcSession) || s.HcSession == "." || s.HcSession == ".." {
		s.HcSession = ""
	}
	if !tmuxPaneIDRE.MatchString(s.Pane) {
		s.Pane = ""
	}
	if !rexBlockRE.MatchString(s.RexBlock) {
		s.RexBlock = ""
	}
}

// tmuxSocketFrom reads the socket out of TMUX ("socket,pid,index"). The socket
// path may itself contain commas, so the split starts from the right. It is part
// of a pane's identity: two servers both have a pane %1.
func tmuxSocketFrom(tmux string) string {
	parts := strings.Split(tmux, ",")
	if len(parts) < 3 {
		return ""
	}
	socket := strings.Join(parts[:len(parts)-2], ",")
	if !filepath.IsAbs(socket) || len(socket) > 1024 {
		return ""
	}
	return socket
}

// projectName names the project an agent works in: the git top-level that holds
// cwd (a `.git` directory or worktree file), else cwd itself. An agent that runs
// `cd lib` keeps the project name it started with. Only the file system is
// read, never git: a hook has a two-second budget. The home directory is never
// a project (a dotfiles repository would otherwise name every folder).
func projectName(cwd string) string {
	if cwd == "" || !filepath.IsAbs(cwd) {
		return cleanProject(filepath.Base(cwd))
	}
	home, _ := os.UserHomeDir()
	dir := filepath.Clean(cwd)
	for n := 0; n < 64; n++ {
		if dir != home {
			if _, err := os.Lstat(filepath.Join(dir, ".git")); err == nil {
				return cleanProject(filepath.Base(dir))
			}
		}
		parent := filepath.Dir(dir)
		if parent == dir {
			break
		}
		dir = parent
	}
	return cleanProject(filepath.Base(cwd))
}

func cleanProject(name string) string {
	name = excerpt(name, 64, false)
	if name == "." || name == string(filepath.Separator) {
		return ""
	}
	return name
}

func sessionKey(agent, session string) string {
	sum := sha256.Sum256([]byte("shinphony-session-v1\x00" + agent + "\x00" + session))
	return hex.EncodeToString(sum[:16])
}

var callKeyPattern = regexp.MustCompile(`^[0-9a-f]{32}$`)

// codexCall is the key that ties a codex wait to its tool call (Astra, review
// of #17: a wait ends only on an event of the asked call). A question is its
// request_user_input call, by tool_use_id on both its PreToolUse and its
// PostToolUse. An approval has no tool_use_id on its PermissionRequest
// (codex 0.169), so it is the call of the same turn, tool and command; the
// approved call's PostToolUse carries the same three. "" when the payload
// lacks them: such an event never ends a wait.
func codexCall(h notifier.HookInfo) string {
	var parts []string
	switch {
	case notifier.QuestionTool(h.Tool) && h.Event != "PermissionRequest":
		if h.ToolUse == "" {
			return ""
		}
		parts = []string{"call", h.ToolUse}
	case h.Event == "PermissionRequest" || h.Event == "PostToolUse":
		if h.Turn == "" || h.Tool == "" || h.Command == "" {
			return ""
		}
		parts = []string{"command", h.Turn, h.Tool, h.Command}
	default:
		return ""
	}
	sum := sha256.Sum256([]byte("shinphony-call-v1\x00" + strings.Join(parts, "\x00")))
	return hex.EncodeToString(sum[:16])
}

func agentEventFromHook(agent string, h notifier.HookInfo, getenv func(string) string) (agentEvent, bool) {
	e := agentEvent{Agent: agent, Session: sessionKey(agent, h.Session), Mux: multiplexer(getenv), Project: projectName(h.Cwd)}
	switch h.Event {
	case "SessionStart":
		e.Kind = "session_start"
	case "UserPromptSubmit":
		prompt := userPromptText(h.Prompt)
		e.Kind, e.Armed, e.Body = "prompt", wantsNotify(prompt), hcExcerpt(prompt, 200, true)
		if replies := questionReplies(h.Prompt); prompt == "" && len(replies) > 0 {
			// The user answered the agent's question: say which, and the answer.
			e.Title = excerpt("Answered: "+replies[0].Question, 80, false)
			e.Body = hcExcerpt(replies[0].Answer, 200, true)
			if len(replies) > 1 {
				e.Title = fmt.Sprintf("Answered %d questions", len(replies))
				var lines []string
				for _, r := range replies {
					lines = append(lines, r.Question+" → "+r.Answer)
				}
				e.Body = excerpt(strings.Join(lines, "\n"), 200, true)
			}
		} else if prompt == "" && strings.TrimSpace(h.Prompt) != "" {
			// Only harness-injected text: describe it, never show the raw XML.
			e.Body = excerpt(harnessSummary(h.Prompt), 200, true)
		} else if injectedOnly(prompt) {
			// An injected block we do not know yet: neutral, never raw markup.
			e.Body = "Continuing on its own"
		}
	case "Stop":
		if h.Active {
			return e, false
		}
		e.Kind, e.Title = "stop", hcExcerpt(h.Reply, 80, false)
	case "PreToolUse":
		// Installed only for the question tools; anything else is ignored.
		if len(h.Questions) == 0 {
			return e, false
		}
		e.Kind, e.Title, e.Body = "question", excerpt(h.Questions[0].Text, 80, false), excerpt(questionOptions(h.Questions), 200, true)
		if len(h.Questions) > 1 {
			e.Title = fmt.Sprintf("%d questions", len(h.Questions))
		}
		if agent == "codex" {
			e.Call = codexCall(h)
		}
	case "PermissionRequest":
		// Moshi shows the command behind an approval so it can be judged from
		// the lock screen.
		tool := h.Tool
		if tool == "" {
			tool = "a tool"
		}
		e.Kind, e.Title, e.Body = "approval", excerpt("Allow "+tool+"?", 80, false), excerpt(h.Command, 200, true)
		if agent == "codex" {
			e.Call = codexCall(h)
		}
	case "PostToolUse":
		// The tool ran after the user answered its question or allowed it in
		// the terminal (the hook only gets here while the daemon marked the
		// session as waiting): the wait ends, the same turn goes on.
		e.Kind = "resume"
		if agent == "codex" {
			if h.Tool == "request_user_input_async" {
				// Returns at once; its answer is the next prompt.
				return e, false
			}
			e.Call = codexCall(h)
		}
		if len(h.Questions) > 0 {
			e.Title = excerpt("Answered: "+h.Questions[0].Text, 80, false)
		} else if h.Tool != "" {
			e.Title = excerpt("Allowed "+h.Tool, 80, false)
		}
	case "Notification":
		switch h.Kind {
		case "permission_prompt":
			e.Kind = "approval"
		case "elicitation_dialog":
			e.Kind = "question"
		default:
			return e, false
		}
		e.Title = hcExcerpt(h.Message, 80, false)
	case "SessionEnd":
		e.Kind = "session_end"
	default:
		return e, false
	}
	return e, true
}

// agentEventFromAgy maps an Antigravity payload to the same event vocabulary.
// Only what the payload proves is declared: a model call is not a user turn, a
// finished question tool is not a new prompt, and Stop is a completion only
// when fullyIdle is true and the termination reason is the normal one.
func agentEventFromAgy(h notifier.AgyHook, getenv func(string) string) (agentEvent, bool) {
	e := agentEvent{Agent: "agy", Session: sessionKey("agy", h.Session), Mux: multiplexer(getenv), Project: projectName(h.Cwd)}
	// Every event carries whatever documented identity it has; the tracker
	// decides with it, never with prompt text or timing alone.
	e.Invocation, e.Steps, e.Step, e.Execution = h.Invocation, h.Steps, h.Step, h.Execution
	switch h.Event {
	case "SessionStart":
		e.Kind = "session_start"
	case "PreInvocation":
		// The explicit request may sit beyond the excerpt: decide on the whole
		// original prompt, then bound only what travels.
		e.Kind, e.Armed, e.Body = "invocation", wantsNotify(h.Prompt), hcExcerpt(h.Prompt, 200, true)
	case "PreToolUse":
		switch h.Tool {
		case "ask_question":
			e.Kind = "question"
			if len(h.Questions) > 0 {
				e.Title, e.Body = excerpt(h.Questions[0].Text, 80, false), excerpt(questionOptions(h.Questions), 200, true)
				if len(h.Questions) > 1 {
					e.Title = fmt.Sprintf("%d questions", len(h.Questions))
				}
			} else {
				e.Title = "Antigravity needs an answer"
			}
		case "ask_permission":
			e.Kind = "approval"
			what := strings.TrimSpace(strings.TrimSpace(h.Action) + " " + strings.TrimSpace(h.Target))
			if what == "" {
				e.Title = "Allow permission?"
			} else {
				e.Title = excerpt("Allow "+what+"?", 80, false)
			}
			e.Body = hcExcerpt(h.Reason, 200, true)
		default:
			// An ordinary tool call proves nothing about waiting for the user,
			// but agy may ask for its permission without any hook event: the
			// daemon watches the step (agy_steps.go) until it closes.
			if h.Step == nil || h.Tool == "" {
				return e, false
			}
			e.Kind, e.Title, e.Body, e.Artifacts = "tool_start", excerpt(h.Tool, 80, false), excerpt(h.Command, 200, true), h.Artifacts
		}
	case "PostToolUse":
		if h.Tool != "ask_question" && h.Tool != "ask_permission" {
			// Another tool's step closed: its watch ends.
			if h.Step == nil {
				return e, false
			}
			e.Kind = "tool_end"
			return e, true
		}
		// The user answered the question or the permission request: the same
		// turn continues.
		e.Kind = "resume"
	case "Stop":
		if !h.HasFullyIdle || !h.FullyIdle {
			// Background work is still running (or the field is missing): the
			// task is not complete, whatever the termination reason says.
			e.Kind = "background"
			return e, true
		}
		// The real agy sends enum names in upper case (lab, round 03: a
		// normal end is NO_TOOL_CALL: the model answered without calling a
		// tool); the documented examples are lower case.
		switch strings.ToLower(h.Termination) {
		case "model_stop", "no_tool_call":
			e.Kind = "stop"
		case "error", "max_steps_exceeded":
			// Deliberately no raw error text: it can name paths or commands.
			e.Kind, e.Title = "failure", "Antigravity stopped with an error"
			if strings.EqualFold(h.Termination, "max_steps_exceeded") {
				e.Title = "Antigravity reached the step limit"
			}
		default:
			// An unrecognised reason is not evidence of success.
			return e, false
		}
	default:
		return e, false
	}
	return e, true
}

// errEventIncompatible is a daemon that rejected the shape of the event, not its
// content: an older daemon refuses route facts it does not know.
var errEventIncompatible = errors.New("agent_event_incompatible")

func postAgentEvent(ctx context.Context, dir string, e agentEvent) error {
	body, _ := json.Marshal(e)
	tr := &http.Transport{DialContext: func(ctx context.Context, _, _ string) (net.Conn, error) { return dialLocal(ctx, dir) }}
	defer tr.CloseIdleConnections()
	req, _ := http.NewRequestWithContext(ctx, "POST", "http://localhost/v1/agent-events", bytes.NewReader(body))
	resp, err := (&http.Client{Transport: tr, Timeout: 2 * time.Second}).Do(req)
	if err != nil {
		return err
	}
	defer resp.Body.Close()
	io.Copy(io.Discard, io.LimitReader(resp.Body, 4096))
	if resp.StatusCode == http.StatusBadRequest {
		return errEventIncompatible
	}
	if resp.StatusCode != 200 {
		return errors.New("agent_event_rejected")
	}
	return nil
}

// postAgentEventCompat posts the event with its route facts and call key. A
// daemon that predates them rejects the event entirely, and the notification
// matters more than the route, so that one answer is retried without them.
func postAgentEventCompat(ctx context.Context, dir string, e agentEvent) error {
	err := postAgentEvent(ctx, dir, e)
	if (e.Source != nil || e.Call != "") && errors.Is(err, errEventIncompatible) {
		e.Source, e.Call = nil, ""
		return postAgentEvent(ctx, dir, e)
	}
	return err
}

type sessionState struct {
	start  time.Time
	armed  bool
	prompt string
	seen   time.Time
	// Antigravity: an execution is running until a Stop says it is fully idle,
	// and a finished execution must not be completed twice by a duplicate or
	// late Stop. Other agents never read these fields. All of them are scalars,
	// so dedup state per session stays bounded.
	running bool
	stopped bool
	started bool
	// heard marks any earlier event for this session, so a SessionStart that
	// arrives after other events is treated as late, not as the session start.
	heard bool
	// Documented counters, monotonic per conversation: a replay cannot move them
	// backwards, and a stale event cannot complete or reopen newer work.
	lastInvocation, lastSteps int
	hasInvocation, hasSteps   bool
	lastStep                  int
	hasStep                   bool
	lastExecution             int
	hasExecution              bool
	// The last tool step whose answer-sheet was already announced.
	resumeStep int
	hasResume  bool
	// The question the agent asked and the user has not answered yet.
	question, options string
	// waiting: the last decided event asked the user (question or approval)
	// and nothing has answered it yet.
	waiting bool
	// waitCall: the codex tool call the wait is about (codexCall); only an
	// event of that call ends the wait.
	waitCall string
	// Read-only inventory identity and outcome: what the last accepted event
	// proved, kept for `inventory`. decide never reads these back, so the
	// notification decisions above stay exactly what they were.
	agent, mux, hcAddress, pane, project string
	hcSession, tmuxSocket                string
	// thread is the agent's raw session id, for the inventory route: the App
	// derives details.session from agent + thread.
	thread              string
	state, stateMessage string
	stateAt             time.Time
}

// tracker holds per-session turn state (in memory: a restart only forgets
// in-flight turns) and the push rate limit shared by all agent events.
type tracker struct {
	mu       sync.Mutex
	sessions map[string]*sessionState
	tokens   float64
	refilled time.Time
}

const maxTrackedSessions = 1024

func newTracker() *tracker { return &tracker{sessions: map[string]*sessionState{}} }

// eventDetails is the relay's v2 agent-event projection (server/agent-event.mjs).
type eventDetails struct {
	Category   string              `json:"category"`
	Agent      string              `json:"agent"`
	Session    string              `json:"session"`
	Title      string              `json:"title,omitempty"`
	Body       string              `json:"body,omitempty"`
	Project    string              `json:"project,omitempty"`
	Visibility string              `json:"visibility"`
	Counts     *liveActivityCounts `json:"counts,omitempty"`
	TotalCount *int                `json:"totalCount,omitempty"`
}

type decision struct {
	Status, ID, Reason string
	Details            *eventDetails
}

// decide maps a hook event to the event to send, or a reason not to.
func (t *tracker) decide(e agentEvent, s settings, now time.Time) decision {
	t.mu.Lock()
	defer t.mu.Unlock()
	key := e.Agent + ":" + e.Session
	st := t.sessions[key]
	if st == nil {
		t.evict()
		st = &sessionState{}
		t.sessions[key] = st
	}
	st.seen = now
	// Inventory identity: whatever route facts the event carries. A codex event
	// carries its terminal or pane; the others only the multiplexer and project,
	// so the inventory falls back to a unique project match for those.
	if e.Agent != "" {
		st.agent = e.Agent
	}
	if e.Mux != "" {
		st.mux = e.Mux
	}
	// The session's project is the first one it reported: a later event from a
	// subfolder or another checkout keeps the name the session started with.
	if st.project == "" {
		st.project = e.Project
	}
	if e.Source != nil {
		st.thread = e.Source.Thread
		if e.Source.HcAddress != "" {
			st.hcAddress = e.Source.HcAddress
		}
		if e.Source.HcSession != "" {
			st.hcSession = e.Source.HcSession
		}
		if e.Source.Pane != "" {
			st.pane = e.Source.Pane
		}
		if socket := tmuxSocketFrom(e.Source.Tmux); socket != "" {
			st.tmuxSocket = socket
		}
	}
	firstSighting := !st.heard
	st.heard = true
	d := &eventDetails{Agent: e.Agent, Session: e.Session, Project: st.project, Visibility: "silent"}
	status, id := "completed", ""
	// A reported execution is final: a replayed or late Stop/failure for it must
	// not complete a newer turn. Background stops are not gated, so a later stop
	// for the same attempt can still finish the task.
	if e.Agent == "agy" && (e.Kind == "stop" || e.Kind == "failure") && e.Execution != nil {
		if st.hasExecution && *e.Execution <= st.lastExecution {
			return decision{Reason: "stale_execution"}
		}
		st.lastExecution, st.hasExecution = *e.Execution, true
	}
	switch e.Kind {
	case "prompt":
		// Any new prompt, including the agent's recorded answer, closes the question.
		st.question, st.options = "", ""
		// A new turn: the previous turn's Stop no longer makes this turn's
		// answer in the terminal (resume) stale.
		st.stopped = false
		st.start, st.armed, st.prompt = now, e.Armed, e.Body
		d.Category, d.Title, d.Body = "task_started", e.Title, e.Body
		id = eventID(key, "prompt", strconv.FormatInt(now.UnixNano(), 10))
	case "session_start":
		if e.Agent == "agy" {
			// SessionStart fires once, before the first invocation. A repeat, or a
			// first SessionStart that arrives after other events, is late: it must
			// not reopen a finished turn or reset its counters.
			if st.started {
				return decision{Reason: "duplicate_session_start"}
			}
			if !firstSighting {
				st.started = true
				return decision{Reason: "late_session_start"}
			}
			st.started = true
		}
		// Antigravity's SessionStart identity is the conversation itself, so a
		// replay after a daemon restart keeps the same durable queue/relay ID.
		// Other agents keep their timestamped ID.
		if e.Agent == "agy" {
			id = eventID(key, "session_start")
		} else {
			id = eventID(key, "start", strconv.FormatInt(now.UnixNano(), 10))
		}
		d.Category = "session_started"
	case "invocation":
		// A model call inside an execution is not a new user turn. The first one
		// starts the turn; later ones (and duplicate deliveries) must not reset
		// its start time or an explicit "notify me" request.
		if e.Agent == "agy" {
			// A turn is newer only when a documented counter advanced. Counters
			// are high-watermarks: a replay that regresses any provided counter is
			// out of order, and a payload with no counters can only start the first
			// turn this daemon sees. An identical prompt is never evidence.
			if e.Invocation == nil && e.Steps == nil {
				if !firstSighting {
					return decision{Reason: "stale_invocation"}
				}
			} else {
				if e.Invocation != nil && st.hasInvocation && *e.Invocation < st.lastInvocation {
					return decision{Reason: "stale_invocation"}
				}
				if e.Steps != nil && st.hasSteps && *e.Steps < st.lastSteps {
					return decision{Reason: "stale_invocation"}
				}
				newer := (e.Invocation != nil && (!st.hasInvocation || *e.Invocation > st.lastInvocation)) ||
					(e.Steps != nil && (!st.hasSteps || *e.Steps > st.lastSteps))
				if !newer {
					return decision{Reason: "stale_invocation"}
				}
				// Keep both high-watermarks monotonic, so a crossed pair (higher
				// invocation, lower steps) cannot later admit an old replay.
				if e.Invocation != nil && (!st.hasInvocation || *e.Invocation > st.lastInvocation) {
					st.lastInvocation, st.hasInvocation = *e.Invocation, true
				}
				if e.Steps != nil && (!st.hasSteps || *e.Steps > st.lastSteps) {
					st.lastSteps, st.hasSteps = *e.Steps, true
				}
			}
		}
		if st.running {
			return decision{Reason: "already_running"}
		}
		st.running, st.stopped = true, false
		st.start, st.armed, st.prompt = now, e.Armed, e.Body
		st.question, st.options = "", ""
		d.Category, d.Title, d.Body = "task_started", e.Title, e.Body
		// Documented counters identify the invocation; the timestamp is only a
		// fallback for payloads that carry none.
		if e.Invocation != nil || e.Steps != nil {
			id = eventID(key, "invocation", agyCounterString(e.Invocation), agyCounterString(e.Steps))
		} else {
			id = eventID(key, "start", strconv.FormatInt(now.UnixNano(), 10))
		}
	case "resume":
		// The user answered the question or the permission request: the wait
		// ends and the same turn keeps running, without restarting its clock.
		if st.stopped {
			return decision{Reason: "stale_event"}
		}
		if e.Agent != "agy" && !st.waiting {
			// Claude's PostToolUse fires for every tool; only one that ends a
			// wait is news.
			return decision{Reason: "not_waiting"}
		}
		if e.Agent == "codex" && (e.Call == "" || e.Call != st.waitCall) {
			// Another call's tool event (a parallel tool, a later command
			// after a denial): the asked call is still unanswered. A stale
			// "Needs you" is better than a missed one.
			return decision{Reason: "other_call"}
		}
		st.waiting = false
		if e.Agent == "agy" && e.Step != nil {
			// PostToolUse repeats the step it followed: a replay for the same step
			// is the same answer, and an older step is out of order.
			if st.hasStep && *e.Step < st.lastStep {
				return decision{Reason: "stale_step"}
			}
			if st.hasResume && *e.Step <= st.resumeStep {
				return decision{Reason: "duplicate_event"}
			}
			st.lastStep, st.hasStep = *e.Step, true
			st.resumeStep, st.hasResume = *e.Step, true
		}
		st.question, st.options, st.running = "", "", true
		d.Category, d.Visibility = "task_started", "silent"
		if e.Title != "" {
			// What the user did: "Answered: <question>" or "Allowed <tool>".
			d.Title = e.Title
		}
		if e.Step != nil {
			id = eventID(key, "resume", agyCounterString(e.Step))
		} else {
			id = eventID(key, "resume", strconv.FormatInt(now.UnixNano(), 10))
		}
	case "tool_start":
		// An agy tool step opened: the daemon watches its status (agy_steps.go);
		// by itself it is no news.
		return decision{Reason: "tool_open"}
	case "tool_end":
		return decision{Reason: "tool_closed"}
	case "denied":
		// The user denied agy's permission request in the terminal (the step's
		// status went from WAITING to CANCELED; agy sends no hook). agy ends the
		// turn and waits for the next instruction: the turn is done (ruling,
		// round 04 G2), silently, and the Needs you ends.
		if st.stopped {
			return decision{Reason: "already_stopped"}
		}
		if e.Step != nil && st.hasResume && *e.Step <= st.resumeStep {
			return decision{Reason: "duplicate_event"}
		}
		st.start, st.armed, st.running, st.stopped = time.Time{}, false, false, true
		st.question, st.options = "", ""
		d.Category, d.Title, d.Body = "task_complete", e.Title, e.Body
		id = eventID(key, "denied", agyCounterString(e.Step))
	case "background":
		// Stop with fullyIdle=false (or the field missing): background work
		// continues, so this is neither completion nor a new activity state.
		if st.stopped {
			return decision{Reason: "already_stopped"}
		}
		return decision{Reason: "background_running"}
	case "failure":
		if st.stopped {
			return decision{Reason: "already_stopped"}
		}
		start := st.start
		if start.IsZero() {
			start = now
		}
		st.start, st.armed, st.running, st.stopped = time.Time{}, false, false, true
		st.question, st.options = "", ""
		status = "failed"
		d.Category, d.Title, d.Body, d.Visibility = "error", e.Title, st.prompt, "banner"
		if e.Execution != nil {
			id = eventID(key, "failure", agyCounterString(e.Execution))
		} else {
			id = eventID(key, "failed", strconv.FormatInt(start.UnixNano(), 10))
		}
	case "session_end":
		delete(t.sessions, key)
		d.Category, id = "session_ended", eventID(key, "end", strconv.FormatInt(now.UnixNano(), 10))
	case "approval", "question":
		if e.Agent == "agy" {
			if st.stopped {
				return decision{Reason: "stale_event"}
			}
			if e.Step != nil {
				// The tool step identifies the request (one tool call per step): a
				// replay at the same step is the same banner, while a later step is
				// a new request even when the text repeats.
				if st.hasStep && *e.Step < st.lastStep {
					return decision{Reason: "stale_step"}
				}
				if st.hasStep && *e.Step == st.lastStep {
					return decision{Reason: "duplicate_event"}
				}
				st.lastStep, st.hasStep = *e.Step, true
			} else if e.Kind == "question" && st.question != "" && st.question == e.Title {
				// No step identity: fall back to the still-open question only.
				return decision{Reason: "duplicate_question"}
			}
		}
		// Someone has to answer: always a banner. Show the command when the
		// hook has one (Codex), else what the user asked for.
		status, d.Visibility, d.Title, d.Body = "attention", "banner", e.Title, e.Body
		if e.Kind == "question" && e.Title != "" {
			st.question, st.options = e.Title, e.Body
		} else if e.Kind == "question" && st.question != "" {
			// Claude's elicitation notification after AskUserQuestion carries no
			// text: keep the question we already have, without a second banner.
			d.Title, d.Body, d.Visibility = st.question, st.options, "silent"
		}
		if d.Body == "" {
			d.Body = st.prompt
		}
		d.Category = map[string]string{"approval": "approval_required", "question": "question"}[e.Kind]
		if e.Agent == "agy" && e.Step != nil {
			// Step plus the exact request: distinct requests stay distinct, a
			// replay after a restart keeps the same ID.
			id = eventID(key, e.Kind, agyCounterString(e.Step), e.Title, e.Body)
		} else {
			id = eventID(key, e.Kind, strconv.FormatInt(now.UnixNano(), 10))
		}
	case "stop":
		if st.stopped && e.Agent == "agy" {
			// A duplicate or late Stop for an execution already reported.
			return decision{Reason: "already_stopped"}
		}
		start, armed, prompt := st.start, st.armed, st.prompt
		st.start, st.armed = time.Time{}, false
		st.running, st.stopped = false, true
		long := !start.IsZero() && now.Sub(start) >= time.Duration(s.LongTurnSeconds)*time.Second
		banner := armed || s.TurnCompletePush == "all" || (s.TurnCompletePush == "long" && long)
		if e.Mux == "" && s.SuppressWithoutMux && !armed {
			banner = false
		}
		if banner {
			d.Visibility = "banner"
		}
		if start.IsZero() {
			start = now
		}
		d.Category, d.Title, d.Body = "task_complete", e.Title, prompt
		if e.Agent == "agy" && e.Execution != nil {
			id = eventID(key, "stop", agyCounterString(e.Execution))
		} else {
			id = eventID(key, "stop", strconv.FormatInt(start.UnixNano(), 10))
		}
		if st.question != "" && e.Agent == "codex" {
			// Codex's async question ends the turn at once: the turn is not done,
			// it waits for the answer. Stay "needs you" (banner already sent).
			status, d.Category, d.Title, d.Body, d.Visibility = "attention", "question", st.question, st.options, "silent"
		} else {
			// Claude, dsh and agy ask inside the turn: an answer given in the
			// terminal fires no prompt hook, and the Stop that follows is the
			// turn ending. It closes the question, so no Needs you outlives it.
			st.question, st.options = "", ""
		}
	}
	switch {
	case d.Category == "question" || d.Category == "approval_required":
		st.waiting = true
		if e.Kind == "question" || e.Kind == "approval" {
			st.waitCall = e.Call
		}
	case e.Kind == "prompt" || e.Kind == "stop" || e.Kind == "session_end" || e.Kind == "invocation" || e.Kind == "resume" || e.Kind == "denied":
		st.waiting, st.waitCall = false, ""
	}
	if state := inventoryStateAfter(d); e.Kind != "session_end" && state != "" {
		// Inventory only: the state this event left the session in. Recorded even
		// when the push below is rate limited, because the agent state is real.
		st.state, st.stateAt, st.stateMessage = state, now, inventoryStateMessage(d)
	}
	if !t.take(s.RateLimitPerMinute, now) {
		return decision{Reason: "rate_limited"}
	}
	d.Counts, d.TotalCount = t.activityCountsLocked(now)
	return decision{Status: status, ID: id, Details: d}
}

// liveActivityCounts is the entire readable multi-session projection of a
// private event. Capture it at decision time so a retried event still describes
// the session state at its original timestamp.
type liveActivityCounts struct {
	Working   int `json:"working"`
	Attention int `json:"attention"`
	Failed    int `json:"failed"`
	Completed int `json:"completed"`
}

func (c liveActivityCounts) total() int {
	return c.Working + c.Attention + c.Failed + c.Completed
}

func (c liveActivityCounts) valid(total int) bool {
	return total >= 0 && total <= maxTrackedSessions && c.Working >= 0 && c.Working <= total &&
		c.Attention >= 0 && c.Attention <= total && c.Failed >= 0 && c.Failed <= total &&
		c.Completed >= 0 && c.Completed <= total && c.total() == total
}

func (t *tracker) activityCountsLocked(now time.Time) (*liveActivityCounts, *int) {
	counts := &liveActivityCounts{}
	for _, st := range t.sessions {
		if now.Sub(st.seen) >= 2*time.Hour {
			continue
		}
		switch st.state {
		case "working":
			counts.Working++
		case "question", "approval":
			counts.Attention++
		case "failed":
			counts.Failed++
		case "done":
			counts.Completed++
		}
	}
	total := counts.total()
	return counts, &total
}

// inventoryStateAfter maps a decision's category to the state a conversation row
// shows. Only categories the tracker actually decided on are listed.
func inventoryStateAfter(d *eventDetails) string {
	switch d.Category {
	case "task_started":
		return "working"
	case "question":
		return "question"
	case "approval_required":
		return "approval"
	case "task_complete":
		return "done"
	case "error":
		return "failed"
	case "session_started":
		return "idle"
	}
	return ""
}

// inventoryStateMessage is the text a row may show: only a question or an
// approval request, never a prompt, a reply or an error body.
func inventoryStateMessage(d *eventDetails) string {
	if d.Category != "question" && d.Category != "approval_required" {
		return ""
	}
	text := d.Title
	if text == "" {
		text = d.Body
	}
	return excerpt(text, 120, false)
}

// trackedConversation is one row of tracker state, read-only. The route facts
// are the identity the inventory joins on: an hc terminal or a tmux pane when
// the event carried one, otherwise mux + project (resolved by the caller).
type trackedConversation struct {
	Agent, Mux, HcAddress, Pane, Project string
	HcSession, TmuxSocket                string
	Thread                               string
	State, Message                       string
	Since, Seen                          int64
}

// inventoryStates snapshots every session the tracker still holds. A `done`
// turn quietly becomes `idle` after a day; `failed` stays until a new turn
// starts, so it is reported as it is.
func (t *tracker) inventoryStates(now time.Time) []trackedConversation {
	t.mu.Lock()
	defer t.mu.Unlock()
	out := make([]trackedConversation, 0, len(t.sessions))
	// A pane or terminal hosts one agent at a time, so sessions that name the
	// same route are the same conversation over time: only the one seen last is
	// still an occupant. Without this, an agent that exits without a session end
	// (agy never reports one) would shadow its own pane until the freshness limit.
	occupants := map[string]int{}
	for _, st := range t.sessions {
		if st.state == "" || st.stateAt.IsZero() || st.seen.IsZero() {
			continue
		}
		state := st.state
		if state == "done" && now.Sub(st.stateAt) >= doneStateDecay {
			state = "idle"
		}
		entry := trackedConversation{Agent: st.agent, Mux: st.mux, HcAddress: st.hcAddress, Pane: st.pane, Project: st.project,
			HcSession: st.hcSession, TmuxSocket: st.tmuxSocket, Thread: st.thread,
			State: state, Message: st.stateMessage, Since: st.stateAt.Unix(), Seen: st.seen.Unix()}
		key := routeKey(st.hcSession, st.hcAddress, st.tmuxSocket, st.pane)
		if key == "" {
			out = append(out, entry)
			continue
		}
		if at, ok := occupants[key]; ok {
			if entry.Seen > out[at].Seen {
				out[at] = entry
			}
			continue
		}
		occupants[key] = len(out)
		out = append(out, entry)
	}
	sort.Slice(out, func(i, j int) bool {
		a, b := out[i], out[j]
		if a.Agent != b.Agent {
			return a.Agent < b.Agent
		}
		if a.HcAddress != b.HcAddress {
			return a.HcAddress < b.HcAddress
		}
		if a.Pane != b.Pane {
			return a.Pane < b.Pane
		}
		return a.Project < b.Project
	})
	return out
}

// allow spends one push from the shared budget (scripts share it with agents).
func (t *tracker) allow(perMinute int, now time.Time) bool {
	t.mu.Lock()
	defer t.mu.Unlock()
	return t.take(perMinute, now)
}

// take is a token bucket: up to perMinute pushes, refilled continuously.
func (t *tracker) take(perMinute int, now time.Time) bool {
	limit := float64(perMinute)
	if t.refilled.IsZero() {
		t.tokens = limit
	} else {
		t.tokens += now.Sub(t.refilled).Minutes() * limit
	}
	if t.tokens > limit {
		t.tokens = limit
	}
	t.refilled = now
	if t.tokens < 1 {
		return false
	}
	t.tokens--
	return true
}

func (t *tracker) evict() {
	if len(t.sessions) < maxTrackedSessions {
		return
	}
	var oldest string
	for k, s := range t.sessions {
		if oldest == "" || s.seen.Before(t.sessions[oldest].seen) {
			oldest = k
		}
	}
	delete(t.sessions, oldest)
}

// agyCounterString renders an optional documented counter for a stable ID.
func agyCounterString(v *int) string {
	if v == nil {
		return ""
	}
	return strconv.Itoa(*v)
}

func eventID(parts ...string) string {
	sum := sha256.Sum256([]byte("agent-event-v1\x00" + strings.Join(parts, "\x00")))
	return hex.EncodeToString(sum[:])
}
