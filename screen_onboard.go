package main

// `screen enable|disable|prompt-permissions --json` and the user's switch file:
// what the phone's one-tap setup runs over SSH (docs/screen-host.md).
//
// enable and disable write <state>/screen-host/switch.json (owner-only,
// atomically) and start, restart or stop the Hook App so the host acts on it,
// then answer with the fresh `screen status`. prompt-permissions is the only
// command that opens the app in front of the user; `screen arm` never does.

import (
	"encoding/json"
	"os"
	"path/filepath"
	"time"
)

const (
	screenSwitchName = "switch.json"
	// screenShowPermissionsName is the request a running app picks up (a
	// started one gets --show-permissions instead).
	screenShowPermissionsName = "show-permissions"
)

type screenSwitch struct {
	V       int  `json:"v"`
	Enabled bool `json:"enabled"`
}

// writeScreenSwitch sets the user's switch; changed reports whether the file
// said something else before.
func writeScreenSwitch(stateDir string, on bool) (changed bool, err error) {
	state := resolveStateDir(stateDir)
	host := filepath.Join(state, screenHostDirName)
	for _, d := range []string{state, host} {
		if err = prepareDir(d); err != nil {
			return false, err
		}
	}
	was, known := readScreenSwitch(state)
	b, _ := json.Marshal(screenSwitch{V: 1, Enabled: on})
	if err = writePrivateAtomic(host, screenSwitchName, b); err != nil {
		return false, err
	}
	return !known || was != on, nil
}

// readScreenSwitch is the switch as written, and whether there is one.
func readScreenSwitch(stateDir string) (on, known bool) {
	var s screenSwitch
	if readPrivateJSON(filepath.Join(resolveStateDir(stateDir), screenHostDirName, screenSwitchName), &s) != nil || s.V != 1 {
		return false, false
	}
	return s.Enabled, true
}

// screenSetEnabled flips the switch and makes the app match: a running host
// reads the switch only when it starts, so it is stopped (disable) or
// restarted (enable) when the switch changed; a stopped one is started for
// enable. Without the app only the switch is written.
func screenSetEnabled(env screenEnv, on bool) screenStatus {
	changed, err := writeScreenSwitch(env.stateDir, on)
	if err != nil {
		return screenReadStatus(env)
	}
	if _, installed := env.appPath(); !installed {
		return screenReadStatus(env)
	}
	_, known, running := env.readHost()
	if known && running && changed && env.quit != nil {
		_ = env.quit()
		running = false
	}
	if on && !running {
		_ = env.launch()
	}
	deadline := time.Now().Add(env.ackWait)
	for {
		st := screenReadStatus(env)
		done := on && st.Running && st.Enabled || !on && !st.Running
		if done || !time.Now().Before(deadline) {
			if !on {
				st.Enabled = false // the host's last word is older than the switch
			}
			return st
		}
		time.Sleep(env.poll)
	}
}

type screenPromptResult struct {
	OK       bool   `json:"ok"`
	Prompted bool   `json:"prompted"`
	Reason   string `json:"reason,omitempty"`
}

// screenPromptPermissions opens the Hook App in front on its permission
// guide. It refuses unless someone is at an unlocked desktop to see it.
func screenPromptPermissions(env screenEnv) screenPromptResult {
	refuse := func(reason string) screenPromptResult { return screenPromptResult{Reason: reason} }
	if _, installed := env.appPath(); !installed {
		return refuse("not-installed")
	}
	switch env.desktop() {
	case "none":
		return refuse("no-desktop")
	case "locked":
		return refuse("locked")
	}
	if env.foreground == nil {
		return refuse("host-off")
	}
	request := filepath.Join(env.hostDir(), screenShowPermissionsName)
	for _, d := range []string{env.stateDir, env.hostDir()} {
		if prepareDir(d) != nil {
			return refuse("state-dir")
		}
	}
	if writePrivateAtomic(env.hostDir(), screenShowPermissionsName, []byte("{}")) != nil {
		return refuse("state-dir")
	}
	prompted, err := env.foreground()
	if err != nil || !prompted {
		os.Remove(request)
	}
	if err != nil {
		return refuse("host-off")
	}
	return screenPromptResult{OK: true, Prompted: prompted}
}
