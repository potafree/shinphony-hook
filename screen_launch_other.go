//go:build !darwin && !windows && !linux

package main

// The other Unix targets (BSDs) have no Hook App host: the CLI answers
// not-installed and never starts anything.

func screenHostAppPath() (string, bool) { return "", false }

func launchScreenHost(string) error { return errScreenHostUnsupported }

func screenConsoleDesktop() string { return "none" }

func launchScreenHostForeground(string) (bool, error) { return false, errScreenHostUnsupported }
