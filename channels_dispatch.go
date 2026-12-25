package main

import (
	"context"
	"database/sql"
	"encoding/json"
	"errors"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"time"

	"net.potafree/shinphony/hook/internal/channels"
)

func channelsPath(dir string) string      { return filepath.Join(dir, "channels.json") }
func relayDisabledPath(dir string) string { return filepath.Join(dir, "relay-disabled") }

// The marker latches the user's host-wide choice independently of the optional
// channel configuration. Missing or damaged channel files cannot undo it.
func latchRelayDisabled(dir string) error {
	path := relayDisabledPath(dir)
	f, err := createPrivateFile(path)
	if os.IsExist(err) {
		return privatePath(path, false)
	}
	if err != nil {
		return errors.New("channel_config_unavailable")
	}
	err = f.Sync()
	closeErr := f.Close()
	if err != nil || closeErr != nil {
		return errors.New("channel_config_unavailable")
	}
	return nil
}

func loadChannelFile(dir string) (channels.Config, error) {
	path := channelsPath(dir)
	if err := privatePath(path, false); os.IsNotExist(err) {
		return channels.DefaultConfig(), nil
	} else if err != nil {
		return channels.Config{Version: 1}, errors.New("channel_config_unavailable")
	}
	info, err := os.Lstat(path)
	if err != nil {
		return channels.Config{Version: 1}, errors.New("channel_config_unavailable")
	}
	f, err := os.Open(path)
	if err != nil {
		return channels.Config{Version: 1}, errors.New("channel_config_unavailable")
	}
	defer f.Close()
	actual, err := f.Stat()
	if err != nil || !os.SameFile(info, actual) || privatePath(path, false) != nil {
		return channels.Config{Version: 1}, errors.New("channel_config_unavailable")
	}
	cfg, err := channels.Decode(f)
	if err != nil {
		return channels.Config{Version: 1}, err
	}
	return cfg, nil
}

func loadChannels(dir string) (channels.Config, error) {
	_, markerErr := os.Lstat(relayDisabledPath(dir))
	latched := !os.IsNotExist(markerErr)
	cfg, err := loadChannelFile(dir)
	if err != nil {
		return cfg, err
	}
	if !cfg.RelayEnabled && !latched {
		// A hand-edited opt-out also latches. Use the same lock as CLI
		// updates and re-read under it, so a stale reader cannot undo an
		// explicit concurrent re-enable.
		unlock, lockErr := lockFilePath(filepath.Join(dir, "channels.lock"))
		if lockErr == nil {
			defer unlock()
			cfg, err = loadChannelFile(dir)
			if err != nil {
				return cfg, err
			}
			if !cfg.RelayEnabled {
				if err = latchRelayDisabled(dir); err != nil {
					return cfg, errors.New("channel_config_unavailable")
				}
			}
		}
	}
	_, markerErr = os.Lstat(relayDisabledPath(dir))
	cfg.RelayEnabled = cfg.RelayEnabled && os.IsNotExist(markerErr)
	return cfg, nil
}

func readChannels(dir string) channels.Config {
	cfg, _ := loadChannels(dir)
	return cfg
}

// Callers serialise read-modify-write through the config lock. The opt-out
// marker is written first; explicit re-enable removes it only after a valid
// replacement is installed.
func saveChannels(dir string, cfg channels.Config) error {
	if err := cfg.Validate(); err != nil {
		return err
	}
	raw, err := json.MarshalIndent(cfg, "", "  ")
	if err != nil || len(raw) > channels.MaxConfigBytes {
		return errors.New("channel_invalid_config")
	}
	if !cfg.RelayEnabled {
		if err := latchRelayDisabled(dir); err != nil {
			return err
		}
	}
	path := filepath.Join(dir, "channels-"+randomEventSeed()+".tmp")
	f, err := createPrivateFile(path)
	if err != nil {
		return errors.New("channel_config_unavailable")
	}
	defer os.Remove(path)
	_, err = f.Write(raw)
	if err == nil {
		err = f.Sync()
	}
	if closeErr := f.Close(); err == nil {
		err = closeErr
	}
	if err != nil || os.Rename(path, channelsPath(dir)) != nil {
		return errors.New("channel_config_unavailable")
	}
	if cfg.RelayEnabled {
		if err := os.Remove(relayDisabledPath(dir)); err != nil && !os.IsNotExist(err) {
			return errors.New("channel_config_unavailable")
		}
	}
	return nil
}

type channelRuntime struct {
	dir        string
	dispatcher *channels.Dispatcher
	// A reload acknowledgement waits for active relay sends to finish.
	egress sync.RWMutex
}

func newChannelRuntime(ctx context.Context, dir string, q *queue) *channelRuntime {
	return &channelRuntime{dir: dir, dispatcher: channels.NewDispatcher(ctx, channels.Send, func(c channels.ChannelConfig, e channels.Event, code string) {
		if q.trace == nil || !traceEventRE.MatchString(e.ID) {
			return
		}
		outcome := "fail"
		if code == "channel_sent" {
			outcome = "ok"
		}
		q.trace.add(traceRecord{V: 1, At: traceAt(time.Now()), Layer: "hook", Step: "channel", Event: e.ID, Outcome: outcome,
			Reason: "channel." + strings.TrimPrefix(code, "channel_"), Data: map[string]any{"type": c.Type, "mode": c.Mode}})
	})}
}

func localChannelEvent(e Event, d *eventDetails, at time.Time) channels.Event {
	host, _ := os.Hostname()
	out := channels.Event{ID: e.ID, Status: e.Status, Category: e.Status, Title: e.Status, Host: excerpt(hcDisplay(hcStripANSI(host), false), 64, false), At: at}
	if d != nil {
		if d.Category != "" {
			out.Category = d.Category
		}
		out.Title = excerpt(hcDisplay(hcStripANSI(hcFormattedDisplay(d.Title)), false), 120, false)
		out.Body = excerpt(hcDisplay(hcStripANSI(hcFormattedDisplay(d.Body)), true), 400, true)
		out.Agent = excerpt(hcDisplay(hcStripANSI(hcFormattedDisplay(d.Agent)), false), 64, false)
		out.Project = excerpt(hcDisplay(hcStripANSI(hcFormattedDisplay(d.Project)), false), 64, false)
		out.Silent = d.Visibility == "silent"
	}
	if out.Title == "" {
		out.Title = e.Status
	}
	return out
}

func (r *channelRuntime) route(e channels.Event, trigger string) (count int, suppress bool) {
	if r == nil {
		return 0, false
	}
	cfg := readChannels(r.dir)
	for _, c := range cfg.Channels {
		if c.Accepts(e, trigger) && r.dispatcher.Submit(c, e) {
			count++
		}
	}
	return count, cfg.SuppressRelay(e)
}

func (q *queue) routeChannels(e Event, d *eventDetails, at time.Time) (int, bool) {
	return q.channels.route(localChannelEvent(e, d, at), "")
}

// Event state is accepted once either an official relay or a local channel
// accepted. While either route is pending, strict notification waits.
func (q *queue) notificationState(id string) (string, string, error) {
	state, code, err := q.eventState(id)
	if q.channels == nil || (err == nil && state == "sent") {
		return state, code, err
	}
	local, localCode := q.channels.dispatcher.State(id)
	if local == "sent" || local == "pending" || (local != "" && err == sql.ErrNoRows) {
		return local, localCode, nil
	}
	return state, code, err
}

func (r *channelRuntime) summary() map[string]any {
	cfg, err := loadChannels(r.dir)
	enabled := 0
	for _, c := range cfg.Channels {
		if c.Enabled {
			enabled++
		}
	}
	return map[string]any{"relayEnabled": cfg.RelayEnabled, "configured": len(cfg.Channels), "enabled": enabled, "configValid": err == nil}
}

func (r *channelRuntime) guard() func() {
	if r == nil {
		return func() {}
	}
	r.egress.RLock()
	return r.egress.RUnlock
}

func (r *channelRuntime) disable(q *queue) error {
	r.egress.Lock()
	defer r.egress.Unlock()
	if err := mutateChannels(r.dir, func(c *channels.Config) error { c.RelayEnabled = false; return nil }); err != nil {
		return err
	}
	_, err := q.db.Exec("UPDATE outbox SET state='failed',last_code='relay_disabled' WHERE state='pending'")
	if err != nil {
		return errors.New("storage_unavailable")
	}
	return nil
}

func (r *channelRuntime) relayAllowed() bool {
	return r == nil || readChannels(r.dir).RelayEnabled
}

func (r *channelRuntime) register(mux *http.ServeMux, q *queue, wakeInventory func()) {
	mux.HandleFunc("POST /v1/channels/reload", func(w http.ResponseWriter, req *http.Request) {
		r.egress.Lock()
		defer r.egress.Unlock()
		cfg, err := loadChannels(r.dir)
		if !cfg.RelayEnabled {
			if _, e := q.db.Exec("UPDATE outbox SET state='failed',last_code='relay_disabled' WHERE state='pending'"); e != nil {
				http.Error(w, "storage_unavailable", 503)
				return
			}
		}
		if err != nil {
			http.Error(w, "channel_invalid_config", 409)
			return
		}
		wakeInventory()
		json.NewEncoder(w).Encode(map[string]bool{"relayEnabled": cfg.RelayEnabled})
	})
	mux.HandleFunc("POST /v1/channels/test", func(w http.ResponseWriter, req *http.Request) {
		var input struct {
			Name string `json:"name"`
		}
		d := json.NewDecoder(http.MaxBytesReader(w, req.Body, 1024))
		d.DisallowUnknownFields()
		if d.Decode(&input) != nil || d.Decode(new(any)) != io.EOF {
			http.Error(w, "channel_invalid_config", 400)
			return
		}
		cfg, err := loadChannels(r.dir)
		if err != nil {
			http.Error(w, "channel_invalid_config", 409)
			return
		}
		for _, c := range cfg.Channels {
			if c.Name == input.Name {
				e := channelTestEvent()
				queued := r.dispatcher.Submit(c, e)
				if !queued {
					http.Error(w, "channel_queue_full", 503)
					return
				}
				// The same bounded dispatcher and daemon environment are used
				// for production and test deliveries. Status is read by ID.
				json.NewEncoder(w).Encode(map[string]string{"eventId": e.ID})
				return
			}
		}
		http.Error(w, "channel_not_found", 404)
	})
}

func channelTestEvent() channels.Event {
	return channels.Event{ID: eventID("channel-test", randomEventSeed()), Status: "completed", Category: "task_complete", Title: "Shinphony channel test", At: time.Now()}
}
