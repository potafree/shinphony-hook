package main

import (
	"errors"
	"fmt"
	"os"
	"runtime"

	"golang.org/x/term"
)

func promptChannelSecret(field string) (string, error) {
	path := "/dev/tty"
	if runtime.GOOS == "windows" {
		path = "CONIN$"
	}
	tty, err := os.OpenFile(path, os.O_RDWR, 0)
	if err != nil {
		return "", errors.New("channel_terminal_required")
	}
	defer tty.Close()
	if !term.IsTerminal(int(tty.Fd())) {
		return "", errors.New("channel_terminal_required")
	}
	fmt.Fprintln(os.Stderr, "Enter channel credential for", field)
	secret, err := term.ReadPassword(int(tty.Fd()))
	fmt.Fprintln(os.Stderr)
	if err != nil || len(secret) == 0 || len(secret) > 8192 {
		return "", errors.New("channel_invalid_secret")
	}
	return string(secret), nil
}
