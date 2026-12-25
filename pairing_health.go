package main

// Dead pairings (F1b, iter-20261119-1830-trace-findings). A pairing whose
// phone deleted the server keeps receiving every event: the relay answers 401
// unauthorized and the Hook retries the next event anyway. After
// retireAfterUnauthorized such answers in a row, spread over at least
// retireAfterSpan, and only while another pairing of this Hook was accepted
// since that run began, the credential moves to <creds>/retired/ (it can be
// moved back by hand) and its pending events are dropped.
import (
	"context"
	"crypto/sha256"
	"database/sql"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"math/rand"
	"text/tabwriter"
	"time"

	"net.potafree/shinphony/hook/internal/notifier"
)

const (
	retireAfterUnauthorized = 3
	retireAfterSpan         = 10 * time.Minute
)

// traceHost is a pairing's host as traces name it (trace-v1.md data.host): the
// first 12 hex of SHA-256 of its hostId. The App writes the same value.
func traceHost(hostID string) string {
	sum := sha256.Sum256([]byte(hostID))
	return hex.EncodeToString(sum[:])[:12]
}

func (q *queue) initPairingHealth() error {
	_, err := q.db.Exec(`CREATE TABLE IF NOT EXISTS pairing_health(profile TEXT PRIMARY KEY,
 unauthorized INTEGER NOT NULL DEFAULT 0, first_unauthorized INTEGER NOT NULL DEFAULT 0,
 last_code TEXT NOT NULL DEFAULT '', last_at INTEGER NOT NULL DEFAULT 0,
 last_accepted INTEGER NOT NULL DEFAULT 0)`)
	return err
}

func unauthorized(r result) bool {
	return r.Code == "http_401" && r.Trace != nil && r.Trace.Relay != nil && r.Trace.Relay.Error == "unauthorized"
}

// notePairingResult keeps the pairing's last relay answer and its run of 401s.
// It reports whether the run is long enough to retire the pairing.
func (q *queue) notePairingResult(profile, host string, r result, at time.Time) (retire bool, err error) {
	if r.Trace == nil || r.Trace.Relay == nil {
		// No relay answer (network, credential, viewing): neither a 401 nor proof
		// the relay knows the host.
		if r.Code != "accepted" {
			return false, nil
		}
	}
	now := at.Unix()
	var count, first int64
	err = q.db.QueryRow("SELECT unauthorized, first_unauthorized FROM pairing_health WHERE profile=?", profile).Scan(&count, &first)
	if err != nil && err != sql.ErrNoRows {
		return false, err
	}
	if unauthorized(r) {
		if count == 0 {
			first = now
		}
		count++
	} else {
		count, first = 0, 0
	}
	accepted := int64(0)
	if r.Code == "accepted" {
		accepted = now
	}
	_, err = q.db.Exec(`INSERT INTO pairing_health(profile,unauthorized,first_unauthorized,last_code,last_at,last_accepted) VALUES(?,?,?,?,?,?)
 ON CONFLICT(profile) DO UPDATE SET unauthorized=excluded.unauthorized, first_unauthorized=excluded.first_unauthorized,
 last_code=excluded.last_code, last_at=excluded.last_at, last_accepted=max(last_accepted, excluded.last_accepted)`, profile, count, first, r.Code, now, accepted)
	if err != nil {
		return false, err
	}
	if count < retireAfterUnauthorized || time.Duration(now-first)*time.Second < retireAfterSpan {
		return false, nil
	}
	// A relay-wide 401 (a relay bug, a lost database, a bad deploy) must never
	// retire healthy pairings: retire only when the relay demonstrably works
	// for this Hook, i.e. another pairing was accepted since this run began. A
	// lone pairing, or all of them refused, keeps its count for `pairings`.
	var healthy int
	if err = q.db.QueryRow("SELECT count(*) FROM pairing_health WHERE profile<>? AND last_accepted>=?", profile, first).Scan(&healthy); err != nil {
		return false, err
	}
	return healthy > 0, nil
}

// retirePairing moves the credential away and drops what was queued for it.
func (q *queue) retirePairing(i item, host string, at time.Time) error {
	if q.retire == nil {
		return nil
	}
	if err := q.retire(i.Profile); err != nil {
		// Never fatal: the next 401 tries again.
		return nil
	}
	if _, err := q.db.Exec("UPDATE outbox SET state='failed',last_code='pairing_retired' WHERE profile=? AND state='pending'", i.Profile); err != nil {
		return err
	}
	if _, err := q.db.Exec("UPDATE pairing_health SET last_code='pairing_retired' WHERE profile=?", i.Profile); err != nil {
		return err
	}
	if q.trace != nil {
		q.trace.add(traceRecord{V: 1, At: traceAt(at), Layer: "hook", Event: i.ID, Step: "deliver", Outcome: "skip",
			Reason: "deliver.pairing_retired", Data: map[string]any{"host": host, "code": "pairing_retired", "unauthorized": retireAfterUnauthorized}})
	}
	return nil
}

// attempt is one worker send of a reserved-or-not item: reserve, send, settle,
// trace, and retire the pairing when the relay keeps refusing it.
func (q *queue) attempt(ctx context.Context, i item, send sender, now time.Time) error {
	if q.channels != nil {
		q.channels.egress.RLock()
		defer q.channels.egress.RUnlock()
		var details eventDetails
		json.Unmarshal([]byte(i.Payload), &details)
		if readChannels(q.channels.dir).SuppressRelay(localChannelEvent(i.Event, &details, now)) {
			r := result{Code: "relay_disabled"}
			q.traceDelivery(i, r, now)
			return q.finish(i, now.Unix(), r)
		}
	}
	ctx = context.WithValue(ctx, deliveryAttemptKey{}, i.Attempts)
	if err := q.reserve(i, now.Unix()); err != nil {
		return err
	}
	call, cancel := context.WithTimeout(ctx, 5*time.Second)
	q.profileMu.Lock()
	var exists int
	checkErr := q.db.QueryRow("SELECT count(*) FROM outbox WHERE profile=? AND event_id=? AND state='pending'", i.Profile, i.ID).Scan(&exists)
	r := result{Code: "pairing_reset"}
	downgraded := false
	if checkErr == nil && exists > 0 {
		var c *localSnapshot
		call, c = q.deliveryCall(call, i, now)
		if c != nil && q.activelyViewing(call, i.Profile, c) {
			// Viewing the pane suppresses the banner only: the event still goes,
			// silent, so the phone's state and Live Activity follow the pane.
			if payload, banner, ok := viewingSilent(i.Payload); !ok {
				r = result{Code: "actively_viewing"}
			} else {
				if banner {
					call = context.WithValue(call, agentDetailsKey{}, json.RawMessage(payload))
					downgraded = true
				}
				r = send(call, i.Event)
			}
		} else {
			r = send(call, i.Event)
		}
	}
	q.profileMu.Unlock()
	if r.Fallback != "" && q.channels != nil {
		var d eventDetails
		if payload, ok := call.Value(agentDetailsKey{}).(json.RawMessage); ok {
			json.Unmarshal(payload, &d)
		}
		q.channels.route(localChannelEvent(i.Event, &d, now), r.Fallback)
	}
	cancel()
	if r.Retry && r.After <= 0 {
		r.After = time.Duration(1<<min(i.Attempts+1, 10))*time.Second + time.Duration(rand.Intn(1000))*time.Millisecond
	}
	if err := q.finish(i, now.Unix(), r); err != nil {
		return err
	}
	if downgraded && q.trace != nil {
		var d eventDetails
		json.Unmarshal([]byte(i.Payload), &d)
		q.trace.add(traceRecord{V: 1, At: traceAt(now), Layer: "hook", Event: i.ID, Session: d.Session, Step: "deliver", Outcome: "ok",
			Reason: "deliver.viewing_silent", Data: map[string]any{"visibility": d.Visibility}})
	}
	q.traceDelivery(i, r, now)
	if r.Trace == nil || r.Trace.Host == "" {
		return nil
	}
	retire, err := q.notePairingResult(i.Profile, r.Trace.Host, r, now)
	if err != nil {
		return err
	}
	if retire {
		return q.retirePairing(i, r.Trace.Host, now)
	}
	return nil
}

// pairingsCLI is `pairings` (list: host, lane, e2e, last result),
// `pairings --retire <hostId>`, and the JSON forms (pairings_phone.go):
// `--json [--phone P]`, `--retire-profile <p>`, `--stdin`. It never prints a
// token.
func pairingsCLI(creds string, q *queue, args []string, out io.Writer) error {
	mode, in, retireHost, err := parsePairingsArgs(args, nil)
	if mode != pairingsText {
		if err != nil {
			return printPairings(mode, pairingsAnswer{}, err, out)
		}
		return pairingsLocal(creds, q, mode, in, out)
	}
	if err != nil {
		return errors.New("usage: pairings [--retire <hostId>] [--json [--phone <tag>]] [--retire-profile <profile>] [--stdin]")
	}
	host := &retireHost
	m := notifier.Manager{Directory: creds}
	if *host != "" {
		profiles, err := m.RetireHost(*host)
		if err != nil {
			if notifier.IsNotPaired(err) {
				return errors.New("no pairing has that hostId")
			}
			return err
		}
		for _, p := range profiles {
			if q != nil {
				q.db.Exec("UPDATE outbox SET state='failed',last_code='pairing_retired' WHERE profile=? AND state='pending'", p)
			}
			fmt.Fprintf(out, "retired %s (moved to %s/)\n", p, notifier.RetiredDir)
		}
		return nil
	}
	pairings, err := m.Pairings()
	if err != nil {
		return err
	}
	w := tabwriter.NewWriter(out, 0, 0, 2, ' ', 0)
	fmt.Fprintln(w, "HOST\tLANE\tE2E\tLAST RESULT\tPROFILE")
	for _, p := range pairings {
		e2e := "no"
		if p.E2E {
			e2e = "yes"
		}
		last := "-"
		if q != nil {
			var code string
			var at, count int64
			if q.db.QueryRow("SELECT last_code,last_at,unauthorized FROM pairing_health WHERE profile=?", p.Profile).Scan(&code, &at, &count) == nil && code != "" {
				last = code + " " + time.Unix(at, 0).UTC().Format(time.RFC3339)
				if count > 0 {
					last += fmt.Sprintf(" (401 x%d)", count)
				}
			}
		}
		fmt.Fprintf(w, "%s\t%s\t%s\t%s\t%s\n", p.Host, p.Lane, e2e, last, p.Profile)
	}
	return w.Flush()
}
