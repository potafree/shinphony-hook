"""Tests for run_screen_e2e.py: the evaluator and orchestrator of the
end-to-end target's work folder (ready.json, events.jsonl, typed.txt,
status.json) and of screen_e2e_probe's JSON line. No host, no display, no
network: the probe is a mock."""
import json
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import run_screen_e2e as e2e  # noqa: E402

SWATCHES = ["#ff0000", "#00ff00", "#0000ff", "#ffffff", "#000000", "#808080"]
TEXTS = ["Hello, world 123", "你好，世界", "😀🎉", "👨‍👩‍👧‍👦"]


def ready(w=1280, h=720):
    sw = [{"rgb": c, "rect": [100 + 100 * i, 120, 96, 96]} for i, c in enumerate(SWATCHES)]
    return {
        "v": 1, "pid": 1, "mode": "windowed", "displayW": w, "displayH": h, "scale": 1,
        "windowRect": [0, 0, w, h],
        "targets": {"tl": [40, 40], "tr": [w - 41, 40], "bl": [40, h - 41], "br": [w - 41, h - 41],
                    "center": [w / 2, h / 2]},
        "dragFrom": [w * 0.25, h * 0.8], "dragTo": [w * 0.75, h * 0.8], "textBox": [w / 2, h * 0.65],
        "swatches": sw,
    }


def click(t, x, y, btn=1):
    return {"tUs": t, "kind": "click", "btn": btn, "x": x, "y": y}


def good_events(r):
    ev = [click(10 + i, *r["targets"][k]) for i, k in enumerate(["tl", "tr", "bl", "br", "center"])]
    ev.append({"tUs": 100, "kind": "dragEnd", "btn": 1, "from": r["dragFrom"], "to": r["dragTo"], "steps": 20})
    ev.append({"tUs": 200, "kind": "key", "sym": "a", "stuckMods": []})
    ev.append({"tUs": 300, "kind": "text", "text": "".join(TEXTS)})
    ev.append({"tUs": 400, "kind": "clipboard", "text": "from host"})
    return ev


def probe_ok(**kw):
    r = {"ok": True, "step": "", "port": 47310, "connectMs": 4.0, "welcomeMs": 20.0, "firstFrameMs": 60.0,
         "width": 1920, "height": 1080, "codec": 1, "frames": 600, "keyframes": 3, "fps": 59.6,
         "gapsOver100Ms": 0, "gapsOver500Ms": 0, "clock": "shared",
         "captureToArrivedMs": {"count": 600, "p50": 12.0, "p95": 18.0, "max": 30.0},
         "regions": [{"askedMs": 1000, "regionMs": 120.0, "keyframeMs": 400.0},
                     {"askedMs": 2000, "regionMs": 100.0, "keyframeMs": 300.0}],
         "clipboard": {"sent": True, "hostMessages": 1}, "bye": 0}
    r.update(kw)
    return r


def solid(w, h, rgb):
    return bytes(rgb) * (w * h)


class Checks(unittest.TestCase):
    def test_clicks_within_two_points_pass(self):
        r = ready()
        ev = [click(1, x + 1.5, y - 1.0) for x, y in r["targets"].values()]
        c = e2e.check_clicks(ev, r)
        self.assertEqual(c["status"], "pass", c)

    def test_click_off_by_more_than_two_points_fails(self):
        r = ready()
        ev = [click(1, x, y) for x, y in r["targets"].values()]
        ev[4] = click(5, r["targets"]["center"][0] + 3, r["targets"]["center"][1])
        c = e2e.check_clicks(ev, r)
        self.assertEqual(c["status"], "fail")
        self.assertIn("center", c["detail"])

    def test_missing_click_fails(self):
        r = ready()
        c = e2e.check_clicks([click(1, *r["targets"]["tl"])], r)
        self.assertEqual(c["status"], "fail")

    def test_drag_endpoints(self):
        r = ready()
        good = {"kind": "dragEnd", "from": [r["dragFrom"][0] + 1, r["dragFrom"][1]], "to": r["dragTo"], "steps": 9}
        self.assertEqual(e2e.check_drag([good], r)["status"], "pass")
        bad = dict(good, to=[r["dragTo"][0] + 5, r["dragTo"][1]])
        self.assertEqual(e2e.check_drag([bad], r)["status"], "fail")
        self.assertEqual(e2e.check_drag([], r)["status"], "fail")

    def test_text_matches_ascii_cjk_emoji_zwj_exactly(self):
        c = e2e.check_text("".join(TEXTS), TEXTS)
        self.assertEqual(c["status"], "pass", c)

    def test_text_mismatch_reports_first_difference(self):
        c = e2e.check_text("Hello, world 123你好，世界😀", TEXTS)
        self.assertEqual(c["status"], "fail")
        self.assertIn("differ", c["detail"])

    def test_zwj_dropped_is_a_failure(self):
        got = "".join(TEXTS).replace("‍", "")
        self.assertEqual(e2e.check_text(got, TEXTS)["status"], "fail")

    def test_stuck_modifiers(self):
        ok = e2e.check_stuck_modifiers([{"kind": "key", "sym": "a", "stuckMods": []}], {"heldModifiers": []})
        self.assertEqual(ok["status"], "pass")
        bad = e2e.check_stuck_modifiers([{"kind": "key", "sym": "a", "stuckMods": []}], {"heldModifiers": ["Shift_L"]})
        self.assertEqual(bad["status"], "fail")
        # A modifier held while the key came is fine; one still held at the end is not.
        mid = e2e.check_stuck_modifiers([{"kind": "key", "sym": "c", "stuckMods": ["Control_L"]}], {"heldModifiers": []})
        self.assertEqual(mid["status"], "pass")

    def test_clipboard_round_trip(self):
        ev = [{"kind": "clipboard", "text": "x"}, {"kind": "clipboard", "text": "héllo 😀"}]
        self.assertEqual(e2e.check_clipboard(ev, "héllo 😀")["status"], "pass")
        self.assertEqual(e2e.check_clipboard(ev[:1], "héllo 😀")["status"], "fail")

    def test_swatches_exact_and_wrong_colour(self):
        r = ready()
        w, h = 1280, 720
        buf = bytearray(solid(w, h, (30, 30, 40)))
        for s in r["swatches"]:
            rgb = int(s["rgb"][1:], 16)
            col = bytes([rgb >> 16, (rgb >> 8) & 255, rgb & 255])
            x0, y0, sw, sh = s["rect"]
            for y in range(y0, y0 + sh):
                buf[(y * w + x0) * 3:(y * w + x0 + sw) * 3] = col * sw
        self.assertEqual(e2e.check_swatches_rgb(bytes(buf), w, h, r)["status"], "pass")
        x0, y0, sw, sh = r["swatches"][0]["rect"]
        for y in range(y0, y0 + sh):
            buf[(y * w + x0) * 3:(y * w + x0 + sw) * 3] = bytes([0, 0, 0]) * sw
        c = e2e.check_swatches_rgb(bytes(buf), w, h, r)
        self.assertEqual(c["status"], "fail")
        self.assertIn("#ff0000", c["detail"])

    def test_swatches_follow_a_scaled_picture(self):
        r = ready()
        w, h = 640, 360  # half of the display
        buf = bytearray(solid(w, h, (30, 30, 40)))
        for s in r["swatches"]:
            rgb = int(s["rgb"][1:], 16)
            col = bytes([rgb >> 16, (rgb >> 8) & 255, rgb & 255])
            x0, y0, sw, sh = [v // 2 for v in s["rect"]]
            for y in range(y0, y0 + sh):
                buf[(y * w + x0) * 3:(y * w + x0 + sw) * 3] = col * sw
        self.assertEqual(e2e.check_swatches_rgb(bytes(buf), w, h, r)["status"], "pass")

    def test_steady_capture_thresholds(self):
        self.assertEqual(e2e.check_steady_capture(probe_ok())["status"], "pass")
        self.assertEqual(e2e.check_steady_capture(probe_ok(fps=41.0))["status"], "fail")
        self.assertEqual(e2e.check_steady_capture(probe_ok(gapsOver500Ms=1))["status"], "fail")
        self.assertEqual(e2e.check_steady_capture(probe_ok(frames=0))["status"], "fail")

    def test_connect_check(self):
        self.assertEqual(e2e.check_connect(probe_ok())["status"], "pass")
        c = e2e.check_connect({"ok": False, "step": "connect"})
        self.assertEqual(c["status"], "fail")
        self.assertIn("connect", c["detail"])

    def test_region_and_refine(self):
        self.assertEqual(e2e.check_region(probe_ok())["status"], "pass")
        slow = probe_ok(regions=[{"regionMs": 900.0, "keyframeMs": 400.0}, {"regionMs": 100.0, "keyframeMs": 300.0}])
        self.assertEqual(e2e.check_region(slow)["status"], "fail")
        self.assertEqual(e2e.check_region(probe_ok(regions=[]))["status"], "fail")


class Loading(unittest.TestCase):
    def test_load_ready_reads_the_contract(self):
        with tempfile.TemporaryDirectory() as d:
            with open(os.path.join(d, "ready.json"), "w") as f:
                json.dump(ready(), f)
            r = e2e.load_ready(d)
            self.assertEqual(len(r["swatches"]), 6)
            self.assertEqual([s["rgb"] for s in r["swatches"]], SWATCHES)

    def test_load_ready_rejects_a_bad_file(self):
        with tempfile.TemporaryDirectory() as d:
            with self.assertRaises(e2e.E2EError):
                e2e.load_ready(d)  # missing
            with open(os.path.join(d, "ready.json"), "w") as f:
                f.write('{"v":2}')
            with self.assertRaises(e2e.E2EError):
                e2e.load_ready(d)

    def test_lost_marker_is_seen(self):
        with tempfile.TemporaryDirectory() as d:
            self.assertFalse(e2e.focus_lost(d))
            open(os.path.join(d, "lost"), "w").close()
            self.assertTrue(e2e.focus_lost(d))

    def test_read_events_skips_a_torn_last_line(self):
        with tempfile.TemporaryDirectory() as d:
            with open(os.path.join(d, "events.jsonl"), "w", encoding="utf-8") as f:
                f.write(json.dumps(click(1, 2, 3)) + "\n" + '{"tUs":2,"kind":"cl')
            self.assertEqual(len(e2e.read_events(d)), 1)


def write_dir(d, r, events, status=None):
    with open(os.path.join(d, "ready.json"), "w") as f:
        json.dump(r, f)
    with open(os.path.join(d, "events.jsonl"), "w", encoding="utf-8") as f:
        for e in events:
            f.write(json.dumps(e, ensure_ascii=False) + "\n")
    typed = ""
    for e in events:
        if e["kind"] == "text":
            typed = e["text"]
    with open(os.path.join(d, "typed.txt"), "w", encoding="utf-8") as f:
        f.write(typed)
    with open(os.path.join(d, "status.json"), "w") as f:
        json.dump(status or {"v": 1, "heldModifiers": [], "frames": 600}, f)


class MockProbe:
    """Plays screen_e2e_probe: answers each run with a canned JSON line."""

    def __init__(self, result, supports_input=True):
        self.result = result
        self.supports_input = supports_input
        self.calls = []

    def __call__(self, args):
        self.calls.append(list(args))
        return self.result

    def supports(self, flag):
        return self.supports_input or flag not in ("--click-at", "--drag-at", "--type-at")


class Orchestrate(unittest.TestCase):
    def run_it(self, probe, events=None, status=None, ready_info=None, **kw):
        with tempfile.TemporaryDirectory() as d:
            r = ready_info or ready()
            write_dir(d, r, good_events(r) if events is None else events, status)
            return e2e.evaluate_run(d, probe, texts=TEXTS, clipboard_text="from host", **kw)

    def test_all_pass(self):
        rep = self.run_it(MockProbe(probe_ok()))
        self.assertTrue(rep["ok"], json.dumps(rep, indent=1, ensure_ascii=False))
        self.assertEqual(rep["summary"]["fail"], 0)
        names = [c["name"] for c in rep["checks"]]
        for n in ["connect", "steady_capture", "region_refine", "clicks", "drag", "text", "stuck_modifiers", "clipboard"]:
            self.assertIn(n, names)

    def test_one_failure_fails_the_report_and_the_exit_code(self):
        ev = [e for e in good_events(ready()) if e["kind"] != "dragEnd"]
        rep = self.run_it(MockProbe(probe_ok()), events=ev)
        self.assertFalse(rep["ok"])
        self.assertEqual(rep["summary"]["fail"], 1)
        self.assertEqual(e2e.exit_code(rep), 1)
        self.assertEqual(e2e.exit_code(self.run_it(MockProbe(probe_ok()))), 0)

    def test_slow_video_fails_only_the_capture_check(self):
        rep = self.run_it(MockProbe(probe_ok(fps=30.0)))
        failed = [c["name"] for c in rep["checks"] if c["status"] == "fail"]
        self.assertEqual(failed, ["steady_capture"])

    def test_a_probe_without_input_skips_input_driving_and_says_why(self):
        rep = self.run_it(MockProbe(probe_ok(), supports_input=False),
                          events=[{"tUs": 1, "kind": "clipboard", "text": "from host"}], drive_input=True)
        by = {c["name"]: c for c in rep["checks"]}
        self.assertEqual(by["clicks"]["status"], "skip")
        self.assertIn("probe", by["clicks"]["detail"])
        self.assertTrue(rep["ok"])

    def test_focus_lost_aborts_input_checks(self):
        with tempfile.TemporaryDirectory() as d:
            r = ready()
            write_dir(d, r, good_events(r))
            open(os.path.join(d, "lost"), "w").close()
            rep = e2e.evaluate_run(d, MockProbe(probe_ok()), texts=TEXTS, clipboard_text="from host")
            self.assertFalse(rep["ok"])
            self.assertEqual({c["name"]: c["status"] for c in rep["checks"]}["focus"], "fail")

    def test_probe_commands(self):
        args = e2e.probe_args(port=4000, token_file="/t", seconds=10, region=(0, 0, 640, 360))
        self.assertEqual(args[args.index("--port") + 1], "4000")
        self.assertIn("--token-file", args)
        self.assertIn("--region-at", args)
        self.assertNotIn("--token", args)  # a token never goes on a command line

    def test_report_is_json(self):
        rep = self.run_it(MockProbe(probe_ok()))
        again = json.loads(json.dumps(rep, ensure_ascii=False))
        self.assertEqual(again["v"], 1)


if __name__ == "__main__":
    unittest.main()
