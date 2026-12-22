package main

import (
	"archive/zip"
	"bytes"
	"crypto"
	"crypto/ed25519"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"testing"
	"time"

	"github.com/sigstore/sigstore/pkg/signature"
	"github.com/theupdateframework/go-tuf/v2/metadata"
)

const testTeam = "ABCDE12345"

// tufTargets serves a signed TUF repository with the given targets (name ->
// body, custom metadata) over local TLS.
func tufTargets(t *testing.T, targets map[string]struct {
	body   []byte
	custom any
}) (updatePolicy, *http.Client) {
	t.Helper()
	_, key, err := ed25519.GenerateKey(nil)
	if err != nil {
		t.Fatal(err)
	}
	signer, err := signature.LoadSigner(key, crypto.Hash(0))
	if err != nil {
		t.Fatal(err)
	}
	pub, err := metadata.KeyFromPublicKey(key.Public())
	if err != nil {
		t.Fatal(err)
	}
	exp := time.Now().Add(time.Hour)
	root := metadata.Root(exp)
	root.Signed.ConsistentSnapshot = false
	for _, role := range []string{"root", "targets", "snapshot", "timestamp"} {
		if err = root.Signed.AddKey(pub, role); err != nil {
			t.Fatal(err)
		}
	}
	if _, err = root.Sign(signer); err != nil {
		t.Fatal(err)
	}
	raw, _ := root.ToBytes(false)
	tm := metadata.Targets(exp)
	files := map[string][]byte{}
	for name, tg := range targets {
		f, err := metadata.TargetFile().FromBytes(name, tg.body, "sha256")
		if err != nil {
			t.Fatal(err)
		}
		c, _ := json.Marshal(tg.custom)
		r := json.RawMessage(c)
		f.Custom = &r
		tm.Signed.Targets[name] = f
		files["/targets/"+name] = tg.body
	}
	snapshot := metadata.Snapshot(exp)
	snapshot.Signed.Meta["targets.json"] = metadata.MetaFile(1)
	timestamp := metadata.Timestamp(exp)
	timestamp.Signed.Meta["snapshot.json"] = metadata.MetaFile(1)
	for _, m := range []interface {
		Sign(signature.Signer) (*metadata.Signature, error)
	}{tm, snapshot, timestamp} {
		if _, err = m.Sign(signer); err != nil {
			t.Fatal(err)
		}
	}
	files["/metadata/targets.json"], _ = tm.ToBytes(false)
	files["/metadata/snapshot.json"], _ = snapshot.ToBytes(false)
	files["/metadata/timestamp.json"], _ = timestamp.ToBytes(false)
	srv := httptest.NewTLSServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		b, ok := files[r.URL.Path]
		if !ok {
			http.NotFound(w, r)
			return
		}
		w.Write(b)
	}))
	t.Cleanup(srv.Close)
	return updatePolicy{true, srv.URL + "/metadata/", srv.URL + "/targets/", raw}, srv.Client()
}

// appZip is a release zip: one top folder (the app) with a marker file.
func appZip(t *testing.T, top, marker string) []byte {
	t.Helper()
	var b bytes.Buffer
	z := zip.NewWriter(&b)
	w, _ := z.Create(top + "/marker.txt")
	w.Write([]byte(marker))
	z.Close()
	return b.Bytes()
}

// fakeAppOS installs into a temp "Applications" folder and plays the app.
type fakeAppOS struct {
	root      string
	version   string // the installed bundle's version
	verifyErr error
	healthy   bool
	session   bool
	steps     []string
}

func (f *fakeAppOS) path() string { return filepath.Join(f.root, "Hook App") }

func (f *fakeAppOS) system(t *testing.T) appSystem {
	return appSystem{
		installed: func() (string, bool) {
			if _, err := os.Stat(f.path()); err != nil {
				return "", false
			}
			return f.path(), true
		},
		version:     func(string) string { return f.version },
		installPath: func() (string, error) { return f.path(), nil },
		stagedApp:   func(dir string) string { return filepath.Join(dir, "Hook App") },
		verify: func(app string, tg appTarget) error {
			f.steps = append(f.steps, "verify")
			if _, err := os.Stat(filepath.Join(app, "marker.txt")); err != nil {
				return errors.New("no app in the zip")
			}
			return f.verifyErr
		},
		quit:    func(path string) error { f.steps = append(f.steps, "quit"); return nil },
		start:   func(stateDir string) error { f.steps = append(f.steps, "start"); return nil },
		health:  func(since time.Time) bool { f.steps = append(f.steps, "health"); return f.healthy },
		session: func() bool { return f.session },
		screen:  func() screenStatus { return screenStatus{V: 1, Installed: true, Ports: []int{}} },
	}
}

// appRelease publishes one app target and returns its sha256.
func appRelease(t *testing.T, seq int64, marker string, mut func(*appTarget)) (updatePolicy, *http.Client, string) {
	tg := appTarget{Kind: "app", Platform: appPlatform(), Version: "0.1.0+2", Sequence: seq, APIVersion: 1,
		BundleID: hookAppBundleID, TeamID: testTeam}
	if mut != nil {
		mut(&tg)
	}
	body := appZip(t, "Hook App", marker)
	sum := sha256.Sum256(body)
	p, c := tufTargets(t, map[string]struct {
		body   []byte
		custom any
	}{"app/" + appPlatform(): {body, tg}})
	return p, c, hex.EncodeToString(sum[:])
}

func runAppCLI(t *testing.T, dir string, sys appSystem, args ...string) (map[string]any, error) {
	t.Helper()
	var out bytes.Buffer
	err := appCLIWith(dir, sys, args, &out)
	var m map[string]any
	if e := json.Unmarshal(out.Bytes(), &m); e != nil {
		t.Fatalf("%v: output %q is not one JSON object", args, out.String())
	}
	return m, err
}

// appTestSetup: a Hook (release 2026120301) whose release carries the app at
// seq; returns the state dir, the fake OS and the target's sha256.
func appTestSetup(t *testing.T, seq int64, marker string, mut func(*appTarget)) (string, *fakeAppOS, string) {
	t.Helper()
	releaseBuild(t, false)
	withSequence(t, "2026120301")
	dir := privateTemp(t)
	p, c, sum := appRelease(t, seq, marker, mut)
	writePolicy(t, dir, p)
	withUpdateClient(t, c)
	return dir, &fakeAppOS{root: privateTemp(t), healthy: true, version: "0.1.0+1"}, sum
}

// installedApp puts an app folder in place, optionally with the CLI's record.
func installedApp(t *testing.T, dir string, f *fakeAppOS, marker, sum string, seq int64) {
	t.Helper()
	os.MkdirAll(f.path(), 0700)
	os.WriteFile(filepath.Join(f.path(), "marker.txt"), []byte(marker), 0600)
	if sum != "" {
		if err := prepareDir(filepath.Join(dir, "updates")); err != nil {
			t.Fatal(err)
		}
		if err := writeAppRecord(filepath.Join(dir, "updates"), appRecord{V: 1, Path: f.path(), SHA256: sum, Sequence: seq, Version: "0.1.0+1"}); err != nil {
			t.Fatal(err)
		}
	}
}

func readMarker(t *testing.T, path string) string {
	t.Helper()
	b, err := os.ReadFile(filepath.Join(path, "marker.txt"))
	if err != nil {
		t.Fatal(err)
	}
	return string(b)
}

func readRecord(t *testing.T, dir string) appRecord {
	t.Helper()
	var r appRecord
	readPrivateJSON(filepath.Join(dir, "updates", appRecordName), &r)
	return r
}

const oldSum = "0000000000000000000000000000000000000000000000000000000000000000"

func TestAppCLIUsage(t *testing.T) {
	dir := privateTemp(t)
	f := &fakeAppOS{root: privateTemp(t)}
	for _, args := range [][]string{nil, {"status"}, {"install"}, {"nope", "--json"}, {"update", "--json", "x"}} {
		if err := appCLIWith(dir, f.system(t), args, &bytes.Buffer{}); err == nil {
			t.Fatalf("%v accepted", args)
		}
	}
}

func TestAppStatus(t *testing.T) {
	dir, f, _ := appTestSetup(t, 2026120301, "v2", nil)
	m, err := runAppCLI(t, dir, f.system(t), "status", "--json")
	if err != nil || m["installed"] != false {
		t.Fatalf("status = %v, %v", m, err)
	}
	// Installed by hand: no record, the identity is unknown.
	installedApp(t, dir, f, "v1", "", 0)
	m, _ = runAppCLI(t, dir, f.system(t), "status", "--json")
	if m["installed"] != true || m["known"] != false || m["version"] != "0.1.0+1" || m["sequence"] != nil {
		t.Fatalf("status = %v", m)
	}
	installedApp(t, dir, f, "v1", oldSum, 2026113001)
	m, _ = runAppCLI(t, dir, f.system(t), "status", "--json")
	if m["known"] != true || m["sequence"] != float64(2026113001) || m["sha256"] != oldSum {
		t.Fatalf("status = %v", m)
	}
}

func TestAppRecordForAnotherPathIsUnknown(t *testing.T) {
	dir, f, _ := appTestSetup(t, 2026120301, "v2", nil)
	installedApp(t, dir, f, "v1", oldSum, 2026113001)
	writeAppRecord(filepath.Join(dir, "updates"), appRecord{V: 1, Path: "/elsewhere/Hook App", SHA256: oldSum, Sequence: 2026113001})
	m, _ := runAppCLI(t, dir, f.system(t), "status", "--json")
	if m["known"] != false {
		t.Fatalf("status = %v", m)
	}
}

func TestAppInstallVerifiesStartsChecksHealthAndRecords(t *testing.T) {
	dir, f, sum := appTestSetup(t, 2026120301, "v2", nil)
	m, err := runAppCLI(t, dir, f.system(t), "install", "--json")
	if err != nil || m["installed"] != true || m["sequence"] != float64(2026120301) || m["version"] != "0.1.0+2" {
		t.Fatalf("install = %v, %v", m, err)
	}
	if readMarker(t, f.path()) != "v2" {
		t.Fatal("not installed")
	}
	if want := "verify start health"; joinSteps(f.steps) != want {
		t.Fatalf("steps %q, want %q", joinSteps(f.steps), want)
	}
	if r := readRecord(t, dir); r.Path != f.path() || r.SHA256 != sum || r.Sequence != 2026120301 || r.Version != "0.1.0+2" {
		t.Fatalf("record = %+v", r)
	}
	if entries, _ := os.ReadDir(f.root); len(entries) != 1 {
		t.Fatalf("left %v", entries)
	}
	if _, err = runAppCLI(t, dir, f.system(t), "install", "--json"); err == nil {
		t.Fatal("install over an installed app")
	}
}

func TestAppUpdateSwapsKeepsOldAndQuitsFirst(t *testing.T) {
	dir, f, sum := appTestSetup(t, 2026120301, "v2", nil)
	installedApp(t, dir, f, "v1", oldSum, 2026113001)
	m, err := runAppCLI(t, dir, f.system(t), "update", "--json")
	if err != nil || m["updated"] != true || m["sequence"] != float64(2026120301) {
		t.Fatalf("update = %v, %v", m, err)
	}
	if want := "verify quit start health"; joinSteps(f.steps) != want {
		t.Fatalf("steps %q, want %q", joinSteps(f.steps), want)
	}
	if readMarker(t, f.path()) != "v2" || readMarker(t, filepath.Join(f.root, ".Hook App.old")) != "v1" {
		t.Fatal("swap did not keep the previous app")
	}
	if readRecord(t, dir).SHA256 != sum {
		t.Fatal("record not updated")
	}
}

// An app installed by hand has no record: its identity is unknown, so the
// signed release is offered and installed over it.
func TestAppUpdateOverAHandInstall(t *testing.T) {
	dir, f, _ := appTestSetup(t, 2026120301, "v2", nil)
	installedApp(t, dir, f, "v1", "", 0)
	if m, _ := runAppCLI(t, dir, f.system(t), "check", "--json"); m["updateAvailable"] != true {
		t.Fatalf("check = %v", m)
	}
	if m, err := runAppCLI(t, dir, f.system(t), "update", "--json"); err != nil || m["updated"] != true {
		t.Fatalf("update = %v, %v", m, err)
	}
}

func TestAppUpdateNeedsANewTargetAndANewerSequence(t *testing.T) {
	cases := []struct {
		name string
		sum  func(target string) string
		seq  int64
	}{
		{"same target", func(target string) string { return target }, 2026113001},
		{"other target, same sequence", func(string) string { return oldSum }, 2026120301},
		{"other target, older release", func(string) string { return oldSum }, 2026129999},
	}
	for _, c := range cases {
		dir, f, sum := appTestSetup(t, 2026120301, "v2", nil)
		installedApp(t, dir, f, "v1", c.sum(sum), c.seq)
		m, err := runAppCLI(t, dir, f.system(t), "update", "--json")
		if err != nil || m["updated"] != false || len(f.steps) != 0 {
			t.Fatalf("%s: update = %v, %v, steps %v", c.name, m, err, f.steps)
		}
		if entries, _ := os.ReadDir(filepath.Join(dir, "updates", "targets")); len(entries) != 0 {
			t.Fatalf("%s: downloaded although nothing newer", c.name)
		}
		if m, _ = runAppCLI(t, dir, f.system(t), "check", "--json"); m["updateAvailable"] != false {
			t.Fatalf("%s: check = %v", c.name, m)
		}
	}
}

func TestAppUpdateRefusesAVerifyFailureBeforeTouchingTheApp(t *testing.T) {
	dir, f, _ := appTestSetup(t, 2026120301, "v2", nil)
	installedApp(t, dir, f, "v1", oldSum, 1)
	f.verifyErr = errors.New("designated requirement")
	m, err := runAppCLI(t, dir, f.system(t), "update", "--json")
	if err == nil || m["error"] != "app_signature_refused" {
		t.Fatalf("update = %v, %v", m, err)
	}
	if joinSteps(f.steps) != "verify" || readMarker(t, f.path()) != "v1" {
		t.Fatalf("steps %v; app touched", f.steps)
	}
	if entries, _ := os.ReadDir(f.root); len(entries) != 1 {
		t.Fatalf("staging left: %v", entries)
	}
	if readRecord(t, dir).SHA256 != oldSum {
		t.Fatal("record changed")
	}
}

func TestAppUpdateRollsBackWhenTheNewAppIsUnhealthy(t *testing.T) {
	dir, f, _ := appTestSetup(t, 2026120301, "v2", nil)
	installedApp(t, dir, f, "v1", oldSum, 1)
	f.healthy = false
	m, err := runAppCLI(t, dir, f.system(t), "update", "--json")
	if err == nil || m["error"] != "app_unhealthy_rolled_back" {
		t.Fatalf("update = %v, %v", m, err)
	}
	if readMarker(t, f.path()) != "v1" {
		t.Fatal("not rolled back")
	}
	if want := "verify quit start health quit start"; joinSteps(f.steps) != want {
		t.Fatalf("steps %q, want %q", joinSteps(f.steps), want)
	}
	if r := readRecord(t, dir); r.SHA256 != oldSum || r.Sequence != 1 {
		t.Fatalf("record of the failed release kept: %+v", r)
	}
}

func TestAppUpdateRefusedDuringAScreenSession(t *testing.T) {
	dir, f, _ := appTestSetup(t, 2026120301, "v2", nil)
	installedApp(t, dir, f, "v1", oldSum, 1)
	f.session = true
	m, err := runAppCLI(t, dir, f.system(t), "update", "--json")
	if err == nil || m["error"] != "screen_session_active" || len(f.steps) != 0 {
		t.Fatalf("update = %v, %v, steps %v", m, err, f.steps)
	}
}

func TestAppReleaseMetadataIsChecked(t *testing.T) {
	cases := map[string]func(*appTarget){
		"other kind":    func(tg *appTarget) { tg.Kind = "agent" },
		"no version":    func(tg *appTarget) { tg.Version = "" },
		"odd version":   func(tg *appTarget) { tg.Version = "latest" },
		"other bundle":  func(tg *appTarget) { tg.BundleID = "net.example.other" },
		"other api":     func(tg *appTarget) { tg.APIVersion = 2 },
		"bad team":      func(tg *appTarget) { tg.TeamID = "not a team" },
		"needs newer":   func(tg *appTarget) { tg.MinHook = 2099010101 },
		"zero sequence": func(tg *appTarget) { tg.Sequence = 0 },
	}
	for name, mut := range cases {
		dir, f, _ := appTestSetup(t, 2026120301, "v2", mut)
		m, err := runAppCLI(t, dir, f.system(t), "install", "--json")
		if err == nil || m["error"] == nil || len(f.steps) != 0 {
			t.Fatalf("%s: install = %v, %v, steps %v", name, m, err, f.steps)
		}
		if name == "needs newer" && m["error"] != "hook_too_old" {
			t.Fatalf("%s: %v", name, m)
		}
	}
	// minHook 0 (or at most this Hook) is fine.
	dir, f, _ := appTestSetup(t, 2026120301, "v2", func(tg *appTarget) { tg.MinHook = 0 })
	if m, err := runAppCLI(t, dir, f.system(t), "install", "--json"); err != nil {
		t.Fatalf("minHook 0: %v, %v", m, err)
	}
}

func TestAppUnzipRefusesPathsOutside(t *testing.T) {
	var b bytes.Buffer
	z := zip.NewWriter(&b)
	w, _ := z.Create("../escape.txt")
	w.Write([]byte("x"))
	z.Close()
	src := filepath.Join(privateTemp(t), "a.zip")
	os.WriteFile(src, b.Bytes(), 0600)
	dst := filepath.Join(privateTemp(t), "out")
	if err := unzipApp(src, dst); err == nil {
		t.Fatal("zip slip accepted")
	}
	if _, err := os.Stat(filepath.Join(filepath.Dir(dst), "escape.txt")); err == nil {
		t.Fatal("wrote outside")
	}
}

func joinSteps(s []string) string {
	out := ""
	for i, x := range s {
		if i > 0 {
			out += " "
		}
		out += x
	}
	return out
}

func TestAppCheckDownloadsNothing(t *testing.T) {
	dir, f, _ := appTestSetup(t, 2026120301, "v2", nil)
	installedApp(t, dir, f, "v1", oldSum, 2026113001)
	m, err := runAppCLI(t, dir, f.system(t), "check", "--json")
	if err != nil || m["installed"] != true || m["sequence"] != float64(2026113001) || m["available"] != float64(2026120301) ||
		m["availableVersion"] != "0.1.0+2" || m["updateAvailable"] != true {
		t.Fatalf("check = %v, %v", m, err)
	}
	if len(f.steps) != 0 {
		t.Fatalf("steps %v", f.steps)
	}
	if entries, _ := os.ReadDir(filepath.Join(dir, "updates", "targets")); len(entries) != 0 {
		t.Fatal("check downloaded the app")
	}
}

// The app that asked for the update is gone while it runs: the outcome is
// recorded, and `app status` reports it to the restarted app.
func TestAppStatusReportsTheLastResult(t *testing.T) {
	dir, f, _ := appTestSetup(t, 2026120301, "v2", nil)
	installedApp(t, dir, f, "v1", oldSum, 1)
	f.healthy = false
	runAppCLI(t, dir, f.system(t), "update", "--json")
	m, _ := runAppCLI(t, dir, f.system(t), "status", "--json")
	last, _ := m["last"].(map[string]any)
	if last["result"] != "rolled_back" || last["sequence"] != float64(2026120301) || last["code"] != "app_unhealthy_rolled_back" {
		t.Fatalf("last = %v", m["last"])
	}
	f.healthy = true
	runAppCLI(t, dir, f.system(t), "update", "--json")
	m, _ = runAppCLI(t, dir, f.system(t), "status", "--json")
	if last, _ = m["last"].(map[string]any); last["result"] != "updated" || last["sequence"] != float64(2026120301) || last["version"] != "0.1.0+2" {
		t.Fatalf("last = %v", m["last"])
	}
}

// When the app does not say its version, status falls back to the version
// the CLI recorded at install.
func TestAppStatusFallsBackToTheRecordedVersion(t *testing.T) {
	dir, f, _ := appTestSetup(t, 2026120301, "v2", nil)
	f.version = ""
	installedApp(t, dir, f, "v1", oldSum, 2026113001)
	m, _ := runAppCLI(t, dir, f.system(t), "status", "--json")
	if m["version"] != "0.1.0+1" {
		t.Fatalf("status = %v", m)
	}
	// Installed by hand: nothing to fall back to.
	os.Remove(filepath.Join(dir, "updates", appRecordName))
	m, _ = runAppCLI(t, dir, f.system(t), "status", "--json")
	if m["version"] != "" {
		t.Fatalf("status = %v", m)
	}
}
