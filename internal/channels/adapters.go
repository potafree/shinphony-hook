package channels

import (
	"bytes"
	"context"
	"crypto/hmac"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"net/http"
	"regexp"
	"strings"
)

var headerName = regexp.MustCompile(`^[!#$%&'*+.^_` + "\x60" + `|~0-9A-Za-z-]+$`)
var botTokenPattern = regexp.MustCompile(`^[A-Za-z0-9_:-]+$`)

func validHeaders(headers map[string]string) bool {
	seen := map[string]bool{}
	for name, value := range headers {
		lower := strings.ToLower(name)
		if !headerName.MatchString(name) || seen[lower] || strings.HasPrefix(lower, "x-shinphony-") || strings.HasPrefix(lower, "content-") || !validReference(value) {
			return false
		}
		switch lower {
		case "host", "connection", "transfer-encoding", "trailer", "upgrade", "proxy-authorization", "proxy-connection", "te", "expect":
			return false
		}
		for _, ch := range value {
			if ch < 32 || ch == 127 {
				return false
			}
		}
		seen[lower] = true
	}
	return true
}

func fallback(text, other string) string {
	if text != "" {
		return text
	}
	return other
}

func request(ctx context.Context, c ChannelConfig, e Event) (*http.Request, error) {
	c, err := resolveChannel(c)
	if err != nil {
		return nil, err
	}
	title := fallback(e.Title, fallback(e.Body, e.Status))
	title = fallback(title, "Shinphony")
	message := fallback(e.Body, title)
	text := title
	if e.Body != "" && e.Body != title {
		text += "\n" + e.Body
	}
	priority := 0
	if e.Status == "attention" || e.Status == "failed" {
		priority = 1
	}
	if e.Silent {
		priority = -1
	}
	target := c.URL
	var data any
	switch c.Type {
	case "webhook":
		data = e
	case "telegram":
		if !botTokenPattern.MatchString(c.BotToken) || c.ChatID == "" {
			return nil, errors.New("channel_invalid_config")
		}
		target = "https://api.telegram.org/bot" + c.BotToken + "/sendMessage"
		p := map[string]any{"chat_id": c.ChatID, "text": text, "disable_notification": e.Silent}
		if c.TopicID > 0 {
			p["message_thread_id"] = c.TopicID
		}
		data = p
	case "bark":
		target = strings.TrimRight(fallback(c.ServerURL, "https://api.day.app"), "/") + "/push"
		level := "active"
		if priority == 1 {
			level = "timeSensitive"
		} else if e.Silent {
			level = "passive"
		}
		p := map[string]any{"title": title, "body": message, "device_key": c.DeviceKey, "group": fallback(c.Group, fallback(e.Project, "Shinphony")), "level": level}
		if c.Sound != "" {
			p["sound"] = c.Sound
		}
		data = p
	case "ntfy":
		target = fallback(c.ServerURL, "https://ntfy.sh")
		tag := "white_check_mark"
		if priority == 1 {
			tag = "warning"
		}
		data = map[string]any{"topic": c.Topic, "title": title, "message": message, "priority": priority + 3, "tags": []string{tag}}
	case "discord":
		data = map[string]any{"content": text, "allowed_mentions": map[string]any{"parse": []string{}}}
	case "slack":
		data = map[string]any{"text": strings.NewReplacer("&", "&amp;", "<", "&lt;", ">", "&gt;").Replace(text), "mrkdwn": false}
	case "pushover":
		target = "https://api.pushover.net/1/messages.json"
		p := map[string]any{"token": c.AppToken, "user": c.UserKey, "title": title, "message": message, "priority": priority}
		if c.Sound != "" {
			p["sound"] = c.Sound
		}
		data = p
	default:
		return nil, errors.New("channel_invalid_config")
	}
	u, err := validateURL(target, c.AllowInsecureHTTP)
	if err != nil {
		return nil, errBlocked
	}
	raw, err := json.Marshal(data)
	if err != nil {
		return nil, errors.New("channel_invalid_config")
	}
	req, err := http.NewRequestWithContext(ctx, http.MethodPost, u.String(), bytes.NewReader(raw))
	if err != nil {
		return nil, errBlocked
	}
	for name, value := range c.Headers {
		req.Header.Set(name, value)
	}
	req.Header.Set("Content-Type", "application/json")
	if c.Type == "webhook" {
		req.Header.Set("X-Shinphony-Event-Id", e.ID)
		if c.Secret != "" {
			mac := hmac.New(sha256.New, []byte(c.Secret))
			mac.Write(raw)
			req.Header.Set("X-Shinphony-Signature-256", "sha256="+hex.EncodeToString(mac.Sum(nil)))
		}
	}
	if c.Type == "ntfy" && c.Token != "" {
		if strings.ContainsAny(c.Token, "\r\n") {
			return nil, errors.New("channel_invalid_config")
		}
		req.Header.Set("Authorization", "Bearer "+c.Token)
	}
	return req, nil
}

func providerAccepted(kind string, body []byte) bool {
	switch kind {
	case "telegram":
		var data struct {
			OK bool `json:"ok"`
		}
		return json.Unmarshal(body, &data) == nil && data.OK
	case "bark":
		var data struct {
			Code int `json:"code"`
		}
		return json.Unmarshal(body, &data) == nil && data.Code == 200
	case "pushover":
		var data struct {
			Status int `json:"status"`
		}
		return json.Unmarshal(body, &data) == nil && data.Status == 1
	}
	return true
}
