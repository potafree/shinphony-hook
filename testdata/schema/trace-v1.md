# Trace format v1 (public)

One event gets one trace, from the Hook through the relay to the App. A trace is
a list of **records**, one JSON object per step. A **bundle** is one exported
window of records from the Hook and the App; a bundle with an `expect` is a test
that both harnesses replay (`replay_test.go` in ShinphonyHook,
`flutter_test/replay_test.dart` in Shinphony).

Machine-readable: [`trace-v1.schema.json`](trace-v1.schema.json) (JSON Schema
2020-12; the root is a bundle, `$defs/record` is one record). The reason lists
below and the schema's enums are the same list; `trace_schema_test.go` fails when
they drift from the Go code.

Iteration: `iter-20261119-1600-trace-replay` (plan in the Shinphony repo).

## Record

```json
{"v":1,"at":"2026-11-19T05:56:05.000000000Z","layer":"hook","event":"05bd97b5…","session":"3d1c25ed3d987a5f3c7bef99e08c918c",
 "step":"route","outcome":"ok","data":{"multiplexer":"hc","window":"t7","title":"claude-shinsoku"}}
```

| field | type | meaning |
|---|---|---|
| `v` | `1` | format version |
| `at` | string | RFC 3339 UTC time. The Hook writes nanoseconds (replay needs the exact instant: event IDs hash it); the App may write milliseconds. |
| `layer` | `hook` \| `relay` \| `app` | who did the step. `relay` records are written by the Hook from the relay's HTTP answer. |
| `event` | string | the event ID (64 lowercase hex) the Hook decided. An input that never became an event (refused, or skipped by `decide`) gets `in-` + 16 hex, unique per input. |
| `session` | string, optional | the agent session key `details.session` (32 hex, `testdata/session_keys.json`). Absent when the input was unreadable. |
| `step` | string | one of the layer's steps (below). |
| `outcome` | `ok` \| `skip` \| `fail` \| `retry` | `ok`: the step did its job. `skip`: deliberately not done. `fail`: wanted to and could not. `retry`: failed, will be tried again. Every `skip`, `fail` and `retry` has a `reason`. |
| `reason` | string, optional | a code from the step's closed list (below). Required unless `outcome` is `ok`; an `ok` may carry an informational reason (`deliver.queued`, `route.trimmed.title`). |
| `data` | object, optional | step data (below). Redacted on output (see Redaction). |

Records of one event are written in step order. Delivery is per pairing, so an
event has one `deliver` (+ `relay`) pair per pairing and per attempt.

### Steps and reasons

Reason codes are `<step>.<code>`, except relay refusals (`relay.<error>`) and
the trimmed-route family (`route.trimmed.<field>`). A new code is added here, in
the schema and in the code in the same change.

#### layer `hook`

| step | when | `data` |
|---|---|---|
| `input` | the daemon received `POST /v1/agent-events`, or derived an event itself (agy's step status, `agy_steps.go`) | `{"event": <the agent event as posted>}` (`source` included); a derived event adds `"from":"agy_step"` and the `"status"` read |
| `normalized` | after `cleanRoute` and `valid()` | `{"agent","kind","mux","source": bool, "dropped": [field…]}` |
| `decision` | after `decide` | `{"status","category","visibility","title","body","project"}` |
| `watch` | the daemon's watch of an open agy tool step could not prove its status (`agy_steps.go`; no event is made) | `{"step","why"?,"status"?,"open"?}` |
| `route` | after the tap route capture (handler), and again at delivery when the Live Activity route was trimmed | ok: the projection `{"agent","thread","multiplexer","session","window","title","parent","parentTitle","space"}` plus `"hc":{"createdMs"}` for hc, `"rex":{"instance","session","block"}` for Rex (`multiplexer` `rex`, `window` the block id), and `"agentStart":"cache"` when `ps` could not read the agent process's start time and the one read for an earlier event of the same pid and thread was used (absent: read now); the capture's ok record also carries `"binaryChanged": bool` (below) |
| `channel` | local channel delivery | `{"type","mode"}` (provider and routing policy) |
| `deliver` | handler: queued (`{"destinations"}`); worker: one send to one pairing | `{"pairing","code","attempt","push"?}`; `push` is the push as the phone opens it (below) |
| `presence` | a phone's viewing lease changed: `POST /v1/presence` (tmux) or `POST /v1/hc-presence` (hc) or `POST /v1/rex-presence` (Rex) started or cleared it, or the Hook found it expired | `{"kind": "tmux"\|"hc"\|"rex", "pane"?, "expires"?, "cleared"?}` (below) |
| `rex` | the Hook read a Rex Program Status event (OSC 7501) from the local Rex server (`rex events --all --json`) | `{"block","id","state","kind"?,"app"?,"owner"?,"shadowedBy"?,"instance","rexSession","updatedAt"}` (`shadowedBy` on `rex.status_shadowed`: `app`, `owner_name` (then `owner` is the record's `owner.name`) or `agent_session`) (the replay feeds these back as the Rex event) (`rex.status_removed`: `{"block","reason"}`); never the status text. The watcher itself: `rex.subscribed` `{"instance","rex"}`, `rex.unavailable` `{"stage","cause","rex","ms"?,"exitCode"?,"errno"?}` (`stage` `probe` (`rex --autostart=false server status --json`, `ms` its duration) or `stream` (`rex events`); `cause` `not_found`, `start_failed` (`errno` when Windows or the OS gave one), `timeout`, `not_running`, `access_denied`, `exit` (`exitCode`), `ended` (the stream closed with exit 0), `bad_reply`, `bad_endpoint` (an endpoint this platform does not use); `rex` how the executable was found: `path`, `program_files` (Windows `%ProgramFiles%\Rex Server\rex.exe`), `fallback` (a unix default location), `default` (none found, bare `rex`)); never a path, pipe name or Rex output. One record per change of (stage, cause, exitCode, errno, rex): a Rex that stays down is traced once until it answers; every subscription is traced; these records have no session A delivered status (`rex.status`) is followed by `decision`, `route` and `deliver` records under its event id (`eventID("rex-status", instance, block, id, state, updated_at)`); the route's `agent` is `rex`, `thread` the block uuid |
| `state_dir` | the Hook found its state or credentials folder (or a file in them it checks) owned by this account, not a reparse point, with access entries for other accounts, and put back the protected this-account-only access list it creates (Windows; e.g. a group the Codex CLI sandbox setup added) | `{"removed": [name…], "files": n}`: the account names of the removed entries (`self` for an entry of this account that was not a plain allow, `unknown` when the name cannot be read), and how many regular files directly inside the repaired folder also had entries of their own removed (same rules: not a reparse point, one link, owner); nothing else. One record per repaired folder, not per file |
| `update` | the service ran its own update check (`check-update` started by the service itself, outside the service it may replace: a systemd scope on Linux, its own session on macOS, out of the task's job on Windows), once a day at a fixed local time in 03:00–05:00 (the minute from the pairing's host id) and once 2 min after the service starts when the last successful check is older than 24 h | `{"trigger","sequence","installed"}` on `update.checked` (`trigger` `start` or `daily`; `sequence` the newest release in the signed metadata as the state file records it, `installed` this running Hook's); `{"trigger","cause"}` on `update.skipped` (`cooldown`: the state file's next check is later; `busy`: another check-update, e.g. the App's, holds the update lock; `not_configured`: the install has no update policy) and `update.failed` (`cause` one of `not_configured`, `disabled`, `invalid_state`, `downgrade_refused`, `identity_mismatch`, `incompatible_release`, `download_refused`, `apply_failed`, `timeout`, `tls`, `http`, `network`, `metadata_expired`, `metadata_invalid`, `launch_failed`, `other`); never a URL, path or error text. A check that replaces the service is not traced by the service it stopped; no record when the policy is disabled or the Hook was uninstalled; no session |

| step | reasons |
|---|---|
| `input` | `input.invalid_json` (unreadable, unknown field or over 4 KiB), `input.invalid_event` (`valid()` refused it) |
| `normalized` | `normalized.no_source` (ok: no route facts), `normalized.route_facts_dropped` (ok: `cleanRoute` dropped malformed facts; `data.dropped` names them) |
| `decision` | `decision.stale_execution`, `decision.duplicate_session_start`, `decision.late_session_start`, `decision.stale_invocation`, `decision.already_running`, `decision.stale_event`, `decision.stale_step`, `decision.duplicate_event`, `decision.duplicate_question`, `decision.already_stopped`, `decision.background_running`, `decision.rate_limited`, `decision.not_waiting` (Claude's PostToolUse of a tool that ended no question or approval), `decision.other_call` (a codex PostToolUse of another tool call than the one the session waits on: the wait stays), `decision.tool_open` (an agy tool step opened: the daemon watches its status), `decision.tool_closed` (its PostToolUse) |
| `watch` | skip: `watch.agy_db_unknown` (`data.why`: `not_agy_layout`, `no_db`, `not_a_file`, `not_owned` (not the user's own file), `open_failed`, `unknown_schema` (no `steps` table with `idx` and `status`), `read_failed`), `watch.agy_status_unknown` (a status value this Hook does not know: `data.status`), `watch.limit` (16 steps already watched) |
| `route` | skip: `route.no_source`, `route.not_requested` (no hc facts, and tmux only routes questions); fail: `route.invalid_thread`, `route.no_managed_binary`, `route.hc_invalid_address`, `route.hc_invalid_socket`, `route.hc_unavailable`, `route.hc_hello_failed`, `route.not_in_mux` (the core does not know the terminal), `route.agent_not_under_pane`, `route.agent_start_unknown` (the start time cannot be read and was never read for this pid and thread), `route.hc_target_invalid`, `route.tmux_invalid_pane`, `route.tmux_invalid_env`, `route.tmux_invalid_socket`, `route.tmux_unavailable`, `route.tmux_bad_reply`, `route.tmux_pane_mismatch`, `route.storage_unavailable`, `route.rex_invalid_block` (`REX_BLOCK` is not a block id), `route.rex_unavailable` (no local Rex server answers `server status` on a Unix socket, or on a named pipe on Windows), `route.rex_bad_reply`; at delivery (ok): `route.trimmed.parentTitle`, `route.trimmed.space`, `route.trimmed.parent`, `route.trimmed.title`, `route.trimmed.rex`, `route.trimmed.session` (a Rex route drops its `rex` identity, then its session label, to fit the Live Activity bound; the alert route keeps both) (the first field trimmed; `data.trimmed` lists all), fail: `route.live_route_dropped` (the Live Activity route could not be sealed) |
| `presence` | ok: `presence.active` (a lease started: no unexpired lease of that profile on that target or tty before; renewals are not recorded; `data.expires`), `presence.inactive` (an `active:false` arrived; `data.cleared`), `presence.expired` (a lease that ran out, found by the next viewing check or the daemon's cleanup) |
| `rex` | ok: `rex.status` (a new state of a block no agent hook owns: queued; working → `task_started` silent, blocked → `question` (kind `question`) or `approval_required`, done → `task_complete`, error → `error`), `rex.status_removed` (Rex cleared records: they are forgotten, the next report is a new transition); skip: `rex.status_shadowed` (an agent hook owns the block: the record's app, effective_app or owner.name is an agent our hooks cover, or an agent session reported from this block and has not ended), `rex.status_repeated` (the block's record already has this state: a re-sent or replayed record, or a Hook restart), `rex.status_idle` (idle is stored, not sent); watcher: ok `rex.subscribed` (the Hook subscribed to the local Rex server's events), fail `rex.unavailable` (the server probe or the event stream failed; retried every 30 s) |
| `state_dir` | ok: `state_dir.repaired` (the extra entries were removed and the folder or file passed the check again; written by the service, or by the command that repaired it when the service was not running) |
| `update` | ok: `update.checked` (the check ran to the end: no newer release, or one was applied and the service survived); skip: `update.skipped` (cooldown, another check holds the lock, or no update policy); fail: `update.failed` (the check or its launch failed; the next try is the next daily time) |
| `channel` | `channel.sent`, `channel.timeout`, `channel.http_4xx`, `channel.http_5xx`, `channel.network_error`, `channel.missing_env`, `channel.blocked_host`, `channel.invalid_config`, `channel.invalid_response`, `channel.queue_full`, `channel.shutdown` |
| `deliver` | fail: `deliver.free_daily_limit`; skip: `deliver.free_daily_limit_cached`, `deliver.relay_disabled`; ok: `deliver.queued`, `deliver.accepted`, `deliver.viewing_silent` (the phone is viewing the pane: this banner event is sent silent, recorded before the send's own `deliver` record; `data.visibility` is the visibility it was queued with; a silent event of a viewed pane is sent unchanged with no such record); skip: `deliver.actively_viewing` (the phone is viewing the pane and the row was queued without details by an older binary, so there is nothing to send silent), `deliver.pairing_reset`, `deliver.rex_private_only` (skip: a Rex status event never goes to a plain pairing; its text would reach the relay in plaintext), `deliver.relay_v1_silent_dropped`; fail: `deliver.pairings_unavailable`, `deliver.enqueue_failed`, `deliver.invalid_event`, `deliver.credential_unavailable`, `deliver.invalid_credential`, `deliver.e2e_failed`, `deliver.relay_v1_e2e_unsupported`, `deliver.relay_refused`, `deliver.attempts_exhausted`; skip: `deliver.pairing_retired` (the pairing's credential moved to `retired/` and its pending events are dropped; nothing is sent to it afterwards. Either the relay answered 401 `unauthorized` for it 3 times in a row over at least 10 minutes (`data.unauthorized`: 3), or the user retired it (`pairings --retire-profile` / `--stdin`, iter-20261130-pairing-replace; `data.by`: `user`, and the record's `event` is `in-` + 16 random hex since no event is behind it). `data` is `{host, code: "pairing_retired", unauthorized? , by?}`; never a profile, tag or token); retry: `deliver.network_unavailable`, `deliver.invalid_response`, `deliver.relay_unavailable` |

`data.host` (worker `deliver`) is the pairing's host: the first 12 hex of SHA-256 of its `hostId`, the same
value the App writes in its `push` records. `data.pairing` is `private` (sealed), `private+lines` (sealed, Live Activity
lines in the clear) or `plain`. `data.code` is the delivery result code the
outbox stores (`accepted`, `http_400`, `e2e_payload_too_large`, …).

`data.push` (worker `deliver`, whenever the request was built) has the shape of
a push in `testdata/pipeline/*.json`:
`{"eventId","status","category","silent","details":{"category","agent","session","title"?,"body"?,"project"?,"visibility","lines"?,"route"?},"liveActivityRoute"}`.
`details` is the opened alert plaintext and `details.route` its tap route;
`liveActivityRoute` is the opened Live Activity route, `null` when there is none
or it could not be sealed (`route.live_route_dropped`). For a `plain` pairing
the relay's `context` (without `preview`) is both routes and `lines` come from
the preview. Text inside is redacted like any other text.

`route` ok data never carries the route's `route` (it is the record's `event`),
`binary` or `preview`. `binaryChanged` (on the capture's ok record, not on the
delivery-time `route.trimmed.*` record) is `true` when the Hook binary that
captured this route is not the one that captured the previous routed event of
the same pane, `false` when it is the same or the pane had no routed event in
the last 24 hours. The binary itself (name, path, digest) is never recorded.
Records written before this field have none: a reader leaves it free.

`presence` records (iter-20261126-mt-trace2) belong to no event: `event` is
`in-` + 16 hex, unique per record, and `session` is absent. One record per lease
change, from the Hook's own lease table (a renewal of an unexpired lease on the
same target or tty is not a change: the phone renews every 10 s while it views
a pane, and the ring holds 2000 records) (one lease per pairing profile; the
profile is not recorded):

| reason | `data` |
|---|---|
| `presence.active` | `{"kind", "pane"?, "expires"}`: `expires` is the end of the lease as it started, Unix milliseconds (renewals extend it unrecorded) |
| `presence.inactive` | `{"kind", "pane"?, "cleared"}`: `cleared` is `false` when the message cleared nothing (a late `active:false` for an older target, or no lease) |
| `presence.expired` | `{"kind", "pane"?}` |

`kind` is `hc`, `tmux` or `rex`. `pane` is the hc terminal address or the Rex
block id (as a route's `window`), for hc and Rex only; a tmux lease names the phone's client, not a pane (the
viewing check asks tmux which pane that client shows), so tmux records carry no
`pane`. A lease that expires is recorded once, when the Hook deletes it. No
host, user, path or tty is recorded.

#### layer `relay` (recorded by the Hook)

| step | when | `data` |
|---|---|---|
| `accept` | the relay answered 200/202 `accepted` | `{"status": 202, "host", "duplicate"?: true, "live"?: "took"\|"kept"\|"older_event"}` (`host`: the pairing's trace host, as in its `deliver`; `live` below) |
| `refuse` | the relay answered 4xx/5xx | `{"status", "host", "error", "field"?}`: `error` is the relay's code, `field` the relay's `reason` (the field that failed, for example `context.agent`) |

| step | reasons |
|---|---|
| `accept` | ok: `relay.live_older_event` (informational: the relay took the event, and kept its Live Activity on a newer event than this one, which arrived late; `data.live`) |
| `refuse` | `relay.invalid_fields`, `relay.invalid_context`, `relay.invalid_details`, `relay.invalid_e2e`, `relay.e2e_too_large`, `relay.invalid_host_ref`, `relay.invalid_event`, `relay.unauthorized`, `relay.event_conflict`, `relay.rate_limit`, `relay.free_daily_limit`, `relay.unavailable` (5xx, 408), `relay.other` (any other code; `data.error` keeps it) |

**Event time (`at`).** The Hook sends each event's own time with it: `at`, integer milliseconds, the time the
Hook took the event in (never the time of a send; a retry keeps it). The relay orders the Live Activity by it:
an event older than the one the activity shows (a retry that arrived late) never takes the activity back, for a
turn or a lifecycle event; its notification is sent as usual, and the relay answers
`{"accepted": true, "duplicate": false, "live": "older_event"}`. The per-session rows the Live Activity
aggregates follow the same rule: an older event neither rewinds a session's row nor deletes it, and a
`session_ended` keeps the session's time so an older event cannot bring it back (relay log
`session.older_event`). A time more than 60 s ahead of the relay's clock
counts as now + 60 s. An event without `at` (an older Hook) is shown in arrival order, as before; so is the first
event after it. The relay refuses an invalid `at` (not a positive integer) with `invalid_fields` / `fields.at`. A
relay that predates `at` refuses the field (`invalid_fields`, `fields.at` or no reason): the Hook sends the
event once more without it, and its worker `deliver` record says `"atRefused": true`. Worker `deliver` records
carry `data.at`.

**Live Activity decision (`live`).** On an accept that is not a duplicate, the relay answers what the
event did to the Live Activity that follows this host: `took` (the event is now the one the activity
shows), `kept` (the activity stayed on another event: a lifecycle event of another session, or a lifecycle
event without a readable session), `older_event` (above). No `live` when no activity follows this host
when the event arrives (an activity the relay starts for this event, `maybeAutoStart`, comes after the
decision). Relays before iter-20261126-mt-trace2 answer only `older_event`; a Hook records `took` and
`kept` as it reads them, and only `older_event` carries a reason.

The relay answers a refusal as `{"error": "<code>", "reason": "<field>"}`.
`reason` is optional and only names a field (`context.<key>`,
`details.<key>`, `e2e.<key>`, `fields.<key>`); old Hooks ignore it.

#### layer `app` (the App worker owns this list)

| step | meaning |
|---|---|
| `push` | `TaskPushTap.parse` read a push |
| `row` | a Home row was recorded, replaced, expired or removed |
| `tap` | the user tapped a notification, a Live Activity or a row |
| `plan` | `planTaskTap` |
| `decide` | `decideTaskTap` kind + reason |
| `execute` | `executePushTap`; `execute.opened` carries `data.tab.id` (below) |
| `connect` | a reconnect attempt and its outcome (D8/D9) |
| `shown` | what the shell showed: tab focused, list with note, banner, picker auto-pick |
| `revoke` | the App revoked (or held back revoking) a host it has no server for (`POST /v1/hosts/revoke`); `data.host`, `data.activityEnded` |
| `notify` | the App swept or cleared delivered "Needs you" notifications of sessions that moved on (B10, H-clean) |
| `unlock` | one Face ID decision of the App before a credential is used: a prompt, a reuse of the open unlock, or a refusal to prompt (iter-20261128-faceid) |
| `app` | the App process: a cold start, leaving and coming back to the foreground (iter-20261128-faceid-trace) |
| `device` | the phone locked or unlocked while the App ran (protected data went away or came back) |

App reasons are a closed list too (Shinphony `lib/src/tap_trace.dart`,
`TapReason`; the App's test compares it with this schema):

| step | reasons |
|---|---|
| `push` | `push.invalid`, `push.context_mismatch`, `push.answer_dropped`, `push.host_unknown` (skip: the push or Live Activity names a host the phone has no server for; `data.host`) |
| `row` | `row.recorded`, `row.replaced`, `row.late`, `row.expired`, `row.gone`, `row.read`, `row.read_older`, `row.snapshot`, `row.snapshot_refused`, `row.no_event` (skip: a Live Activity tap that names no event, the activity still showing the app's own Following content; no row is recorded), `row.entry_read` (one per host each time Home comes on screen or the app resumes on it: ok, skip or fail; `data.result` is `read`, `no_inventory`, `failed`, `paced`, `needs_prompt`, `cancelled` or `in_flight`; the event id is salted from the host, the host itself is not recorded) |
| `tap` | `tap.notification`, `tap.live_activity`, `tap.row` |
| `plan` | `plan.plain_context`, `plan.route_opened`, `plan.context_json`, `plan.no_route`, `plan.route_unopened`, `plan.route_unreadable`, `plan.private_no_route` |
| `decide` | `decide.host_unknown`, `decide.front_pane`, `decide.list_pane`, `decide.front_route`, `decide.session`, `decide.session_gone`, `decide.unreachable`, `decide.front_live`, `decide.list_live`, `decide.list_private`, `decide.dialog` |
| `execute` | `execute.opened`, `execute.front`, `execute.list`, `execute.tab_closed`, `execute.ignored`, `execute.dialog_declined`, `execute.gated`, `execute.not_alive`, `execute.host_removed` |
| `connect` | `connect.alive`, `connect.mosh`, `connect.probe_failed`, `connect.reconnected`, `connect.elsewhere`, `connect.not_front`, `connect.needs_prompt`, `connect.failed`, `connect.host_wait`, `connect.host_unreachable`, `connect.open_gone`, `connect.attach_refused`, `connect.target_dropped` (fail: a tab lost its remote target and is a plain shell now; `data.cause` is `restored_push_target`, `pro_required`, `target_unavailable` or `target_unnamed`, plus `mux`, `address`?, `push`?), `connect.entitlement_wait` (a connect that needs the multiplexer entitlement waited for StoreKit's first answer; `data.access` is `yes`, `no`, or `unknown` when the bound ran out, `data.ms`), `connect.ensure` (the one ensure-connected path; `data.trigger` is `return`, `focus`, `tap`, `retry` or `restore`; ok: connected; skip: held, `data.held` is `user_disconnected`, `needs_prompt` (a return never prompts), `background`, `pending`, `prompting` (a focus or tap handed its login prompt to the workspace), `prompt_declined` or `left` (that prompt was cancelled, or the user left the tab first); fail: `data.cause`), `connect.ssh_failed` (one SSH connect, channel or SFTP failure; `data.flow` is `terminal`, `picker`, `hook_page`, `notification_setup`, `upload` or `other`, `data.stage` is `jump`, `target`, `channel` or `sftp`, `data.cause` is from the closed list `dns`, `refused`, `unreachable`, `reset`, `closed`, `kex_failed`, `timeout`, `auth_timeout`, `host_key_changed`, `host_key_untrusted`, `host_key_signature`, `auth_rejected`, `face_id_cancelled`, `face_id_locked`, `face_id_unavailable`, `unlock_needed` (no prompt was allowed and the unlock was closed), `unlock_interrupted` (the key operation or protected password read could not finish because the App was not active, e.g. the return transition outlasted the bounded wait), `password_unavailable`, `key_unavailable`, `ssh_missing`, `channel_refused`, `sftp_permission`, `sftp_missing`, `sftp_no_space`, `sftp_failed`, `local`, `other`, prefixed `jump_` at the jump stage (never the two `unlock_` causes, which are about the phone, not the hop); `data.attempt` 1 or 2; retry: one automatic retry follows (transient cause before any credential was used), fail: none) |
| `revoke` | `revoke.sent` (ok: the relay accepted the revoke), `revoke.failed` (fail: relay or network error; stays queued), `revoke.held` (skip: the server list has not loaded, or the host is mid-pairing) |
| `notify` | `notify.sweep` (a sweep of the delivered notifications; `data.trigger` is `launch`, `resume` or `learned`, plus the counts `data.delivered`, `data.removed`, `data.kept`), `notify.held`, `notify.cleared`, `notify.kept_newer`, `notify.kept_unknown`, `notify.kept_no_session`, `notify.kept_still_asks` (the session's newest fact asks, so its Needs you banners stay), `notify.remove_failed` |
| `unlock` | `unlock.prompted` (ok: Face ID or the passcode was asked and confirmed), `unlock.reused` (ok: the open unlock covered it, no prompt), `unlock.refused` (skip: no prompt was allowed, e.g. background work with a closed unlock; nothing was shown), `unlock.cancelled` (fail: the prompt was cancelled or failed). `data` is `{flow, credential, policy, background?}`: `flow` `connect`, `discovery`, `setup`, `update`, `check`, `key_install`, `settings` or `other`; `credential` `key` (an imported key), `device_key` (Secure Enclave) or `password` (a password saved with Face ID); `policy` `every_connection`, `once_per_unlock`, `keep_while_open`, `always_ask` (the key's own setting) or `per_read` (a protected password asks on each read); `background` true for work the user did not start. Never a key id, host or name `unlock.system_prompted` (ok: a device key signed with a cached confirmation, but the App went inactive during the signature or it took over 1 s, so iOS most likely showed Face ID itself; `data.cached_age_s`, `data.inactive`, `data.slow`). Prompts, cancels and refusals add `data.why` and, when this process confirmed before, `data.age_s` (the age of that confirmation). `why`: `cold_start` (no confirmation yet in this process), `expired` (Keep unlocked: the chosen hours ran out), `closed_lock` (the phone locked, or Lock now), `closed_away` (the App was away longer than the timeout), `closed_settings` (Security settings changed), `policy_every` (Every connection), `always_ask_key` (the key's own setting), `per_read_password` (a protected password asks on each read), `device_key` (a device key whose signer gave no reason), `native_cache_empty` (the App's unlock was open but the device key signer had none; `data.native` says why). Device keys take `why` from the signer. A device key refusal or cancel adds `data.fail`, the signer's own reason: `request_background`, `request_locked`, `request_not_active`, `inactive_wait_timeout` (the request arrived while the App was inactive and it did not become active within the bound), `inactive_timeout`, `background`, `device_locked`, `lock_now`, `not_foreground`, `released`, `epoch_changed`, `expired_reply`, `expired_handoff`, `invalid_handoff`, `operation_not_active`, `concurrent_request`, `user_cancelled`, `system_cancelled`, `context_cancelled`, `locked_out`, `unavailable`, `authentication_failed`, or `other`. A device key `unlock.reused` adds the signer's facts: `data.age_s` (age of the cached confirmation), `data.ms` (milliseconds the Secure Enclave signature itself took), `data.inactive` (the App went inactive during that signature), `data.wait_ms` (milliseconds the App then waited for `active` before delivering it, bounded by 10 s; a wait alone never makes an `unlock.system_prompted`). |
| `app` | `app.launched` (once per process start; `data.since_last_record_s`, the time since the newest record an earlier process kept, and `data.prev`, that process's last `app.*`/`device.*` record or `none`; `data.clean` is true when it was `app.background` or `device.locked`, i.e. iOS most likely ended a suspended App), `app.background` (the App left the foreground), `app.foreground` (it came back; `data.away_s`). Only changes are recorded |
| `device` | `device.locked`, `device.unlocked`; no data. Only changes are recorded |
| `shown` | `shown.tab_focused`, `shown.workspace`, `shown.list`, `shown.list_with_note`, `shown.auto_pick`, `shown.picker_choice`, `shown.question_sheet`, `shown.answer_typed`, `shown.dialog` |

Seconds in `unlock`, `app` data (`age_s`, `cached_age_s`, `since_last_record_s`, `away_s`) are buckets: the value is the lower bound of 0, 10, 60, 300, 600, 900, 1800, 3600, 14400, 28800 or 86400 s. `unlock`, `app` and `device` records keep their own newest 150 across launches besides the 200 general ones.

Every `connect.failed` (and `connect.open_gone`) names `data.cause`: `timeout`, `socket`, `auth`, `password`, `host_key`, `target_gone`, `pro_required`, `push_target` (a return never replays a push target), `needs_password`, `needs_unlock`, `storage` (the saved login could not be read), `cancelled` or `other`. A refused attach has its own record, `connect.attach_refused`. A target tab adds `{mux, address?, attempts}`; `via: "return"` marks a return reconnect.

`data.tab.id` (iter-20261126-mt-trace2) is an App-local counter, a positive
integer given to each terminal tab when it is created and never reused while
the App runs (not stored, not personal). `execute.opened` and
`shown.tab_focused` carry it next to `data.tab.name`: the tab the tap opened or
focused, so a reused tab and a second tab on the same pane differ. Records
written before it have none.

An `ok` app record may carry an informational reason (`push.context_mismatch`
and every `decide.*`, `execute.*`, `row.*` and `shown.*`). App records never
carry a host, user, path or text: `data` holds ids, states, a pane
`{mux, name}` and counts. An app event that is not a Hook event uses
`in-` + 16 hex.

## Redaction (M84)

Everything that leaves the machine (`trace` output and `trace --export`) is
redacted. The ring on disk is local daemon state, private like `state.db`
(0600, in the state directory), and holds what the daemon saw.

- **Paths** become `<home>/<rel>` under the home directory, `<repo>/<rel>`
  under a known project root, and otherwise `<path:` + 8 hex of their SHA-256
  + `>`. A tmux `TMUX` value keeps its `,pid,index` tail.
- **Hosts and users** become `example-host` and `user`, except a `host` that is already a trace host (12 hex of SHA-256 of the pairing's host id, as in `data.host`): it names no machine and is kept.
- **Text** (prompt, reply, question, terminal lines: `title`, `body`, `preview`,
  `lines`) becomes `{"len": <UTF-8 chars>, "sha": "<8 hex of SHA-256>"}`, unless
  the export says `--include-text`; then it stays a string.
- **Ids stay**: event IDs, session keys, threads, hc addresses, tmux pane IDs,
  terminal and space names, and a route's `title` (a terminal label). They are
  not personal and replay needs them.
- An empty text stays `""`.
- Process IDs stay: replay replaces them with its own.

A redacted text compares equal to another redacted text of the same `len` in
replay (the replayed input is a placeholder of that length, so its hash
differs).

## Bundle

```json
{"v":1,"name":"tf172-claude-question-in-subfolder","created":"2026-11-19T08:00:00Z",
 "window":{"from":"2026-11-19T05:55:45Z","to":"2026-11-19T05:56:06Z"},
 "pairing":"private","world":{…},"hook":[…],"app":[…],"expect":{…}}
```

| field | meaning |
|---|---|
| `v` | `1` |
| `name`, `note` | optional: the bundle's file name without `.json`, and why it exists |
| `created` | RFC 3339 time of the export |
| `window` | `{from, to}`: the records' time range |
| `pairing` | optional, Hook replay: `private` (default), `private+lines` or `plain` |
| `world` | optional, Hook replay: the fake edges. `{"hc": {"terminals": [{"address","name","where","createdMs","parent"?}]}, "tmux": {"session","window"}}`. The export fills it from the `route` records; without it the replay derives it from them. Generated bundles add `pairings` and `app` (below). |
| `hook` | Hook records (layers `hook` and `relay`), in time order |
| `app` | App records, in time order |
| `seed`, `scenario`, `taps` | generated bundles only (below) |
| `steps` | generated bundles from gen-lessons-v1 on (below): what the App reads at each step |
| `expect` | optional: the outcome the bundle requires. A bundle with `expect` is a test. |

### `expect`

The same outcomes the pipeline fixtures assert, by push and by session.

```json
{"fixed":"ShinphonyHook 1.3 (PR #3)",
 "relay":"accepted",
 "pushes":[{"category":"question","route":{"multiplexer":"hc","window":"t7"}}],
 "rules":["d11","one_pane_per_session"],
 "taps":[{"push":2,"pane":{"multiplexer":"hc","window":"t7"}}],
 "rows":[{"session":"3d1c…","state":"question"}],
 "shown":[{"tap":0,"shown":"tab_focused"}]}
```

| key | checked by | meaning |
|---|---|---|
| `fixed` | — | the first version expected to pass (text). With `expect`, replay checks `expect` instead of comparing the new trace with the bundle's `normalized`, `decision` and `route` records. |
| `relay` | Hook | `accepted`: the relay (the real `server/` validation) accepts every push. |
| `pushes` | Hook | one entry per push to the phone, in order: `category`, and `route` (`multiplexer`, `window`, optional `title`) or `null` for no route. |
| `rules` | Hook | `d11`: every push of an hc session (and every tmux question) has a route, the same in the alert and the Live Activity, keyed by the push's `details.session`, naming the event's own ID. `one_pane_per_session`: every route of one session names one pane. |
| `taps` | Hook + App | tapping push `push` (index into `pushes`) opens `pane`. The Hook checks the route it delivered; the App checks the pane it opened. |
| `rows` | App | the Home rows after the timeline: one per session, with `state` and optional `title`. |
| `shown` | App | what the shell showed after tap `tap`. |
| `appTrace` | App | `taps`: the bundle's app records are a phone export of the bug; replay takes the taps from them and does not compare the trace. |
| `liveActivity` | Hook (relay) | generated: `[{input, shows, session?}]`: after input `input` the followed host's Live Activity shows the push of input `shows` (`null`: nothing). |
| `retired` | Hook | generated: `[{host, input}]`: the Hook retires that pairing at that input, and sends it nothing after. |
| `kinds` | App | generated: `[{multiplexer, window, kind: "agent"}]`: these panes are agents in every list, never shells. |

In a generated bundle `pushes` entries also name `input` (index into the
scenario's inputs), `host` and `session`, in input order and then pairing
order, accepted pushes only. `taps` entries name `tap` (index into the
bundle's `taps`) and `push` (index into `pushes`), and expect `pane`,
`shown: "list"` (a known host, no route: the host's session list without a
note; the App may also bring the host's front tab forward, `tab_focused`) or
`ignored` + `revoke` (a host the phone has no server for). `list_with_note` is
for a routed pane the host says is gone. Generated `rows` (all corpora, B8): a session whose
`session_ended` reached a host the phone has has no row (its older pushed row is removed). `rows` entries carry `session` only,
one per session that has a pane.

## Generated bundles (`testdata/gen`)

`gen_test.go` builds one scenario per seed (1…500) from shapes seen in real
traces: a current pairing and up to three stale ones, parent agents in hc with
child agents started during the parent's turn, session_started noise, an agent
outside any multiplexer, long gaps, reordered neighbours and late taps. The
`expect` comes from a reference model of the invariants, never from the code
under test. The Hook replays every seed through the real handler, outbox and
relay (`tool/relay_replay.mjs`, with the Live Activity), and checks the Hook
half. `testdata/gen/gen-v1.jsonl.gz` holds the 500 bundles, one per line;
`gen-v1.sha256` is the SHA-256 of the uncompressed lines (the App checks it
after syncing). A failing seed is shrunk and saved as
`testdata/replay/gen-<seed>-<what>.json`.

| field | meaning |
|---|---|
| `seed` | the seed |
| `scenario` | the generator's input: `{gen, seed, agents: [{thread, session, project, address?, name?, parent?}], pairings, follow?, inputs: [{at, agent, kind}], taps}`; Hook replay rebuilds the run from it |
| `world.pairings` | `[{profile, host, hostId, pairing, stale, fate}]`: `host` is the first 12 hex of SHA-256 of `hostId` (the same as `data.host`); `fate` is `current`, `gone` (the phone deleted the server and the relay answers 401) or `forgotten` (the relay still delivers, the app has no such server) |
| `world.app` | `{hosts, liveActivity?}`: the hosts the phone has servers for, and the host its Live Activity follows |
| `hook` | the Hook's `input` records, every worker `deliver` that built a push (`data.push`, `data.host`) and `deliver.pairing_retired` |
| `taps` | `[{at, source, host, input, event}]`: the phone taps the push of input `input` (event `event`) from pairing `host`; `source` is `notification`, `live_activity` or `row` |
| `steps` | gen-lessons-v1 on: `[{input, at, sessions?, inventory}]` after each input and `[{tap, at, inventory}]` at each `row` tap (`tap` indexes `taps`), in time order. `sessions`: the followed host's relay `session_states` rows after the input (session → `running`, `attention`, `idle`, `done`; `ended` rows left out), absent when no host is followed. `inventory`: the H1 inventory exactly as the Hook serves it at that moment (`inventory.go`: the world's hc terminals, the Hook's per-session states, route facts in `route`). `kinds` and `rows`: the model's expectation at that step, from the same model as `expect`: every hc pane of the world as `agent` (it hosts a session that has not ended; one session per pane, the newest) or `shell`, and the sessions with a row (such an occupant whose push reached a host the phone has; absent = none). The Hook checks its own inventory against them at every step (`TestGeneratedStepsAgreeWithTheHook`). Check each step against these; the end-of-run `expect.kinds`/`expect.rows` cover the whole run (every pane that ever hosted an agent session) and are not a state at any one time. `live` (when a host is followed): the Live Activity after the step's deliveries, from the same model as `expect.liveActivity` (a tap step: as after the input before it): `{shows, event?, session?, category?, state?}`, where `shows` is the input whose push it shows (null: nothing), `event` that push's event id, `session` its session (absent when the relay knows none: a private pairing without lines), and `category`/`state` that push's category and row state. The Hook checks it against the relay's own `live_activities` row (`latest_event_id`, `shown_session`) at every input step. Row taps: a `row` tap exists only while the tapped push's session is in that step's `rows` (`TestGeneratedRowTapsHaveARow`, both corpora). An App harness reads these and never re-derives them. |

`testdata/gen/gen-resolved-v1.jsonl.gz` (200 seeds, `gen-resolved-v1.sha256`) is
the "resolved elsewhere" dimension (Shinphony
`docs/iterations/iter-20261120-p3-lab/resolved-elsewhere.md`, invariant B9). Each
seed asks (question or approval) in one session, and the user answers on the
host: input `answer`, a prompt of the same session that the Hook sends as a
silent `task_started`. Sometimes the session then asks again (E4) or stops
(E5). The ask's push is tapped from every entry point (`notification`, `row`,
and `live_activity` when the Live Activity shows the ask). Each source taps
right after the answer and late (the late notification tap is the Notification
Center case), with `taps[].cold` for a cold start. The bundle carries:

| field | meaning |
|---|---|
| `expect.taps[]` landing (gen-lessons-v1, gen-resolved-v1) | `pane`: the tap opens that pane. A **row** tap opens the row's pane (the inventory row's route), whatever route its push had; `shown: "list"` only for a row without a pane. A **notification / Live Activity** tap opens the push's route. For a push without a route: a **Live Activity** tap carries no session (B7: the activity covers the whole host): it lands on the host's front tab (the pane of the latest landing in the bundle) with `shown: "tab_focused"`, or `shown: "list"` when no tab is open; that list landing names no session, so it removes no row, and such a tap tells the phone nothing about any session: in `expect.resolved` it adds no knowledge (the row after it is what earlier taps and reads say). A **notification** tap (D12; it carries `details.session`): when the phone's latest read before the tap lists the session, the tap lands on that pane: `shown: "tab_focused"` if an earlier landing in the bundle opened a tab on it, else just `pane` (opened). Only when no read lists the session is it looked up by its project among the host's panes, when the pairing is plaintext (`plain`): 0 matches → `shown: "list"` (the session list; removes the pushed row, B5), 1 match → `shown: "auto_pick"` with that `pane`, more than 1 → `shown: "picker_choice"` (the picker; in these corpora the user leaves it: nothing opens, the row stays). A private pairing's push without a route → `"list"`. `ignored` + `revoke`: a tap from a pairing the phone does not have. These values are the App's `shown.*` reasons without the prefix. gen-v1 keeps its rule (no route → `"list"`). |
| `scenario.routeLost` | gen-lessons-v1 and gen-resolved-v1: inputs whose route capture fails (the hc core does not answer for the terminal, as in lab finding B): the push goes without a route (`expect.pushes[].route` null, exempt from `d11`), so a tap on it lands on the session list; the session keeps its pane and later reads list it |
| `scenario.resolved` | `[{ask, answer, arrives, phoneAt?, again?, finished?, read, readAt?}]`: the phone gets the answer's push `before` the taps on the ask, `after` the first of them (at `phoneAt`), or `never` (this decides which taps exist: a tap needs the push on the phone). `read`: the phone's own read of the Hook's inventory, `none`, `before_tap` (between the answer and the first tap on the ask) or `after_arrival` (2 s after the answer's push arrives; with `never`, 2 s after the answer), at `readAt` |
| `expect.resolved` | `[{tap, ask, answer, arrives, session, pane, row, rowAfterRead}]`: tap `tap` on the ask's push opens `pane` (null: the host's session list). `row`: right after the tap lands, before the read it triggers, the state (`running`, `attention`, `idle`, `done`; `""` no row) of the newest event of that session, by event time, that the phone knows. The phone learns a push only by tapping it: a banner that arrives in the background makes no row (iOS gives the App nothing until the tap; foreground arrival is not modeled), so what counts is the latest read before the tap (A1/A3: a read replaces what the phone knew; when it omits the session, there is no row) and, on top of it, the taps so far (this one included) on a push of the session from a pairing the phone has that is newer, by event time, than that read (with no read, every such tap) (the scheduled one, the reads of earlier row taps and of earlier taps on the ask), each counting what its inventory says for the session. A tap that lands on the session list (no route: `expect.taps[].shown = "list"`) removes the pushed row (B5): that tap's `row` is `""`, and for later taps only pushes and reads that reach the phone after it count. `rowAfterRead`: after the tap's read is applied, which replaces the base (A1/A3): what that read's inventory says for the session, or `""` when it does not list it (no pane, ended, never told). A tap from a pairing the phone does not have (`ignored: true`, as in `expect.taps`) is dropped by the App (`decide.host_unknown`, revoke): no landing, no read, `pane` null, `rowAfterRead` = `row` (the row the phone already had), and it counts as no read for later taps. A tap never sets the row (B9). |
| `steps[].read` | gen-lessons-v1 and gen-resolved-v1: the App reads the Hook's inventory at this step, and only at such steps: `scheduled` (`scenario.resolved[].read`, a step with neither `input` nor `tap`), `tap` (the read a tap on the answered ask triggers, applied after the tap lands; its inventory is the answer to that read), `row` (a row tap) |

From gen-lessons-v1 on, `hook` also holds the `relay` records the Hook wrote
from each answer (`accept` with `{status, duplicate?, live?}`, `live` one of `took`, `kept`, `older_event`,
`refuse` with `{status, error, field?}`), one per attempt. gen-v1 is unchanged.
