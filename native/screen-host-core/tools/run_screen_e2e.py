#!/usr/bin/env python3
"""Layer 2 end-to-end evaluator and orchestrator for the screen hosts.

The same script judges macOS, Windows and Linux: it reads what an end-to-end
target window (native/screen-host-*/ e2e_target) wrote to its work folder
(ready.json, events.jsonl, typed.txt, status.json, lost), drives
screen_e2e_probe (an engine C client) against a running host, and writes one
JSON report of pass / fail / skip checks. Python 3 standard library only.

  run_screen_e2e.py --work-dir DIR --probe PATH --port N --token-file FILE
                    [--seconds S] [--report FILE] [--drive-input]

Exit status: 0 every check passed or was skipped, 1 a check failed, 2 usage.
The token is read by the probe from a file, never put on a command line.

A check is "skip" (never silently "pass") when it cannot run: the probe has no
input injection, or no decoder (ffmpeg) is there to read the swatch colours.
"""
import argparse
import json
import math
import os
import shutil
import subprocess
import sys
import time

REPORT_VERSION = 1
CLICK_TOLERANCE = 2.0  # points
SWATCH_TOLERANCE = 12  # per colour channel (limited-range YUV round trip)
DEFAULT_TEXTS = ["Hello, world 123", "你好，世界", "😀🎉", "👨‍👩‍👧‍👦"]
DEFAULT_CLIPBOARD = "clipboard ✓ 你好 😀"
TARGET_ORDER = ["tl", "tr", "bl", "br", "center"]
SWATCH_COLOURS = ["#ff0000", "#00ff00", "#0000ff", "#ffffff", "#000000", "#808080"]
INPUT_FLAGS = ("--click-at", "--drag-at", "--type-at")


class E2EError(Exception):
    """The target's files are missing or not what the contract says."""


def _check(name, ok, detail="", **metrics):
    c = {"name": name, "status": "pass" if ok else "fail", "detail": detail}
    if metrics:
        c["metrics"] = metrics
    return c


def _skip(name, why):
    return {"name": name, "status": "skip", "detail": why}


# --- the target's files -------------------------------------------------


def _read_json(path):
    try:
        with open(path, "r", encoding="utf-8") as f:
            return json.load(f)
    except (OSError, ValueError) as e:
        raise E2EError("%s: %s" % (os.path.basename(path), e))


def load_ready(work_dir, timeout=0.0):
    """ready.json, waiting up to `timeout` seconds for the target to write it."""
    path = os.path.join(work_dir, "ready.json")
    deadline = time.monotonic() + timeout
    while not os.path.exists(path) and time.monotonic() < deadline:
        time.sleep(0.1)
    r = _read_json(path)
    if r.get("v") != 1:
        raise E2EError("ready.json: unsupported version %r" % (r.get("v"),))
    for key in ("windowRect", "targets", "dragFrom", "dragTo", "swatches", "displayW", "displayH"):
        if key not in r:
            raise E2EError("ready.json: missing %s" % key)
    return r


def focus_lost(work_dir):
    return os.path.exists(os.path.join(work_dir, "lost"))


def read_events(work_dir):
    """events.jsonl; a half-written last line is left out."""
    out = []
    try:
        with open(os.path.join(work_dir, "events.jsonl"), "r", encoding="utf-8") as f:
            for line in f:
                try:
                    out.append(json.loads(line))
                except ValueError:
                    continue
    except OSError:
        pass
    return out


def read_status(work_dir):
    try:
        return _read_json(os.path.join(work_dir, "status.json"))
    except E2EError:
        return {}


def read_typed(work_dir):
    try:
        with open(os.path.join(work_dir, "typed.txt"), "r", encoding="utf-8", newline="") as f:
            return f.read()
    except OSError:
        return ""


# --- input checks (the target's records against what was sent) ----------


def _near(a, b, tol):
    return math.hypot(a[0] - b[0], a[1] - b[1]) <= tol


def check_clicks(events, ready, tol=CLICK_TOLERANCE):
    clicks = [(e["x"], e["y"]) for e in events if e.get("kind") == "click"]
    bad = []
    worst = 0.0
    for name in TARGET_ORDER:
        t = ready["targets"][name]
        best = min((math.hypot(c[0] - t[0], c[1] - t[1]) for c in clicks), default=None)
        if best is None or best > tol:
            bad.append("%s (%s)" % (name, "no click" if best is None else "%.2f pt off" % best))
        else:
            worst = max(worst, best)
    if bad:
        return _check("clicks", False, "missed within %.1f pt: %s" % (tol, ", ".join(bad)))
    return _check("clicks", True, "%d targets within %.1f pt" % (len(TARGET_ORDER), tol), worstPt=round(worst, 2))


def check_drag(events, ready, tol=CLICK_TOLERANCE):
    drags = [e for e in events if e.get("kind") == "dragEnd"]
    for d in drags:
        if _near(d["from"], ready["dragFrom"], tol) and _near(d["to"], ready["dragTo"], tol):
            return _check("drag", True, "from and to within %.1f pt, %d steps" % (tol, d.get("steps", 0)))
    if not drags:
        return _check("drag", False, "no dragEnd event")
    d = drags[-1]
    return _check("drag", False, "last drag %s -> %s, wanted %s -> %s (±%.1f pt)" % (
        d["from"], d["to"], ready["dragFrom"], ready["dragTo"], tol))


def check_text(typed, texts):
    want = "".join(texts)
    if typed == want:
        return _check("text", True, "%d characters (ASCII, CJK, emoji, ZWJ) match byte for byte" % len(want),
                      codepoints=len(want))
    n = next((i for i, (a, b) in enumerate(zip(typed, want)) if a != b), min(len(typed), len(want)))
    got = "U+%04X" % ord(typed[n]) if n < len(typed) else "end"
    exp = "U+%04X" % ord(want[n]) if n < len(want) else "end"
    return _check("text", False, "texts differ at code point %d: got %s, expected %s (got %d, expected %d code points)" % (
        n, got, exp, len(typed), len(want)))


def check_stuck_modifiers(events, status):
    held = status.get("heldModifiers", [])
    if held:
        return _check("stuck_modifiers", False, "still held at the end: %s" % ", ".join(held))
    keys = sum(1 for e in events if e.get("kind") == "key")
    return _check("stuck_modifiers", True, "no modifier held after %d key events" % keys)


def check_clipboard(events, expected):
    seen = [e["text"] for e in events if e.get("kind") == "clipboard"]
    if expected in seen:
        return _check("clipboard", True, "the host's clipboard text reached the target unchanged")
    return _check("clipboard", False, "expected %r, target saw %r" % (expected, seen[-1] if seen else None))


# --- pictures -----------------------------------------------------------


def check_swatches_rgb(rgb, width, height, ready, tol=SWATCH_TOLERANCE):
    """`rgb`: width*height*3 bytes of one decoded frame."""
    if len(rgb) < width * height * 3 or width <= 0 or height <= 0:
        return _check("swatch_rgb", False, "the frame is %d bytes, not %dx%d" % (len(rgb), width, height))
    ox, oy = ready["windowRect"][0], ready["windowRect"][1]
    sx = width / float(ready["displayW"])
    sy = height / float(ready["displayH"])
    bad = []
    worst = 0
    for s in ready["swatches"]:
        x, y, w, h = s["rect"]
        x0 = int((ox + x + w * 0.25) * sx)
        x1 = max(x0 + 1, int((ox + x + w * 0.75) * sx))
        y0 = int((oy + y + h * 0.25) * sy)
        y1 = max(y0 + 1, int((oy + y + h * 0.75) * sy))
        if x1 > width or y1 > height:
            bad.append("%s (outside the picture)" % s["rgb"])
            continue
        sums = [0, 0, 0]
        n = 0
        for yy in range(y0, y1):
            for xx in range(x0, x1):
                i = (yy * width + xx) * 3
                sums[0] += rgb[i]
                sums[1] += rgb[i + 1]
                sums[2] += rgb[i + 2]
                n += 1
        mean = [v / n for v in sums]
        want = [int(s["rgb"][1:3], 16), int(s["rgb"][3:5], 16), int(s["rgb"][5:7], 16)]
        err = max(abs(m - w_) for m, w_ in zip(mean, want))
        worst = max(worst, err)
        if err > tol:
            bad.append("%s (got %s)" % (s["rgb"], "#%02x%02x%02x" % tuple(int(round(m)) for m in mean)))
    if bad:
        return _check("swatch_rgb", False, "off by more than %d: %s" % (tol, ", ".join(bad)))
    return _check("swatch_rgb", True, "%d swatches within %d per channel" % (len(ready["swatches"]), tol),
                  worstError=round(worst, 1))


def decode_frame_ffmpeg(dump_path, ffmpeg, width, height, frame_index=30):
    """One frame of an Annex B dump as RGB24, or None. ffmpeg is a test aid
    found on the PATH; it is never shipped or linked."""
    try:
        p = subprocess.run(
            [ffmpeg, "-v", "error", "-i", dump_path, "-vf", "select=eq(n\\,%d)" % frame_index, "-vframes", "1",
             "-f", "rawvideo", "-pix_fmt", "rgb24", "-"],
            capture_output=True, timeout=60)
    except (OSError, subprocess.SubprocessError):
        return None
    if p.returncode != 0 or len(p.stdout) < width * height * 3:
        return None
    return p.stdout


# --- the probe's results ------------------------------------------------


def check_connect(result):
    if not result.get("ok"):
        return _check("connect", False, "probe failed at step %r%s" % (
            result.get("step", "?"), ": " + result["byeDetail"] if result.get("byeDetail") else ""))
    if result.get("welcomeMs", -1) < 0 or result.get("width", 0) <= 0:
        return _check("connect", False, "no Welcome or no picture size")
    return _check("connect", True, "welcome in %.0f ms, %dx%d" % (result["welcomeMs"], result["width"], result["height"]),
                  connectMs=result.get("connectMs"), welcomeMs=result["welcomeMs"], firstFrameMs=result.get("firstFrameMs"))


def check_steady_capture(result, min_fps=58.0, max_stalls_500ms=0):
    fps = result.get("fps", 0)
    frames = result.get("frames", 0)
    stalls = result.get("gapsOver500Ms", 0)
    c2a = result.get("captureToArrivedMs", {})
    problems = []
    if frames <= 0:
        problems.append("no frames")
    if fps < min_fps:
        problems.append("%.1f fps < %.1f" % (fps, min_fps))
    if stalls > max_stalls_500ms:
        problems.append("%d stalls > 500 ms" % stalls)
    metrics = dict(fps=fps, frames=frames, stalls500=stalls, gaps100=result.get("gapsOver100Ms"),
                   captureToArrivedP50=c2a.get("p50"), captureToArrivedP95=c2a.get("p95"), clock=result.get("clock"))
    if problems:
        return _check("steady_capture", False, "; ".join(problems), **metrics)
    return _check("steady_capture", True, "%.1f fps, %d frames, no stall over 500 ms" % (fps, frames), **metrics)


def check_region(result, max_region_ms=350.0, max_refine_ms=1200.0, max_clear_ms=350.0):
    regions = result.get("regions", [])
    if not regions:
        return _check("region_refine", False, "no region result")
    r = regions[0]
    problems = []
    if not 0 <= r.get("regionMs", -1) <= max_region_ms:
        problems.append("Region came in %s ms (limit %.0f)" % (r.get("regionMs"), max_region_ms))
    if not 0 <= r.get("keyframeMs", -1) <= max_refine_ms:
        problems.append("Refine keyframe in %s ms (limit %.0f)" % (r.get("keyframeMs"), max_refine_ms))
    if len(regions) > 1 and not 0 <= regions[1].get("regionMs", -1) <= max_clear_ms:
        problems.append("clear in %s ms (limit %.0f)" % (regions[1].get("regionMs"), max_clear_ms))
    metrics = dict(regionMs=r.get("regionMs"), refineMs=r.get("keyframeMs"),
                   clearMs=regions[1].get("regionMs") if len(regions) > 1 else None)
    if problems:
        return _check("region_refine", False, "; ".join(problems), **metrics)
    return _check("region_refine", True, "region %.0f ms, refine %.0f ms" % (r["regionMs"], r["keyframeMs"]), **metrics)


# --- the probe ----------------------------------------------------------


def probe_args(port, token_file, seconds=10, host="127.0.0.1", region=None, clipboard=None, dump=None,
               max_size=None, fps=60, extra=()):
    """screen_e2e_probe's arguments. The token is only ever a file."""
    a = ["--host", host, "--port", str(port), "--token-file", token_file, "--seconds", str(seconds)]
    if fps:
        a += ["--fps", str(fps)]
    if max_size:
        a += ["--max", "%dx%d" % max_size]
    if region:
        a += ["--region-at", "1", "%d,%d,%d,%d" % tuple(region), "--region-at", "3", "0,0,0,0"]
    if clipboard is not None:
        a += ["--clipboard-at", "2", clipboard]
    if dump:
        a += ["--dump", dump]
    return a + list(extra)


class ProbeRunner:
    """Runs the real screen_e2e_probe and reads its one JSON line."""

    def __init__(self, path):
        self.path = path
        self._help = None

    def __call__(self, args):
        seconds = 10.0
        if "--seconds" in args:
            seconds = float(args[args.index("--seconds") + 1])
        try:
            p = subprocess.run([self.path] + list(args), capture_output=True, text=True, timeout=seconds + 30)
        except (OSError, subprocess.SubprocessError) as e:
            return {"ok": False, "step": "spawn", "byeDetail": str(e)}
        for line in reversed(p.stdout.splitlines()):
            try:
                return json.loads(line)
            except ValueError:
                continue
        return {"ok": False, "step": "output", "byeDetail": "no JSON line (exit %d)" % p.returncode}

    def supports(self, flag):
        if self._help is None:
            try:
                p = subprocess.run([self.path, "--help"], capture_output=True, text=True, timeout=10)
                self._help = p.stdout + p.stderr
            except (OSError, subprocess.SubprocessError):
                self._help = ""
        return flag in self._help


def _supports(probe, flag):
    f = getattr(probe, "supports", None)
    return bool(f(flag)) if f else False


# --- the run ------------------------------------------------------------


def _summary(checks):
    s = {"pass": 0, "fail": 0, "skip": 0}
    for c in checks:
        s[c["status"]] += 1
    return s


def exit_code(report):
    return 0 if report["ok"] else 1


def _input_args(ready, texts):
    """The probe's input steps: a click on each target, the drag, a click in
    the text field, then the texts. Coordinates are the screen's."""
    ox, oy = ready["windowRect"][0], ready["windowRect"][1]
    a = []
    for i, name in enumerate(TARGET_ORDER):
        x, y = ready["targets"][name]
        a += ["--click-at", "%.1f" % (1 + i * 0.3), "%d,%d" % (ox + x, oy + y)]
    (fx, fy), (tx, ty) = ready["dragFrom"], ready["dragTo"]
    a += ["--drag-at", "3", "%d,%d,%d,%d" % (ox + fx, oy + fy, ox + tx, oy + ty)]
    bx, by = ready["textBox"]
    a += ["--click-at", "4", "%d,%d" % (ox + bx, oy + by)]
    for i, t in enumerate(texts):
        a += ["--type-at", "%.1f" % (5 + i * 0.5), t]
    return a


def evaluate_run(work_dir, probe, texts=None, clipboard_text=DEFAULT_CLIPBOARD, drive_input=False, port=0,
                 token_file="", seconds=10, decoder=None, min_fps=58.0, ready_timeout=0.0, host="127.0.0.1"):
    """Runs the probe against a host that shows the target and judges everything.

    drive_input: ask the probe to inject the clicks, drag and text itself. When
    it cannot, those checks are skipped with the reason; otherwise the target's
    records are judged as they are (something else drove the host).
    decoder(dump_path, width, height) -> RGB24 bytes or None: for the swatches.
    """
    texts = DEFAULT_TEXTS if texts is None else texts
    checks = []
    try:
        ready = load_ready(work_dir, ready_timeout)
    except E2EError as e:
        checks.append(_check("target_ready", False, str(e)))
        return _report(checks, {})
    checks.append(_check("target_ready", True, "%s, display %dx%d scale %s, %d swatches" % (
        ready.get("mode", "?"), ready["displayW"], ready["displayH"], ready.get("scale"), len(ready["swatches"]))))
    if [s["rgb"] for s in ready["swatches"]] != SWATCH_COLOURS:
        checks.append(_check("swatch_set", False, "swatches are not the six agreed colours"))

    # Steady video, with the host's clipboard set from the client at 2 s.
    dump = os.path.join(work_dir, "steady.h264") if decoder else None
    steady = probe(probe_args(port, token_file, seconds, host=host, clipboard=clipboard_text, dump=dump))
    checks.append(check_connect(steady))
    checks.append(check_steady_capture(steady, min_fps=min_fps))

    # Swatch colours from a decoded frame.
    if decoder is None:
        checks.append(_skip("swatch_rgb", "no decoder (ffmpeg) available to read the frame"))
    else:
        rgb = decoder(dump, steady.get("width", 0), steady.get("height", 0)) if steady.get("ok") else None
        if rgb is None:
            checks.append(_check("swatch_rgb", False, "the dump could not be decoded"))
        else:
            checks.append(check_swatches_rgb(rgb, steady["width"], steady["height"], ready))

    # Region zoom, refine and clear: the centre half of the picture.
    w, h = steady.get("width", 0), steady.get("height", 0)
    region = probe(probe_args(port, token_file, 5, host=host, region=(w // 4, h // 4, w // 2, h // 2)))
    checks.append(check_region(region))

    # Input.
    input_skipped = False
    if drive_input:
        missing = [f for f in INPUT_FLAGS if not _supports(probe, f)]
        if missing:
            input_skipped = True
            why = "the probe has no input injection (%s)" % ", ".join(missing)
            for n in ("clicks", "drag", "text"):
                checks.append(_skip(n, why))
        else:
            probe(probe_args(port, token_file, 9, host=host, extra=_input_args(ready, texts)))
    events = read_events(work_dir)
    status = read_status(work_dir)
    lost = focus_lost(work_dir)
    checks.append(_check("focus", not lost, "the target lost the focus: input checks are void" if lost
                         else "the target kept the focus"))
    if not input_skipped:
        checks.append(check_clicks(events, ready))
        checks.append(check_drag(events, ready))
        checks.append(check_text(read_typed(work_dir) or status.get("typed", ""), texts))
    checks.append(check_stuck_modifiers(events, status))
    checks.append(check_clipboard(events, clipboard_text))
    return _report(checks, {"steady": steady, "region": region})


def _report(checks, probe_results):
    s = _summary(checks)
    return {"v": REPORT_VERSION, "ok": s["fail"] == 0, "summary": s, "checks": checks, "probe": probe_results}


def main(argv=None):
    ap = argparse.ArgumentParser(description="Layer 2 end-to-end evaluator for the screen hosts")
    ap.add_argument("--work-dir", required=True)
    ap.add_argument("--probe", required=True, help="path to screen_e2e_probe")
    ap.add_argument("--port", type=int, required=True)
    ap.add_argument("--token-file", required=True)
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--seconds", type=float, default=10)
    ap.add_argument("--min-fps", type=float, default=58.0)
    ap.add_argument("--report", help="also write the report to this file")
    ap.add_argument("--drive-input", action="store_true", help="have the probe inject the input")
    ap.add_argument("--text", action="append", help="text to type (repeatable); default ASCII, CJK, emoji, ZWJ")
    ap.add_argument("--clipboard-text", default=DEFAULT_CLIPBOARD)
    ap.add_argument("--ready-timeout", type=float, default=30)
    ap.add_argument("--ffmpeg", default=shutil.which("ffmpeg") or "")
    try:
        a = ap.parse_args(argv)
    except SystemExit as e:
        return 2 if e.code else 0
    decoder = None
    if a.ffmpeg:
        decoder = lambda dump, w, h: decode_frame_ffmpeg(dump, a.ffmpeg, w, h)  # noqa: E731
    report = evaluate_run(a.work_dir, ProbeRunner(a.probe), texts=a.text, clipboard_text=a.clipboard_text,
                          drive_input=a.drive_input, port=a.port, token_file=a.token_file, seconds=a.seconds,
                          decoder=decoder, min_fps=a.min_fps, ready_timeout=a.ready_timeout, host=a.host)
    text = json.dumps(report, ensure_ascii=False, indent=1)
    if a.report:
        with open(a.report, "w", encoding="utf-8") as f:
            f.write(text + "\n")
    print(text)
    return exit_code(report)


if __name__ == "__main__":
    sys.exit(main())
