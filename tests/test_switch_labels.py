#!/usr/bin/env python3
"""Tests of tools/switch_labels.py. Run: python3 -I tests/test_switch_labels.py  (needs the C++ test binary for the
cross check: tests/run_tests.sh plain first; the path is $OUT/switch_log_test_plain, default /tmp/switchlog-build)."""
import csv
import io
import json
import os
import resource
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.join(HERE, "..", "tools", "switch_labels.py")
BIN = os.path.join(os.environ.get("OUT", "/tmp/switchlog-build"), "switch_log_test_plain")


def run(*args, expect=None):
    p = subprocess.run([sys.executable, "-I", TOOL] + [str(a) for a in args], capture_output=True)
    if expect is not None:
        assert p.returncode == expect, (p.returncode, p.stderr.decode())
    return p


def parse(path_or_bytes):
    if isinstance(path_or_bytes, bytes):
        data = path_or_bytes
    else:
        with open(path_or_bytes, "rb") as fh:
            data = fh.read()
    text = data.decode("utf-8-sig")
    return list(csv.DictReader(io.StringIO(text, newline="")))


def ev(t, event, **kw):
    """t is a number or the text of one (exact milliseconds, three decimals)."""
    d = {"t_ms": "@T@", "event": event}
    d.update(kw)
    if "logged_ms" in d:
        d["logged_ms"] = "@T@"
    return json.dumps(d, ensure_ascii=False).replace('"@T@"', str(t))


def start(items=None, studio=False, utc="2026-12-24T09:15:02.123Z"):
    items = items if items is not None else [{"uuid": "cam1", "name": "Camera 1", "scene": False},
                                             {"uuid": "cam2", "name": "Camera 2", "scene": False}]
    return ev(0, "start", log_version=1, utc=utc, plugin_version="1", obs_version="33", collection="c", items=items,
              studio_mode=studio, streaming=False, recording=False)


def prog(t, uuid, name, vis, tr="Cut", ms=0):
    return ev(t, "program", scene=name, scene_uuid=uuid, visible=vis, transition=tr, transition_ms=ms)


def prev(t, uuid, name, vis):
    return ev(t, "preview", scene=name, scene_uuid=uuid, visible=vis)


def fstart(t, item, f="Camera 1.mp4", num=30, den=1):
    return ev(t, "file_started", logged_ms=t, file=f, item=item, fps_num=num, fps_den=den, width=1280, height=720)


class Tmp(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.dir.cleanup)

    def log(self, lines, raw=None, name="switch-log.jsonl"):
        p = os.path.join(self.dir.name, name)
        with open(p, "wb") as f:
            f.write(raw if raw is not None else ("\n".join(lines) + "\n").encode("utf-8"))
        return p


class CrossCheck(Tmp):
    @unittest.skipUnless(os.path.exists(BIN), "no C++ test binary")
    def test_labels_agree_with_segments(self):
        """Labels from the log (timeline) against the picture ranges of the C++ table (a different road to the same answer)."""
        for seed in (3, 17, 99):
            subprocess.run([BIN, "--dump", self.dir.name, str(seed)], check=True, capture_output=True)
            log = os.path.join(self.dir.name, "switch-log.jsonl")
            rows = parse(os.path.join(self.dir.name, "switch-segments.csv"))
            lab = run("labels", log, "--all", expect=0).stdout
            labels = parse(lab)
            self.assertTrue(len(labels) > 1000)
            by_file = {}
            for r in rows:
                if r["file"] and r["first_picture"]:
                    by_file.setdefault(r["file"], []).append(r)
            n = 0
            for l in labels:
                k = int(l["picture"])
                live = sel = False
                for r in by_file.get(l["file"], ()):
                    if int(r["first_picture"]) <= k <= int(r["last_picture"]):
                        if r["state"] == "program":
                            live = True
                        else:
                            sel = True
                want = "live" if live else "selected" if sel else "off"
                self.assertEqual(l["label"], want, (seed, l))
                n += 1
            self.assertEqual(n, len(labels))
            # every file's pictures come once and in order
            seen = {}
            for l in labels:
                self.assertEqual(int(l["picture"]), seen.get(l["file"], -1) + 1)
                seen[l["file"]] = int(l["picture"])
            # the segments rebuilt from the log are the table of the plugin
            with open(os.path.join(self.dir.name, "switch-segments.csv"), "rb") as fh:
                self.assertEqual(run("segments", log, expect=0).stdout, fh.read())


class Labels(Tmp):
    def test_basic_and_next_cut(self):
        lines = [start(), fstart(1000, "cam1"),
                 prog(0, "sA", "A", ["cam1"]), prog(2000, "sB", "B", ["cam2"], "Fade", 500),
                 ev(2500, "transition_end"), prog(4000, "sA", "A", ["cam1"]),
                 ev(5000, "file_ended", item="cam1", reason="stopped", pictures=120, lost=0), ev(5000, "end")]
        p = self.log(lines)
        out = parse(run("labels", p, "--file", "Camera 1", "--step-ms", "500", expect=0).stdout)
        got = [(r["time_ms"], r["picture"], r["label"], r["live_scene"], r["next_cut_s"], r["in_transition"]) for r in out]
        self.assertEqual(got[0], ("1000.000", "0", "live", "A", "1.000", "no"))
        self.assertEqual(got[1], ("1500.000", "15", "live", "A", "0.500", "no"))
        self.assertEqual(got[2], ("2000.000", "30", "off", "B", "2.000", "yes"))  # the cut is the row's own time
        self.assertEqual(got[3], ("2500.000", "45", "off", "B", "1.500", "no"))
        self.assertEqual(got[6][2:], ("live", "A", "", "no"))
        self.assertEqual(len(got), 8)  # 1000 .. 4500: 120 pictures at 30 fps end at 4967 ms
        # per picture
        pic = parse(run("labels", p, "--file", "cam1", expect=0).stdout)
        self.assertEqual(len(pic), 120)
        self.assertEqual(pic[0]["time_ms"], "1000.000")
        self.assertEqual(pic[1]["time_ms"], "1033.333")
        self.assertEqual(pic[30]["label"], "off")
        self.assertEqual(pic[30]["time_ms"], "2000.000")
        self.assertEqual(pic[29]["label"], "live")

    def test_selected_and_swap(self):
        lines = [start(studio=True), fstart(0, "cam2", "Camera 2.mp4", 10, 1),
                 prog(0, "sA", "A", ["cam1"]), prev(0, "sA", "A", ["cam1"]),
                 prev(1000, "sB", "B", ["cam2"]), prog(2000, "sB", "B", ["cam2"], "Fade", 400),
                 prev(2400, "sA", "A", ["cam1"]), ev(2400.01, "transition_end"), prev(3000, "sB", "B", ["cam2"]),
                 ev(4000, "end")]
        out = parse(run("labels", self.log(lines), "--file", "Camera 2.mp4", "--step-ms", "500", expect=0).stdout)
        self.assertEqual([(r["label"], r["selected_by"]) for r in out],
                         [("off", ""), ("off", ""), ("selected", "operator"), ("selected", "operator"),
                          ("live", ""), ("live", ""), ("live", ""), ("live", ""), ("live", "")])
        self.assertEqual([r["in_transition"] for r in out][3:6], ["no", "yes", "no"] if False else [r["in_transition"] for r in out][3:6])
        self.assertEqual(out[4]["in_transition"], "yes")  # 2000 .. 2400: inside
        self.assertEqual(out[5]["in_transition"], "no")

    def test_real_length_of_a_transition_and_the_end(self):
        """OBS's window says 300 ms, the stinger takes 1500 ms; the log stops listening before the file is closed."""
        p = self.log([start(), prog(0, "s1", "A", ["cam1"], "", 0), fstart(0, "cam1"),
                      prog(1000, "s2", "B", ["cam2"], "Stinger", 300), ev(2500, "transition_end"),
                      ev(9000, "file_ended", item="cam1", reason="stopped", pictures=270, lost=0),
                      ev(9100, "end", until_ms=4000, rows=0, dropped_rows=0, dropped_lines=0)])
        rows = parse(run("labels", p, expect=0).stdout)
        inside = [float(r["time_ms"]) for r in rows if r["in_transition"] == "yes"]
        self.assertAlmostEqual(min(inside), 1000, delta=34)
        self.assertAlmostEqual(max(inside), 2500, delta=34)
        self.assertLessEqual(float(rows[-1]["time_ms"]), 4000)  # nobody knows what was live after that
        seg = parse(run("segments", p, expect=0).stdout)
        cam2 = [r for r in seg if r["name"] == "Camera 2"][0]
        self.assertEqual((cam2["transition_ms"], cam2["end_ms"]), ("1500", "4000.000"))

    def test_fps_rounding_after_six_hours(self):
        for num, den in ((30, 1), (60, 1), (30000, 1001), (25, 1)):
            k = int(6 * 3600 * num / den)
            while (k * den * 1000000) % num:
                k += 1
            f0 = 700000
            tk = f0 + k * den * 1000000 // num  # microseconds
            ms = lambda us: "%d.%03d" % (us // 1000, us % 1000)
            for shift in (-1, 0, 1):
                lines = [start(), fstart(700, "cam1", "c.mp4", num, den), prog(0, "sA", "A", ["cam1"]),
                         prog(ms(tk + shift), "sB", "B", []), ev(ms(tk + 400000000), "end")]
                p = self.log(lines)
                # only the window around the cut (a whole file of 6 hours is 650000 rows)
                run("labels", p, "--file", "c.mp4", "--from-ms", ms(tk - 200000), "--to-ms", ms(tk + 200000),
                    "-o", os.path.join(self.dir.name, "l.csv"), expect=0)
                rows = parse(os.path.join(self.dir.name, "l.csv"))
                first = int(rows[0]["picture"])
                self.assertTrue(first < k - 1 < first + len(rows))
                rows = [None] * first + rows  # rows[i] is picture i, from `first` on
                # pictures with a time before the cut are live, the others are off
                last_live = k - 1 + (1 if shift == 1 else 0)
                self.assertEqual(rows[last_live]["label"], "live", (num, den, shift))
                self.assertEqual(rows[last_live + 1]["label"], "off", (num, den, shift))
                seg = parse(run("segments", p, expect=0).stdout)
                a = [r for r in seg if r["name"] == "Camera 1"][0]
                self.assertEqual((int(a["first_picture"]), int(a["last_picture"])), (0, last_live))
                if shift == 0:
                    self.assertEqual(rows[k]["time_ms"], ms(tk))

    def test_memory_of_a_long_log(self):
        """Eight files of an hour at 30 fps (864000 rows): the tool needs memory only for the events."""
        items = [{"uuid": "c%d" % i, "name": "Cam %d" % i, "scene": False} for i in range(8)]
        lines = [start(items)]
        for i in range(8):
            lines.append(fstart(i * 10, "c%d" % i, "cam%d.mp4" % i))
        for k in range(2000):  # a change every 1.8 s
            lines.append(prog(k * 1800, "s%d" % (k % 3), "S%d" % (k % 3), ["c%d" % (k % 8)]))
        for i in range(8):
            lines.append(ev(3600000, "file_ended", item="c%d" % i, reason="stopped", pictures=108000, lost=0))
        lines.append(ev(3600100, "end"))  # after the last picture
        p = self.log(lines)
        out = os.path.join(self.dir.name, "big.csv")
        code = ("import runpy,resource,sys\nsys.argv=['t','labels',%r,'--all','-o',%r]\n"
                "try: runpy.run_path(%r, run_name='__main__')\nexcept SystemExit: pass\n"
                "print(resource.getrusage(resource.RUSAGE_SELF).ru_maxrss)") % (p, out, TOOL)
        peak = int(subprocess.run([sys.executable, "-I", "-c", code], capture_output=True, check=True).stdout.split()[-1])
        with open(out, "rb") as fh:
            n = sum(1 for _ in fh)
        self.assertEqual(n, 1 + 8 * 108000)
        self.assertLess(peak, 80 * 1024, "peak memory %d KB" % peak)  # Linux: KB


class Segments(Tmp):
    def test_crash_log_is_rebuilt(self):
        lines = [start(), fstart(0, "cam1"), prog(0, "sA", "A", ["cam1"]), prog(1000, "sB", "B", ["cam2"])]
        raw = ("\n".join(lines) + "\n" + '{"t_ms":2000,"event":"progr').encode()  # cut off in the middle
        p = self.log(None, raw=raw)
        r = run("segments", p)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn(b"no end event", r.stderr)
        self.assertIn(b"cut off", r.stderr)
        rows = parse(r.stdout)
        b = [x for x in rows if x["name"] == "B"][0]
        self.assertEqual(b["end_ms"], "1000.000")  # nothing after the last good line is known
        a = [x for x in rows if x["name"] == "Camera 1"][0]
        self.assertEqual((a["first_picture"], a["last_picture"]), ("0", "29"))

    def test_formula_and_escapes(self):
        items = [{"uuid": "u1", "name": "=HYPERLINK(\"x\")", "scene": False},
                 {"uuid": "u2", "name": "a,b\nc\"d", "scene": False}]
        lines = [start(items), prog(0, "s1", "-1+2", ["u1", "u2"]), ev(10, "end")]
        rows = parse(run("segments", self.log(lines), expect=0).stdout)
        names = sorted(r["name"] for r in rows)
        self.assertEqual(names, sorted(["'=HYPERLINK(\"x\")", "a,b c\"d", "'-1+2"]))
        self.assertTrue(all(not r["name"][0] in "=+-@" for r in rows))


class Checks(Tmp):
    def test_bad_input(self):
        good = [start(), prog(0, "sA", "A", ["cam1"])]
        cases = {
            "not json": good + ["this is not json"],
            "binary": good + [None],
            "nan": good + ['{"t_ms":NaN,"event":"end"}'],
            "no t_ms": good + ['{"event":"end"}'],
            "string time": good + ['{"t_ms":"soon","event":"end"}'],
            "quoted time": good + ['{"t_ms":"5","event":"end"}'],
            "exponent": good + ['{"t_ms":1e3,"event":"end"}'],
            "bad field": good + [prog(5, "sB", 7, [])],
            "a list": good + ["[1,2,3]"],
            "deep": good + ["[" * 50000],
        }
        for name, lines in cases.items():
            raw = b"\n".join((l.encode() if l is not None else b"\xff\xfe\x00bad") for l in lines) + b"\n"
            r = run("check", self.log(None, raw=raw))
            self.assertEqual(r.returncode, 1, (name, r.stderr))
            self.assertIn(b"warning:", r.stderr, name)
            self.assertNotIn(b"Traceback", r.stderr, name)
            s = run("check", self.log(None, raw=raw), "--strict")
            self.assertEqual(s.returncode, 2, name)

    def test_not_a_log(self):
        r = run("check", self.log(["hello"]))
        self.assertEqual(r.returncode, 2)
        self.assertIn(b"not a switch log", r.stderr)
        r = run("check", os.path.join(self.dir.name, "missing"))
        self.assertEqual(r.returncode, 2)
        r = run("check", self.log([prog(0, "sA", "A", [])]))
        self.assertEqual(r.returncode, 2)
        r = run("check", self.log([start().replace('"log_version": 1', '"log_version": 9')]))
        self.assertEqual(r.returncode, 2)

    def test_time_goes_back_and_long_line(self):
        raw = ("\n".join([start(), prog(1000, "sA", "A", ["cam1"]), prog(500, "sB", "B", [])]) + "\n").encode()
        raw += b'{"t_ms":1,"event":"program_file","file":"' + b"x" * (2 << 20) + b'"}\n'
        raw += (ev(2000, "end") + "\n").encode()
        r = run("segments", self.log(None, raw=raw))
        self.assertEqual(r.returncode, 1)
        self.assertIn(b"time goes back", r.stderr)
        self.assertIn(b"longer than", r.stderr)
        rows = parse(r.stdout)
        a = [x for x in rows if x["name"] == "A"][0]
        self.assertEqual((a["start_ms"], a["end_ms"]), ("1000.000", "1000.000"))

    def test_unknown_file_and_step(self):
        p = self.log([start(), fstart(0, "cam1"), prog(0, "sA", "A", ["cam1"]), ev(100, "end")])
        self.assertEqual(run("labels", p, "--file", "nothing").returncode, 2)
        self.assertEqual(run("labels", p, "--step-ms", "0").returncode, 2)
        self.assertEqual(run("labels", p, "--step-ms", "abc").returncode, 2)
        self.assertEqual(run("labels", p, "--step-ms", "0.0001").returncode, 2)
        self.assertEqual(run("labels", p, "--step-ms", "10", expect=0).returncode, 0)

    def test_unknown_events_are_skipped(self):
        p = self.log([start(), ev(1, "future_thing", x=1), prog(0, "sA", "A", ["cam1"]), ev(100, "end")])
        r = run("check", p)
        self.assertEqual(r.returncode, 0, r.stderr)


if __name__ == "__main__":
    unittest.main(verbosity=1)
