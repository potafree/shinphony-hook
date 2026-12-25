package main

import (
	"bytes"
	"context"
	_ "embed"
	"encoding/json"
	"errors"
	"flag"
	"fmt"
	"io"
	"net"
	"net/http"
	"os"
	"path/filepath"
	"slices"
	"strings"
	"time"

	"net.potafree/shinphony/hook/internal/channels"
)

func channelClient(dir string) (*http.Client, func()) {
	tr := &http.Transport{DialContext: func(ctx context.Context, _, _ string) (net.Conn, error) { return dialLocal(ctx, dir) }}
	return &http.Client{Transport: tr, Timeout: 12 * time.Second}, tr.CloseIdleConnections
}

func mutateChannels(dir string, change func(*channels.Config) error) error {
	unlock, err := lockFilePath(filepath.Join(dir, "channels.lock"))
	if err != nil {
		return errors.New("channel_config_busy")
	}
	defer unlock()
	cfg, err := loadChannels(dir)
	if err != nil {
		return err
	}
	if err = change(&cfg); err != nil {
		return err
	}
	return saveChannels(dir, cfg)
}

func reloadChannelService(dir string) error {
	client, closeClient := channelClient(dir)
	defer closeClient()
	// An offline edit is valid; the daemon reads the file when starting.
	ctx, cancel := context.WithTimeout(context.Background(), time.Second)
	conn, err := dialLocal(ctx, dir)
	cancel()
	if err != nil {
		// An inaccessible service that still holds its lifecycle lock may
		// have an active send. Only acknowledge offline edits when the
		// daemon is provably stopped.
		unlock, err := lockDir(dir)
		if err != nil {
			return errors.New("channel_reload_unavailable")
		}
		defer unlock()
		if !readChannels(dir).RelayEnabled {
			path := filepath.Join(dir, "state.db")
			if err := privatePath(path, false); os.IsNotExist(err) {
				return nil
			} else if err != nil {
				return errors.New("storage_unavailable")
			}
			for _, suffix := range []string{"-wal", "-shm"} {
				if err := privatePath(path+suffix, false); err != nil && !os.IsNotExist(err) {
					return errors.New("storage_unavailable")
				}
			}
			q, err := openQueue(path)
			if err != nil {
				return errors.New("storage_unavailable")
			}
			defer q.db.Close()
			if _, err = q.db.Exec("UPDATE outbox SET state='failed',last_code='relay_disabled' WHERE state='pending'"); err != nil {
				return errors.New("storage_unavailable")
			}
		}
		return nil
	}
	conn.Close()
	resp, err := client.Post("http://local/v1/channels/reload", "application/json", nil)
	if err != nil {
		return errors.New("channel_reload_unavailable")
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return errors.New("channel_reload_failed")
	}
	return nil
}

//go:embed skills/shinphony-notify-channels/SKILL.md
var channelSkill string

func channelCLI(dir string, args []string, out io.Writer) error {
	if len(args) == 1 && args[0] == "skill" {
		_, err := io.WriteString(out, channelSkill)
		return err
	}
	if len(args) == 1 && args[0] == "path" {
		fmt.Fprintln(out, channelsPath(dir))
		return nil
	}
	if err := prepareDir(dir); err != nil {
		return errors.New("channel_config_unavailable")
	}
	if len(args) == 0 {
		return errors.New("usage: channel add|list|update|remove|test|relay|path|skill")
	}
	switch args[0] {
	case "list":
		if len(args) != 1 {
			return errors.New("channel_invalid_options")
		}
		cfg, err := loadChannels(dir)
		if err != nil {
			return err
		}
		type visibleChannel struct {
			Name    string `json:"name"`
			Type    string `json:"type"`
			Mode    string `json:"mode"`
			Enabled bool   `json:"enabled"`
		}
		visible := make([]visibleChannel, 0, len(cfg.Channels))
		for _, c := range cfg.Channels {
			visible = append(visible, visibleChannel{c.Name, c.Type, c.Mode, c.Enabled})
		}
		return json.NewEncoder(out).Encode(map[string]any{"relayEnabled": cfg.RelayEnabled, "channels": visible})
	case "relay":
		if len(args) != 2 || (args[1] != "on" && args[1] != "off") {
			return errors.New("usage: channel relay on|off")
		}
		if err := mutateChannels(dir, func(c *channels.Config) error { c.RelayEnabled = args[1] == "on"; return nil }); err != nil {
			return err
		}
	case "add", "update", "remove":
		if len(args) < 2 {
			return errors.New("channel_invalid_options")
		}
		if err := mutateChannels(dir, func(cfg *channels.Config) error {
			i := slices.IndexFunc(cfg.Channels, func(c channels.ChannelConfig) bool { return c.Name == args[1] })
			switch args[0] {
			case "remove":
				if len(args) != 2 || i < 0 {
					return errors.New("channel_not_found")
				}
				cfg.Channels = slices.Delete(cfg.Channels, i, i+1)
			case "add":
				if i >= 0 {
					return errors.New("channel_exists")
				}
				c := channels.ChannelConfig{Name: args[1], Enabled: true, Mode: "always"}
				if err := editChannel(&c, args[2:]); err != nil {
					return err
				}
				cfg.Channels = append(cfg.Channels, c)
			case "update":
				if i < 0 {
					return errors.New("channel_not_found")
				}
				return editChannel(&cfg.Channels[i], args[2:])
			}
			return nil
		}); err != nil {
			return err
		}
	case "test":
		if len(args) < 2 || len(args) > 3 || (len(args) == 3 && args[2] != "--direct") {
			return errors.New("usage: channel test NAME [--direct]")
		}
		return testChannelCLI(dir, args[1], len(args) == 3, out)
	default:
		return errors.New("usage: channel add|list|update|remove|test|relay|path|skill")
	}
	if err := reloadChannelService(dir); err != nil {
		return err
	}
	fmt.Fprintln(out, "channel_config_saved")
	return nil
}

func editChannel(c *channels.ChannelConfig, args []string) error {
	f := flag.NewFlagSet("channel", flag.ContinueOnError)
	f.SetOutput(io.Discard)
	f.StringVar(&c.Type, "type", c.Type, "provider")
	f.StringVar(&c.Mode, "mode", c.Mode, "routing mode")
	f.BoolVar(&c.Enabled, "enabled", c.Enabled, "enabled")
	f.BoolVar(&c.IncludeSilent, "include-silent", c.IncludeSilent, "silent events")
	f.BoolVar(&c.AllowInsecureHTTP, "allow-insecure-http", c.AllowInsecureHTTP, "allow local targets")
	f.IntVar(&c.TopicID, "topic-id", c.TopicID, "Telegram topic ID")
	f.StringVar(&c.Sound, "sound", c.Sound, "sound")
	f.StringVar(&c.Group, "group", c.Group, "group")
	f.Func("categories", "comma-separated categories", func(v string) error { c.Categories = strings.Split(v, ","); return nil })
	f.Func("fallback-triggers", "comma-separated fallback triggers", func(v string) error { c.FallbackTriggers = strings.Split(v, ","); return nil })
	f.Func("quiet-hours", "HH:MM-HH:MM", func(v string) error {
		start, end, ok := strings.Cut(v, "-")
		if !ok {
			return errors.New("channel_invalid_options")
		}
		if c.QuietHours == nil {
			c.QuietHours = &channels.QuietHours{}
		}
		c.QuietHours.Start, c.QuietHours.End = start, end
		return nil
	})
	f.Func("timezone", "quiet hours timezone", func(v string) error {
		if c.QuietHours == nil {
			c.QuietHours = &channels.QuietHours{}
		}
		c.QuietHours.TZ = v
		return nil
	})
	// The only credential options accept environment variable names or a
	// non-echoing controlling-terminal prompt. No literal secret in argv.
	var secretEdits []struct{ field, env string }
	f.Func("secret-env", "FIELD=ENV_NAME", func(v string) error {
		field, env, ok := strings.Cut(v, "=")
		if !ok || env == "" {
			return errors.New("channel_invalid_options")
		}
		secretEdits = append(secretEdits, struct{ field, env string }{field, env})
		return nil
	})
	f.Func("prompt-secret", "FIELD", func(v string) error {
		secretEdits = append(secretEdits, struct{ field, env string }{v, ""})
		return nil
	})
	if f.Parse(args) != nil || f.NArg() != 0 {
		return errors.New("channel_invalid_options")
	}
	for _, edit := range secretEdits {
		value := "env:" + edit.env
		if edit.env == "" {
			if !setChannelSecret(c, edit.field, "") {
				return errors.New("channel_invalid_options")
			}
			secret, err := promptChannelSecret(edit.field)
			if err != nil {
				return err
			}
			value = secret
		}
		if !setChannelSecret(c, edit.field, value) {
			return errors.New("channel_invalid_options")
		}
	}
	return nil
}

func setChannelSecret(c *channels.ChannelConfig, field, value string) bool {
	switch field {
	case "url":
		c.URL = value
	case "secret":
		c.Secret = value
	case "botToken":
		c.BotToken = value
	case "chatId":
		c.ChatID = value
	case "deviceKey":
		c.DeviceKey = value
	case "serverUrl":
		c.ServerURL = value
	case "topic":
		c.Topic = value
	case "token":
		c.Token = value
	case "appToken":
		c.AppToken = value
	case "userKey":
		c.UserKey = value
	default:
		if !strings.HasPrefix(field, "header:") || len(field) <= 7 {
			return false
		}
		if c.Headers == nil {
			c.Headers = make(map[string]string)
		}
		c.Headers[strings.TrimPrefix(field, "header:")] = value
	}
	return true
}

func testChannelCLI(dir, name string, direct bool, out io.Writer) error {
	ctx, cancel := context.WithTimeout(context.Background(), 45*time.Second)
	defer cancel()
	if direct {
		fmt.Fprintln(out, "direct test uses this shell environment")
		cfg, err := loadChannels(dir)
		if err != nil {
			return err
		}
		for _, c := range cfg.Channels {
			if c.Name == name {
				code := channels.Send(ctx, c, channelTestEvent())
				if code != "channel_sent" {
					return errors.New(code)
				}
				fmt.Fprintln(out, code)
				return nil
			}
		}
		return errors.New("channel_not_found")
	}
	client, closeClient := channelClient(dir)
	defer closeClient()
	body, _ := json.Marshal(map[string]string{"name": name})
	resp, err := client.Post("http://local/v1/channels/test", "application/json", bytes.NewReader(body))
	if err != nil {
		return errors.New("channel_service_unavailable")
	}
	var answer struct{ EventID string }
	err = json.NewDecoder(io.LimitReader(resp.Body, 4096)).Decode(&answer)
	resp.Body.Close()
	if resp.StatusCode == 404 {
		return errors.New("channel_not_found_or_service_outdated")
	}
	if resp.StatusCode != 200 || err != nil || !traceEventRE.MatchString(answer.EventID) {
		return errors.New("channel_test_rejected")
	}
	for {
		state, code, err := notifyState(ctx, client, answer.EventID)
		if err != nil {
			return errors.New("channel_status_unavailable")
		}
		if state == "sent" {
			fmt.Fprintln(out, "channel_sent")
			return nil
		}
		if state == "failed" || state == "suppressed" {
			if strings.HasPrefix(code, "channel_") && identifier.MatchString(code) {
				return errors.New(code)
			}
			return errors.New("channel_test_failed")
		}
		select {
		case <-ctx.Done():
			return errors.New("channel_timeout")
		case <-time.After(200 * time.Millisecond):
		}
	}
}

func setupLocalCLI(dir, creds string, args []string) error {
	agent := "auto"
	if len(args) > 1 {
		return errors.New("usage: setup --local-only [AGENT]")
	}
	if len(args) == 1 {
		agent = args[0]
	}
	j := setupRequest{ID: eventID("setup-local", randomEventSeed()), Agent: agent, LocalOnly: true}
	if !j.valid() {
		return errors.New("invalid_setup")
	}
	if err := prepareDir(dir); err != nil {
		return stateDirectoryError(err)
	}
	if err := mutateChannels(dir, func(c *channels.Config) error { c.RelayEnabled = false; return nil }); err != nil {
		return err
	}
	if err := ensureService(dir, creds); err != nil {
		return err
	}
	client, closeClient := channelClient(dir)
	defer closeClient()
	body, _ := json.Marshal(j)
	resp, err := client.Post("http://local/v1/setup", "application/json", bytes.NewReader(body))
	if err != nil {
		return errors.New("service_unavailable")
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		return errors.New("setup_rejected")
	}
	_, err = io.Copy(os.Stdout, io.LimitReader(resp.Body, 8192))
	return err
}
