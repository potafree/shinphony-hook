package main

import (
	"context"
	"database/sql"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"net"
	"net.potafree/shinphony/hook/internal/notifier"
	"net/http"
	"os"
	"os/signal"
	"path/filepath"
	"strings"
	"syscall"
	"time"
)

const version = "0.1.0-dev"

// unsafeStateDirectory starts every error the state directory can produce, in
// the CLI and in the background worker, followed by the reason when known. Windows reads it back from the worker's log
// to name the folder owner instead of a timeout (TF 160).
const unsafeStateDirectory = "unsafe_state_directory"

// hookKind reports the hook subcommand this invocation is running as. Every
// agent gets its own name so the installed command decides the payload format.
func hookKind(args []string) (string, bool) {
	if len(args) == 0 {
		return "", false
	}
	switch args[0] {
	case "codex-notify-all", "codex-notify-chain", "claude-hook-all", "dsh-hook-all", "codex-hook-all", "agy-hook":
		return args[0], true
	}
	return "", false
}

// agentEventsNow is the agent-events handler's clock. Only `lab --replay`
// sets it: it shortens the waits between recorded payloads, and this clock
// keeps each turn as long as it was recorded.
var agentEventsNow = time.Now

func main() {
	if len(os.Args) > 1 && os.Args[1] == "task-intent" {
		output, err := taskIntentOutput(os.Args[2:])
		if err != nil {
			fmt.Fprintln(os.Stderr, err)
			os.Exit(1)
		}
		fmt.Print(output)
		return
	}

	if len(os.Args) > 1 && os.Args[1] == "lab" {
		// A developer tool: real agents through a sandboxed Hook, a local relay
		// and a phone sink. It never touches the user's configs or relay.
		os.Exit(labCLI(os.Args[2:], os.Stdout, os.Stderr))
	}
	if kind, ok := hookKind(os.Args[1:]); ok {
		hookCLI(kind, os.Args[2:])
		return
	}
	if err := run(); err != nil {
		var refused attachRefusal
		if errors.As(err, &refused) {
			// attach-event (B7): the App reads the marker, the shell the code.
			fmt.Print(attachRefusalMarker(refused))
			fmt.Fprintln(os.Stderr, err)
			os.Exit(refused.exitCode())
		}
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
}

var superviseWorker = supervise

// validatesOwnArgs: commands that take their own flags and check them, so the
// generic argument-count check in run() leaves them alone.
func validatesOwnArgs(command string) bool {
	switch command {
	case "check-update", "pairings", "update", "app":
		return true
	}
	return false
}

func run() error {
	if err := privateUmask(); err != nil {
		return errors.New("private_creation_policy_failed")
	}
	home, err := os.UserHomeDir()
	if err != nil {
		return errors.New("home_unavailable")
	}
	flags := flag.NewFlagSet(commandName, flag.ContinueOnError)
	dir := flags.String("state-dir", filepath.Join(home, stateDirectoryName), "private local state directory")
	creds := flags.String("credentials-dir", filepath.Join(home, credentialsDirectoryName), "existing private pairing directory")
	minSequence := flags.Int64("min-sequence", 0, "update now when the installed release sequence is below this")
	if err = flags.Parse(os.Args[1:]); err != nil {
		return err
	}
	args := flags.Args()
	if sshPairSelected(args) {
		if !readChannels(*dir).RelayEnabled {
			return errors.New("relay_disabled")
		}
		return sshPairCLI(args[1:], os.Stdin, os.Stdout)
	}
	if len(args) > 0 && args[0] == "trace" {
		// Read-only: prints or exports the event trace ring, never writes state.
		return traceCLI(*dir, args[1:], os.Stdout, time.Now())
	}
	if len(args) > 0 && args[0] == "keys" {
		return keysCLI(args[1:], os.Stdin, os.Stdout)
	}
	if len(args) > 0 && args[0] == "windows-sshd" {
		return windowsSSHDCLI(args[1:], os.Stdout)
	}
	if len(args) > 0 && args[0] == "screen" {
		// The remote screen host in the Hook App: status, and the token
		// handoff (stdin only) with its ack (docs/screen-host.md).
		return screenCLI(*dir, args[1:], os.Stdin, os.Stdout)
	}
	if !filepath.IsAbs(*creds) {
		return errors.New("absolute_credentials_path_required")
	}
	defer setPrivateRepairRoots(*dir, *creds)()
	defer notifier.SetRepairDirectory(*creds, noteStateDirRepair)()
	defer flushStateDirRepairs(*dir)
	if len(args) > 0 && args[0] == "channel" {
		return channelCLI(*dir, args[1:], os.Stdout)
	}
	if len(args) > 1 && args[0] == "setup" && args[1] == "--local-only" {
		return setupLocalCLI(*dir, *creds, args[2:])
	}
	if len(args) == 3 && args[0] == "set" {
		if err = prepareDir(*dir); err != nil {
			return stateDirectoryError(err)
		}
		return setSetting(*dir, args[1], args[2])
	}
	if len(args) >= 1 && args[0] == "notify" {
		os.Exit(notifyCLI(*dir, args[1:], os.Stdin, os.Stderr))
	}
	if len(args) == 1 && args[0] == "get" {
		return printSettings(*dir, os.Stdout)
	}
	if len(args) == 1 && (args[0] == "codex-hooks-status" || args[0] == "trust-codex-hooks") {
		trusted, untrusted, e := codexHookTrust(args[0] == "trust-codex-hooks")
		if e != nil {
			return e
		}
		return json.NewEncoder(os.Stdout).Encode(map[string]int{"trusted": trusted, "untrusted": untrusted})
	}
	// debug-hc-capture is a read-only developer command: it takes an address and
	// an optional event status, so it is the only form with two or three
	// arguments after the command. pairings validates its own (--json --phone P).
	if len(args) < 1 || (len(args) > 3 && !validatesOwnArgs(args[0])) {
		return errors.New("usage: " + commandName + " [flags] init|install-service|uninstall-service|serve|status|doctor|event|sessions|inventory|pairings|version")
	}
	if args[0] == "debug-hc-capture" {
		if len(args) < 2 {
			return errors.New("usage: " + commandName + " debug-hc-capture <address> [completed|failed|attention]")
		}
		// No state directory and no daemon: reads the local core only.
		status := "completed"
		if len(args) == 3 {
			status = args[2]
		}
		return debugHcCapture(os.Stdout, args[1], status)
	}
	if len(args) > 2 || (len(args) == 2 && args[0] != "setup-status" && args[0] != "setup-latest" && args[0] != "attach-event" && args[0] != "attach-recent" && args[0] != "resolve-event") {
		// check-update (--min-sequence N) and pairings (--retire <hostId>) take
		// their own arguments and validate them.
		if !(len(args) > 0 && validatesOwnArgs(args[0])) {
			return errors.New("usage: " + commandName + " [flags] init|install-service|uninstall-service|serve|status|doctor|event|sessions|inventory|pairings|version")
		}
	}
	if args[0] == "version" {
		fmt.Println(hookVersion())
		return nil
	}
	if args[0] == "sessions" {
		return sessionsCLI(os.Stdout)
	}
	if args[0] == "inventory" {
		// Read-only and daemon-optional: the tracker's state comes from the local
		// endpoint when the service runs, the mux rows are printed either way.
		return inventoryCLI(*dir, os.Stdout)
	}
	if args[0] == "diagnose-codex" {
		return json.NewEncoder(os.Stdout).Encode(diagnoseCodex())
	}
	if args[0] == "build-info" {
		return updateBuildInfo()
	}
	if args[0] == "uninstall-codex-hook" {
		m := notifier.Manager{Directory: *creds}
		if err = m.Uninstall("codex"); err != nil {
			return err
		}
		removeCodexLauncher(*dir)
		// Keep the removal: an automatic refresh must not add the agent back.
		return recordAgentUninstall(m, "codex")
	}
	if args[0] == "refresh-integrations" {
		exe, e := serviceExecutable(*dir)
		if e != nil {
			return e
		}
		// Installed agents refresh as before; with the "auto" scope agents
		// detected since setup join here, at most once an hour.
		_, e = refreshIntegrationsAt(notifier.Manager{Directory: *creds}, exe, time.Now())
		return e
	}
	if err = prepareDir(*dir); err != nil {
		return stateDirectoryError(err)
	}
	if args[0] == "task-event" {
		return explicitTaskEvent(*dir, os.Stdin)
	}
	if args[0] == "pairings" {
		mode, in, _, e := parsePairingsArgs(args[1:], os.Stdin)
		if mode != pairingsText {
			if e != nil {
				return printPairings(mode, pairingsAnswer{}, e, os.Stdout)
			}
			// The JSON forms go through the running service: a retire then
			// happens under its delivery lock and its trace records it.
			a, e, ok := pairingsViaService(*dir, in)
			if ok && !(e != nil && e.Error() == "service_outdated" && len(in.RetireProfiles) == 0) {
				return printPairings(mode, a, e, os.Stdout)
			}
			// No service, or an outdated one and only the list asked: this
			// process reads it. A retire beside a running service never.
		}
		// The daemon may be running: the queue is only read for each pairing's
		// last result (and a hand retire drops its pending events).
		var q *queue
		if p := filepath.Join(*dir, "state.db"); privatePath(p, false) == nil {
			if opened, e := openQueue(p); e == nil {
				defer opened.db.Close()
				q = opened
			}
		}
		if mode != pairingsText {
			// No service: this process retires and writes the trace itself.
			if q != nil && len(in.RetireProfiles) > 0 {
				q.trace = openTraceStore(*dir)
				defer q.trace.close()
			}
			return pairingsLocal(*creds, q, mode, in, os.Stdout)
		}
		return pairingsCLI(*creds, q, args[1:], os.Stdout)
	}
	if args[0] == "check-update" {
		min, e := checkUpdateMinSequence(args[1:], *minSequence)
		if e != nil {
			return e
		}
		return checkUpdate(*dir, *creds, min)
	}
	if args[0] == "app" {
		// The Hook App from the signed release: status, install, update.
		return appCLI(*dir, args[1:], os.Stdout)
	}
	if args[0] == "update" {
		// The Hook App's buttons: status, the switch, check and update now.
		return updateCLI(*dir, *creds, args[1:], os.Stdout)
	}
	if args[0] == "configure-updates" {
		return configureUpdates(*dir, os.Stdin)
	}
	if args[0] == "start-update" {
		return startUpdate(*dir, *creds)
	}
	if args[0] == "attach-event" && len(args) == 2 {
		return attachContext(*dir, args[1])
	}
	if args[0] == "attach-recent" && len(args) == 2 {
		return attachRecent(*dir, args[1])
	}
	if args[0] == "resolve-event" && len(args) == 2 {
		c, e := fetchSnapshot(*dir, args[1])
		if e != nil {
			return e
		}
		ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
		defer cancel()
		out, e := resolveHcEvent(ctx, c)
		if e != nil {
			return e
		}
		return json.NewEncoder(os.Stdout).Encode(out)
	}
	if args[0] == "init" {
		fmt.Println(`{"initialized":true}`)
		return nil
	}
	if args[0] == "install-service" {
		return afterServiceInstall(*dir, installService(*dir, *creds))
	}
	if args[0] == "ensure-service" {
		return afterServiceInstall(*dir, ensureService(*dir, *creds))
	}
	if args[0] == "apply-update" {
		return ensureServiceMode(*dir, *creds, true)
	}
	if args[0] == "uninstall-service" {
		return uninstallRequested(*dir)
	}
	if args[0] == "supervise" {
		flushStateDirRepairs(*dir)
		return superviseWorker(*dir, *creds)
	}
	if args[0] == "serve" {
		detachOwnConsole()
		ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
		defer stop()
		client := &http.Client{Timeout: 5 * time.Second, CheckRedirect: func(*http.Request, []*http.Request) error { return errors.New("redirect_refused") }}
		return serve(ctx, *dir, deliver(*creds, client), *creds)
	}
	endpoint := "/v1/status"
	if args[0] == "doctor" {
		endpoint = "/v1/doctor"
	}
	method := "GET"
	var body io.Reader
	if args[0] == "setup-status" && len(args) == 2 && identifier.MatchString(args[1]) {
		endpoint = "/v1/setup/" + args[1]
	}
	if args[0] == "setup-latest" && len(args) == 2 && identifier.MatchString(args[1]) {
		endpoint = "/v1/setup-latest/" + args[1]
	}
	if args[0] == "event" {
		endpoint = "/v1/events"
		method = "POST"
		body = io.LimitReader(os.Stdin, 4097)
	} else if args[0] == "focus-event" || args[0] == "workspace" || args[0] == "pair" || args[0] == "setup" || args[0] == "pairing-status" || args[0] == "reset-profile" || args[0] == "presence" || args[0] == "hc-presence" || args[0] == "rex-presence" {
		endpoint = "/v1/" + args[0]
		method = "POST"
		body = io.LimitReader(os.Stdin, 12289)
	} else if args[0] != "status" && args[0] != "doctor" && !((args[0] == "setup-status" || args[0] == "setup-latest") && len(args) == 2 && identifier.MatchString(args[1])) {
		return errors.New("unknown_command")
	}
	transport := &http.Transport{DialContext: func(ctx context.Context, _, _ string) (net.Conn, error) {
		return dialLocal(ctx, *dir)
	}}
	defer transport.CloseIdleConnections()
	client := &http.Client{Transport: transport, Timeout: 12 * time.Second}
	req, _ := http.NewRequest(method, "http://localhost"+endpoint, body)
	resp, err := client.Do(req)
	if err != nil {
		return errors.New("service_unavailable")
	}
	defer resp.Body.Close()
	data, err := io.ReadAll(io.LimitReader(resp.Body, 8193))
	if err != nil || len(data) > 8192 {
		return errors.New("invalid_service_response")
	}
	fmt.Println(string(data))
	if resp.StatusCode != 200 {
		if code := strings.TrimSpace(string(data)); identifier.MatchString(code) {
			return errors.New(code)
		}
		return errors.New("request_rejected")
	}
	return nil
}
func serve(ctx context.Context, dir string, send sender, credentialDirs ...string) error {
	unlock, err := lockDir(dir)
	if err != nil {
		return err
	}
	defer unlock()
	if exe, e := executablePath(); e == nil {
		recordServingCLI(dir, exe)
	}
	dbpath := filepath.Join(dir, "state.db")
	for _, p := range []string{dbpath, dbpath + "-wal", dbpath + "-shm"} {
		if _, err = os.Lstat(p); err == nil {
			if err = privatePath(p, false); err != nil {
				return err
			}
		} else if !os.IsNotExist(err) {
			return err
		}
	}
	q, err := openQueue(dbpath)
	if err != nil {
		return safeDBError(err)
	}
	defer q.db.Close()
	// The event trace ring (trace.go): written by its own goroutine, never on
	// the answer's critical path, and never a reason to stop the service.
	q.trace = openTraceStore(dir)
	defer q.trace.close()
	q.channels = newChannelRuntime(ctx, dir, q)
	defer q.channels.dispatcher.Close()
	defer traceStateDirRepairs(q.trace)()
	// Waiting markers belong to the tracker of the run that wrote them.
	clearWaiting(dir)
	if len(credentialDirs) > 0 {
		// A pairing the relay keeps answering 401 for is retired (F1b).
		q.retire = notifier.Manager{Directory: credentialDirs[0]}.Retire
	}
	if err = q.initJobs(); err != nil {
		return safeDBError(err)
	}
	jobCtx, stopJobs := context.WithCancel(ctx)
	defer stopJobs()
	var jobDone chan error
	if len(credentialDirs) > 0 {
		exe, e := serviceExecutable(dir)
		if e != nil {
			return e
		}
		jobDone = make(chan error, 1)
		go func(ch chan error) { ch <- jobsWorker(jobCtx, q, notifier.Manager{Directory: credentialDirs[0]}, exe) }(jobDone)
		startUpdateScheduler(ctx, dir, credentialDirs[0], exe, q.trace)
		go func() {
			// Joining agents detected after setup is maintenance, never work for
			// the event handler: the start only adds what is missing and never
			// rewrites an installed agent's config. It must not take the service
			// down either.
			_, _ = joinDetectedAgentsAt(notifier.Manager{Directory: credentialDirs[0]}, exe, time.Now())
		}()
		defer func() {
			stopJobs()
			if jobDone != nil {
				<-jobDone
			}
		}()
	}
	ln, err := listenLocal(dir)
	if err != nil {
		return errors.New("listen_failed")
	}
	defer ln.Close()
	wake := make(chan struct{}, 1)
	mux := http.NewServeMux()
	q.registerContexts(mux)
	q.registerPresence(mux)
	turns := newTracker()
	wakeInventory := func() {}
	registerInventory(mux, func(ctx context.Context) inventory {
		// The daemon holds the only copy of in-memory agent state, so the merge
		// happens here whenever the service runs; the CLI only prints mux rows.
		return buildInventory(ctx, realInventoryOptions(turns.inventoryStates, time.Now()))
	})
	if len(credentialDirs) > 0 && inventoryRelayBase != "" {
		// The phone's view of every paired host, without SSH: a background job
		// with its own goroutine and client, never on the event path. No private
		// pairing means it does nothing at all.
		publisher := newInventoryPublisher(credentialDirs[0], func(ctx context.Context) inventory {
			return buildInventory(ctx, realInventoryOptions(turns.inventoryStates, time.Now()))
		})
		// An event only arms a debounced rebuild through a buffered channel: no
		// listing, no lock and no wait on the path that answers the hook.
		wakeInventory = publisher.Wake
		publisher.Enabled = q.channels.relayAllowed
		sendInventory := publisher.Send
		publisher.Send = func(ctx context.Context, target inventoryTarget, envelope e2eEnvelope) (int, error) {
			q.channels.egress.RLock()
			defer q.channels.egress.RUnlock()
			if !q.channels.relayAllowed() {
				return 0, errors.New("relay_disabled")
			}
			return sendInventory(ctx, target, envelope)
		}
		go publisher.run(ctx)
	}
	q.channels.register(mux, q, wakeInventory)
	if len(credentialDirs) > 0 {
		manager := notifier.Manager{Directory: credentialDirs[0]}
		registerSetup(mux, q, manager, wakeInventory)
		registerPairings(mux, q, manager, wakeInventory)
		events := agentEventsHandler{
			dir: dir, q: q, turns: turns, profiles: manager.Profiles, now: agentEventsNow,
			wakeInventory: wakeInventory,
			// agy's permission prompts: its open tool steps (agy_steps.go).
			steps: newAgyStepWatcher(ctx),
			wake: func() {
				select {
				case wake <- struct{}{}:
				default:
				}
			},
		}
		go events.watchRexStatus(ctx)
		mux.HandleFunc("POST /v1/agent-events", events.ServeHTTP)
		mux.HandleFunc("POST /v1/notify", func(w http.ResponseWriter, r *http.Request) {
			r.Body = http.MaxBytesReader(w, r.Body, 4096)
			d := json.NewDecoder(r.Body)
			d.DisallowUnknownFields()
			var n notifyRequest
			if d.Decode(&n) != nil || d.Decode(new(any)) != io.EOF || !n.valid() {
				http.Error(w, "invalid_notification", 400)
				return
			}
			if !turns.allow(loadSettings(dir).RateLimitPerMinute, time.Now()) {
				json.NewEncoder(w).Encode(map[string]any{"queued": false, "reason": "rate_limited"})
				return
			}
			status, details := n.details()
			payload, _ := json.Marshal(details)
			defer q.channels.guard()()
			local, suppress := q.routeChannels(Event{ID: n.EventID, Status: status}, details, time.Now())
			if suppress {
				json.NewEncoder(w).Encode(map[string]any{"queued": local > 0, "destinations": local, "reason": "relay_disabled"})
				return
			}
			q.profileMu.Lock()
			defer q.profileMu.Unlock()
			profiles, err := manager.Profiles()
			if err != nil || len(profiles) == 0 {
				json.NewEncoder(w).Encode(map[string]any{"queued": local > 0, "destinations": local, "reason": "not_paired"})
				return
			}
			for _, profile := range profiles {
				if _, err = q.enqueueAt(Event{profile, n.EventID, status}, string(payload), time.Now()); err != nil {
					http.Error(w, enqueueErrorCode(err), 409)
					return
				}
			}
			select {
			case wake <- struct{}{}:
			default:
			}
			json.NewEncoder(w).Encode(map[string]any{"queued": true, "destinations": len(profiles) + local})
		})
		mux.HandleFunc("POST /v1/hooks", func(w http.ResponseWriter, r *http.Request) {
			r.Body = http.MaxBytesReader(w, r.Body, 4096)
			d := json.NewDecoder(r.Body)
			d.DisallowUnknownFields()
			var e hookEvent
			if d.Decode(&e) != nil || d.Decode(new(any)) != io.EOF || !(Event{"check", e.ID, e.Status}).valid() {
				http.Error(w, "invalid_event", 400)
				return
			}
			// Old immutable hook binaries may still run in existing Codex sessions.
			// A turn/Stop callback is not evidence that the user's task is done.
			if e.Status == "completed" && e.Trigger != "explicit-task" {
				json.NewEncoder(w).Encode(map[string]any{"queued": false, "reason": "turn_is_not_task"})
				return
			}
			defer q.channels.guard()()
			local, suppress := q.routeChannels(Event{ID: e.ID, Status: e.Status}, nil, time.Now())
			if suppress {
				json.NewEncoder(w).Encode(map[string]any{"queued": local > 0, "destinations": local})
				return
			}
			q.profileMu.Lock()
			defer q.profileMu.Unlock()
			profiles, err := manager.Profiles()
			if err != nil {
				http.Error(w, "pairings_unavailable", 503)
				return
			}
			c := captureContext(r.Context(), e.Source, e.ID, dir)
			if c != nil {
				if err = q.saveContext(c, time.Now().Unix()); err != nil {
					http.Error(w, "context_storage_unavailable", 503)
					return
				}
			}
			for _, profile := range profiles {
				if _, err = q.enqueue(Event{profile, e.ID, e.Status}, time.Now().Unix()); err != nil {
					http.Error(w, enqueueErrorCode(err), 409)
					return
				}
			}
			select {
			case wake <- struct{}{}:
			default:
			}
			location := "unavailable"
			if c != nil {
				location = "resolved"
			}
			json.NewEncoder(w).Encode(map[string]any{"queued": true, "destinations": len(profiles) + local, "contextStatus": location})
		})
	}
	mux.HandleFunc("GET /v1/notify/{id}", func(w http.ResponseWriter, r *http.Request) {
		id := r.PathValue("id")
		if !identifier.MatchString(id) {
			http.Error(w, "invalid_event", 400)
			return
		}
		state, code, err := q.notificationState(id)
		if err != nil {
			http.Error(w, "not_found", 404)
			return
		}
		json.NewEncoder(w).Encode(map[string]string{"state": state, "code": code})
	})
	mux.HandleFunc("GET /v1/doctor", func(w http.ResponseWriter, r *http.Request) {
		entries, err := q.diagnostics()
		if err != nil {
			http.Error(w, "storage_unavailable", 503)
			return
		}
		json.NewEncoder(w).Encode(map[string]any{"schema": 1, "version": hookVersion(), "service": "running", "recent": entries, "deliveryVerified": false, "codexBackend": diagnoseCodex(), "traceFailures": q.trace.failed(), "channels": q.channels.summary()})
	})
	mux.HandleFunc("GET /v1/status", func(w http.ResponseWriter, r *http.Request) {
		counts, err := q.counts()
		if err != nil {
			http.Error(w, "storage_unavailable", 503)
			return
		}
		exe, _ := executablePath()
		creds := ""
		if len(credentialDirs) > 0 {
			creds = credentialDirs[0]
		}
		// One row per supported agent, read-only: a refusal and its reason stay
		// visible without the App triggering any install.
		agents := []agentRecord{}
		if creds != "" {
			if records, e := agentRecords(notifier.Manager{Directory: creds}); e == nil {
				agents = records
			}
		}
		json.NewEncoder(w).Encode(map[string]any{"schema": 1, "version": hookVersion(), "releaseSequence": sequence(), "apiVersion": 2, "setupJobs": len(credentialDirs) > 0, "service": "running", "queue": counts, "deliveryVerified": false, "executable": exe, "credentialsDirectory": creds, "update": updateProgress(dir), "updatesConfigured": updatesConfigured(dir), "agents": agents, "trace": q.trace.status(), "channels": q.channels.summary()})
	})
	mux.HandleFunc("POST /v1/events", func(w http.ResponseWriter, r *http.Request) {
		r.Body = http.MaxBytesReader(w, r.Body, 4096)
		dec := json.NewDecoder(r.Body)
		dec.DisallowUnknownFields()
		var e Event
		if dec.Decode(&e) != nil || dec.Decode(new(any)) != io.EOF || !e.valid() {
			http.Error(w, "invalid_event", 400)
			return
		}
		defer q.channels.guard()()
		local, suppress := q.routeChannels(e, nil, time.Now())
		if suppress {
			json.NewEncoder(w).Encode(map[string]any{"queued": local > 0, "destinations": local})
			return
		}
		inserted, err := q.enqueue(e, time.Now().Unix())
		if err != nil {
			http.Error(w, enqueueErrorCode(err), 409)
			return
		}
		select {
		case wake <- struct{}{}:
		default:
		}
		json.NewEncoder(w).Encode(map[string]any{"queued": true, "duplicate": !inserted})
	})
	server := &http.Server{Handler: mux, ReadHeaderTimeout: 2 * time.Second, ReadTimeout: 3 * time.Second, WriteTimeout: 15 * time.Second, IdleTimeout: 5 * time.Second, MaxHeaderBytes: 4096}
	serverErrors := make(chan error, 1)
	go func() { serverErrors <- server.Serve(ln) }()
	workerCtx, cancel := context.WithCancel(ctx)
	defer cancel()
	done := make(chan error, 1)
	go func() { done <- worker(workerCtx, q, send, wake) }()
	socketGone := watchSocket(workerCtx, dir)
	var outcome error
	select {
	case <-ctx.Done():
	case outcome = <-socketGone:
	case outcome = <-serverErrors:
	case outcome = <-done:
		done = nil
	case outcome = <-jobDone:
		jobDone = nil
	}
	cancel()
	shutdown, c := context.WithTimeout(context.Background(), 4*time.Second)
	defer c()
	server.Shutdown(shutdown)
	if done != nil {
		<-done
	}
	if errors.Is(outcome, http.ErrServerClosed) {
		return nil
	}
	return outcome
}
func worker(ctx context.Context, q *queue, send sender, wake <-chan struct{}) error {
	tick := time.NewTicker(2 * time.Second)
	defer tick.Stop()
	maintenance := time.NewTicker(time.Hour)
	defer maintenance.Stop()
	for {
		select {
		case <-ctx.Done():
			return nil
		default:
		}
		now := time.Now().Unix()
		i, err := q.next(now)
		if err == sql.ErrNoRows {
			select {
			case <-ctx.Done():
				return nil
			case <-tick.C:
			case <-wake:
			case <-maintenance.C:
				if err = q.maintain(time.Now().Unix()); err != nil {
					return safeDBError(err)
				}
			}
			continue
		}
		if err != nil {
			return safeDBError(err)
		}
		if i.Attempts >= 8 {
			if err = q.finish(i, now, result{Code: "attempts_exhausted"}); err != nil {
				return safeDBError(err)
			}
			q.traceDelivery(i, result{Code: "attempts_exhausted"}, time.Now())
			continue
		}
		if err = q.attempt(ctx, i, send, time.Now()); err != nil {
			return safeDBError(err)
		}
		// Bound throughput, including a backlog of permanently invalid credentials.
		select {
		case <-ctx.Done():
			return nil
		case <-time.After(100 * time.Millisecond):
		}
	}
}
