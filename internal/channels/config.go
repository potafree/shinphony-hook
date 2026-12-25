// Package channels implements local notification routing and delivery.
package channels

import (
	"bytes"
	"encoding/json"
	"errors"
	"io"
	"regexp"
	"slices"
	"time"
)

const MaxConfigBytes = 64 << 10

type Config struct {
	Version      int             `json:"version"`
	RelayEnabled bool            `json:"relayEnabled"`
	Channels     []ChannelConfig `json:"channels"`
}

type ChannelConfig struct {
	Name              string            `json:"name"`
	Type              string            `json:"type"`
	Enabled           bool              `json:"enabled"`
	Mode              string            `json:"mode"`
	FallbackTriggers  []string          `json:"fallbackTriggers,omitempty"`
	Categories        []string          `json:"categories,omitempty"`
	IncludeSilent     bool              `json:"includeSilent,omitempty"`
	QuietHours        *QuietHours       `json:"quietHours,omitempty"`
	AllowInsecureHTTP bool              `json:"allowInsecureHTTP,omitempty"`
	URL               string            `json:"url,omitempty"`
	Secret            string            `json:"secret,omitempty"`
	Headers           map[string]string `json:"headers,omitempty"`
	BotToken          string            `json:"botToken,omitempty"`
	ChatID            string            `json:"chatId,omitempty"`
	TopicID           int               `json:"topicId,omitempty"`
	DeviceKey         string            `json:"deviceKey,omitempty"`
	ServerURL         string            `json:"serverUrl,omitempty"`
	Topic             string            `json:"topic,omitempty"`
	Token             string            `json:"token,omitempty"`
	AppToken          string            `json:"appToken,omitempty"`
	UserKey           string            `json:"userKey,omitempty"`
	Sound             string            `json:"sound,omitempty"`
	Group             string            `json:"group,omitempty"`
}

type QuietHours struct {
	Start          string `json:"start"`
	End            string `json:"end"`
	TZ             string `json:"tz"`
	AllowAttention bool   `json:"allowAttention,omitempty"`
}

type Event struct {
	ID       string    `json:"eventId"`
	Status   string    `json:"status"`
	Category string    `json:"category"`
	Title    string    `json:"title"`
	Body     string    `json:"body"`
	Agent    string    `json:"agent"`
	Project  string    `json:"project"`
	Host     string    `json:"host"`
	At       time.Time `json:"timestamp"`
	Silent   bool      `json:"silent"`
}

func DefaultConfig() Config {
	return Config{Version: 1, RelayEnabled: true, Channels: []ChannelConfig{}}
}

var namePattern = regexp.MustCompile(`^[a-z0-9][a-z0-9_-]{0,31}$`)
var kinds = []string{"webhook", "telegram", "bark", "ntfy", "discord", "slack", "pushover"}
var statuses = []string{"attention", "failed", "completed"}
var categories = []string{"attention", "failed", "completed", "approval_required", "question", "task_complete", "error", "task_started", "session_started", "session_ended", "tool_running", "tool_finished", "turn_complete"}
var triggers = []string{"free_daily_limit", "rate_limited"}

func Decode(r io.Reader) (Config, error) {
	raw, err := io.ReadAll(io.LimitReader(r, MaxConfigBytes+1))
	if err != nil || len(raw) > MaxConfigBytes {
		return Config{}, errors.New("channel_invalid_config")
	}
	cfg := DefaultConfig()
	cfg.Version = 0
	decoder := json.NewDecoder(bytes.NewReader(raw))
	decoder.DisallowUnknownFields()
	if decoder.Decode(&cfg) != nil || decoder.Decode(new(any)) != io.EOF || cfg.Validate() != nil {
		return Config{}, errors.New("channel_invalid_config")
	}
	return cfg, nil
}

func (c *Config) Validate() error {
	if c.Version != 1 || len(c.Channels) > 16 {
		return errors.New("channel_invalid_config")
	}
	names := map[string]bool{}
	for i := range c.Channels {
		ch := &c.Channels[i]
		if !namePattern.MatchString(ch.Name) || names[ch.Name] || !slices.Contains(kinds, ch.Type) || !ch.valid() {
			return errors.New("channel_invalid_config")
		}
		names[ch.Name] = true
	}
	return nil
}

func (c *ChannelConfig) valid() bool {
	if c.Mode == "" {
		c.Mode = "always"
	}
	if c.Mode != "always" && c.Mode != "only" && c.Mode != "fallback_on_429" {
		return false
	}
	if c.Categories == nil {
		c.Categories = slices.Clone(statuses)
	}
	if c.FallbackTriggers == nil {
		c.FallbackTriggers = []string{"free_daily_limit"}
	}
	for _, category := range c.Categories {
		if !slices.Contains(categories, category) {
			return false
		}
	}
	for _, trigger := range c.FallbackTriggers {
		if !slices.Contains(triggers, trigger) {
			return false
		}
	}
	if c.QuietHours != nil {
		if _, _, _, ok := c.QuietHours.times(); !ok {
			return false
		}
	}
	if c.TopicID < 0 || !validHeaders(c.Headers) {
		return false
	}
	for _, ref := range []string{c.URL, c.Secret, c.BotToken, c.ChatID, c.DeviceKey, c.ServerURL, c.Topic, c.Token, c.AppToken, c.UserKey, c.Sound, c.Group} {
		if !validReference(ref) {
			return false
		}
	}
	for _, url := range []string{c.URL, c.ServerURL} {
		if url != "" && !isEnvironment(url) {
			if _, err := validateURL(url, c.AllowInsecureHTTP); err != nil {
				return false
			}
		}
	}
	switch c.Type {
	case "webhook", "discord", "slack":
		return c.URL != ""
	case "telegram":
		return c.BotToken != "" && c.ChatID != ""
	case "bark":
		return c.DeviceKey != ""
	case "ntfy":
		return c.Topic != ""
	case "pushover":
		return c.AppToken != "" && c.UserKey != ""
	}
	return false
}

func (q QuietHours) times() (int, int, *time.Location, bool) {
	start, a := time.Parse("15:04", q.Start)
	end, b := time.Parse("15:04", q.End)
	zone := q.TZ
	if zone == "" {
		zone = "Local"
	}
	loc, c := time.LoadLocation(zone)
	return start.Hour()*60 + start.Minute(), end.Hour()*60 + end.Minute(), loc, len(q.Start) == 5 && len(q.End) == 5 && a == nil && b == nil && c == nil
}

func (c ChannelConfig) matches(e Event) bool {
	filter := c.Categories
	if filter == nil {
		filter = statuses
	}
	return c.Enabled && (slices.Contains(filter, e.Status) || slices.Contains(filter, e.Category))
}

// SuppressRelay applies event-level routing before the delivery-only filters.
func (c Config) SuppressRelay(e Event) bool {
	if !c.RelayEnabled {
		return true
	}
	for _, ch := range c.Channels {
		if ch.Mode == "only" && ch.matches(e) {
			return true
		}
	}
	return false
}

func (c ChannelConfig) Accepts(e Event, trigger string) bool {
	if !c.matches(e) || (e.Silent && !c.IncludeSilent) {
		return false
	}
	if trigger == "" {
		if c.Mode == "fallback_on_429" {
			return false
		}
	} else {
		allowed := c.FallbackTriggers
		if allowed == nil {
			allowed = []string{"free_daily_limit"}
		}
		if c.Mode != "fallback_on_429" || !slices.Contains(allowed, trigger) {
			return false
		}
	}
	if q := c.QuietHours; q != nil && !(q.AllowAttention && (e.Status == "attention" || e.Status == "failed")) {
		start, end, zone, ok := q.times()
		if !ok {
			return false
		}
		now := e.At.In(zone)
		minute := now.Hour()*60 + now.Minute()
		if start == end || (start < end && minute >= start && minute < end) || (start > end && (minute >= start || minute < end)) {
			return false
		}
	}
	return true
}
