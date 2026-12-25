package channels

import (
	"errors"
	"os"
	"regexp"
	"strings"
)

var envName = regexp.MustCompile(`^[A-Za-z_][A-Za-z0-9_]{0,127}$`)

func isEnvironment(value string) bool { return strings.HasPrefix(value, "env:") }
func validReference(value string) bool {
	return len(value) <= 8192 && (!isEnvironment(value) || envName.MatchString(strings.TrimPrefix(value, "env:")))
}

func resolve(value string) (string, error) {
	if !validReference(value) {
		return "", errors.New("channel_invalid_config")
	}
	if isEnvironment(value) {
		value = os.Getenv(strings.TrimPrefix(value, "env:"))
		if value == "" {
			return "", errors.New("channel_missing_env")
		}
	}
	if len(value) > 8192 {
		return "", errors.New("channel_invalid_config")
	}
	return value, nil
}

func resolveChannel(c ChannelConfig) (ChannelConfig, error) {
	for _, field := range []*string{&c.URL, &c.Secret, &c.BotToken, &c.ChatID, &c.DeviceKey, &c.ServerURL, &c.Topic, &c.Token, &c.AppToken, &c.UserKey, &c.Sound, &c.Group} {
		value, err := resolve(*field)
		if err != nil {
			return ChannelConfig{}, err
		}
		*field = value
	}
	headers := make(map[string]string, len(c.Headers))
	for key, ref := range c.Headers {
		value, err := resolve(ref)
		if err != nil {
			return ChannelConfig{}, err
		}
		headers[key] = value
	}
	if !validHeaders(headers) {
		return ChannelConfig{}, errors.New("channel_invalid_config")
	}
	c.Headers = headers
	return c, nil
}
