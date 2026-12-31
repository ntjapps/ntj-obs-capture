#!/usr/bin/env python3
"""Tests of tools/ntj_debug_mcp.py, with invented keys and example addresses only. The same file is in all NTJ plugins.

  python3 -I -B tests/test_debug_mcp.py
"""
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock
from urllib.parse import quote, quote_plus

sys.dont_write_bytecode = True
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SERVER = os.path.join(ROOT, "tools", "ntj_debug_mcp.py")
sys.path.insert(0, os.path.join(ROOT, "tools"))
import ntj_debug_mcp as mcp  # noqa: E402

# Invented. One looks like an Instagram key, one is short, none looks like a key to the patterns.
INSTAGRAM = "IGkeyzz?s_bl=wq&s_vt=ig"
SHORT = "qZ9x!"
PLAIN = "plain-invented-key-qqqq"
BAK = "oldkeyinbakfile"
TMP = "leftkeyintmpfile"
OBSKEY = "obsownstreamkey"
TOKEN = "whiptokeninvented"
TMPTOKEN = "halfwrittentoken"
HOST = "ingest.example.com"
SECRETS = (INSTAGRAM, SHORT, PLAIN, BAK, TMP, OBSKEY, TOKEN, TMPTOKEN, HOST)

REPORT = """NTJ Doctor report
=================

{headline}
Close other programs.

This PC
-------
- 8 processor threads
- [warning] Destination {name} skips pictures

Vertical
--------
- [problem] The key {secret} was refused
"""


def write(path, text, mtime=None):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="") as f:
        f.write(text)
    if mtime is not None:
        os.utime(path, (mtime, mtime))


def forms(secret):
    out = {secret, quote(secret, safe=""), quote(secret), quote_plus(secret), json.dumps(secret)[1:-1]}
    if len(secret) >= 12:
        out.update((secret[:len(secret) // 2], secret[len(secret) // 2:]))
    return out


class Base(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.temp, True)
        self.config = os.path.join(self.temp, "obs-studio")
        self.sent = os.path.join(self.temp, "sent")
        os.makedirs(self.config)
        os.makedirs(self.sent)

    def server(self, plugin="all"):
        return mcp.Server([self.config], [self.sent], plugin)

    def call(self, name, args=None, plugin="all", failed=False):
        result = self.server(plugin).call(name, args or {})
        data = json.loads(result["content"][0]["text"])
        self.assertEqual(result["isError"], failed, data)
        return data

    def log(self, lines, name="2026-01-02 10-00-00.txt", mtime=1000000):
        path = os.path.join(self.config, "logs", name)
        write(path, "".join("10:00:%02d.000: %s\n" % (i % 60, line) for i, line in enumerate(lines)), mtime)
        return path

    def report(self, text=None):
        path = os.path.join(self.config, "plugin_config", "ntj-doctor", "ntj-doctor-report.txt")
        write(path, text or REPORT.format(headline="All fine", name="A", secret="x"))
        return path

    def plant_settings(self):
        profile = os.path.join(self.config, "basic", "profiles", "Main")
        dests = {"dest1_key": INSTAGRAM, "dest1_server": "rtmps://%s:443/live" % HOST, "dest2_key": SHORT,
                 "dest3_key": PLAIN, "dest3_name": "cam " + PLAIN}
        write(os.path.join(profile, "ntj-vertical.json"), json.dumps(dests))
        write(os.path.join(profile, "ntj-vertical.json.bak"), json.dumps({"dest1_key": BAK}))
        write(os.path.join(profile, "ntj-vertical.json.tmp"), json.dumps({"dest1_key": TMP}))
        write(os.path.join(profile, "service.json"),
              json.dumps({"type": "rtmp_common", "settings": {"key": OBSKEY, "server": "auto"}}))
        whip = os.path.join(self.config, "plugin_config", "ntj-obs-mcam", "whip_output.json")
        write(whip, json.dumps({"address": "https://%s/whip" % HOST, "token": TOKEN, "mbps": 6}))
        write(whip + ".tmp", json.dumps({"token": TMPTOKEN}))

    def assert_clean(self, text):
        low = text.lower()
        for secret in SECRETS:
            for form in forms(secret):
                self.assertNotIn(form.lower(), low, "a secret is in the output: %r" % form)


class RedactTest(unittest.TestCase):
    # the cases of test_text() in tests/doctor_unit_tests.cpp
    CASES = (
        ("stream to rtmp://live.example.com/app/abc123", "stream to [address]"),
        ("see (srt://10.1.2.3:9999?x=1).", "see ([address])."),
        ("phone at 192.168.1.20 and 10.0.0.5:8080 ok", "phone at [address] and [address] ok"),
        ("OBS 33.0.3 on Windows 10.0.19045 at 1.5 Mbps", None),
        ("300.1.1.1 is not an address", None),
        ("link fe80::1 up", "link [address] up"),
        ("at 12:30:45 today", None),
        ("Stream key: live_123456789_abcdefghijklmnop", "Stream key: [hidden]"),
        ("key=abcdef", "key=[hidden]"),
        ("password = hunter2 ok", "password = [hidden] ok"),
        ("Wi-Fi: HomeNet5G is slow", "Wi-Fi: [hidden] is slow"),
        ("SSID:Cafe", "SSID:[hidden]"),
        ("user: bob on host: PC-BOB", "user: [hidden] on host: [hidden]"),
        ("a key frame every 2 seconds", None),
        ("mail me@example.com now", "mail [email] now"),
        ("in C:\\Users\\bob\\Videos\\x.mp4 and D:/rec", "in C:\\..."),
        ("in D:/rec", "in D:\\..."),
        ("in /home/bob/Videos", "in /home/[user]/..."),
        ("in /Users/amy/x", "in /Users/[user]/..."),
        ("in /root/y and /mnt/rec", None),
        ("token abcdefghij1234567890abcdefghij12", "token [hidden]"),
        ("abcdefghij1234567890abcdefghij12", "[hidden]"),
        ("Cannot write in C:\\Users\\Budi Santoso\\Videos is full", "Cannot write in C:\\..."),
        ("folder 'C:\\Users\\Budi Santoso\\x y' failed", "folder 'C:\\...' failed"),
        ("folder \"C:\\Users\\Budi\\OneDrive - A B\\Videos\" failed", "folder \"C:\\...\" failed"),
        ("folder 'C:\\Users\\O'Brien\\Videos' failed", "folder 'C:\\...' failed"),
        ("on \\\\PC-NAME\\share\\x ok", "on \\\\..."),
        ("Cannot write to //PC-BOB/Folder Name/Videos\nnext line", "Cannot write to //...\nnext line"),
        ("Cannot write to \\\\PC-BUDI\\Share\\Videos\nnext line\nC:\\Users\\Budi\\x\nlast",
         "Cannot write to \\\\...\nnext line\nC:\\...\nlast"),
        ("Cannot write to \\\\... and then more", None),
        ("Cannot write to //... and then more", None),
        ("a // b", None),
        ("Instagram refused 17900000000000000?s_bl=1&s_sw=0&s_vt=ig&a=AbxDEFGH12345678", "Instagram refused [hidden]"),
        ("url=rtmp://h.io/a/KEY", "url=[address]"),
        ("ip=192.168.1.20 and (10.0.0.2:8080)", "ip=[address] and ([address])"),
        ("v=33.0.3.1x", None),
        ("Impact of NTJ Capture, 1 encoder x264 ultrafast, 320x180 at 30 fps", None),
    )

    def test_cases(self):
        for given, expected in self.CASES:
            with self.subTest(given=given):
                once = mcp.redact(given)
                self.assertEqual(once, given if expected is None else expected)
                self.assertEqual(mcp.redact(once), once)

    def test_no_part_of_a_path_stays(self):
        for text in ("Full: C:\\Users\\Budi Santoso Putra\\OneDrive - Gereja Contoh\\Videos\\2026 Show",
                     "in /home/budi/OneDrive - Gereja Contoh/Videos/Sunday Service", "on //...secret/share ok",
                     "on \\\\...secret\\share ok", "in C:\\...secret\\x ok"):
            for leak in ("Santoso", "Gereja", "Show", "Sunday", "secret\\", "secret/"):
                self.assertNotIn(leak, mcp.redact(text))

    def test_every_case_of_the_cpp_test(self):
        source = os.path.join(ROOT, "tests", "doctor_unit_tests.cpp")
        text = ""
        if os.path.isfile(source):
            with open(source, encoding="utf-8") as f:
                text = f.read()
        if "CHECK_STR(redact(" not in text:
            self.skipTest("the tests of the doctor's text functions are in ntj-obs-mcam")
        literal = r'"((?:[^"\\]|\\.)*)"'
        found = re.findall(r"CHECK_STR\(redact\(%s\), %s\);" % (literal, literal), text)
        self.assertGreater(len(found), 20)
        for given, expected in found:
            given, expected = (json.loads('"%s"' % x.replace("\\'", "'")) for x in (given, expected))
            self.assertEqual(mcp.redact(given), expected, given)


class PrivacyTest(Base):
    def plant_texts(self):
        everything = " and ".join(SECRETS)
        lines = ["OBS 31.0.0 (linux)", "CPU Name: box " + PLAIN, "untagged " + everything]
        for secret in SECRETS:
            lines += ["[ntj-obs-mcam] failed with %s" % secret, "[ntj-obs-vertical] stopping: %s" % secret,
                      "[ntj-obs-vertical] vertical picture 1x1 at 30 fps with %s, x" % secret,
                      "[ntj-obs-vertical] encoded %s" % quote(secret, safe=""),
                      "[ntj-obs-capture] %s" % quote_plus(secret).lower(), "[ntj-doctor] %s" % json.dumps(secret)]
        lines.append("[ntj-obs-mcam] overlap " + PLAIN + PLAIN)
        lines.append("[ntj-obs-mcam] " + "y " * (mcp.MAX_SHOWN_LINE // 2 - 12) + PLAIN)  # a key across the cut
        lines.append("[ntj-obs-mcam] " + "z " * mcp.MAX_LOG_LINE + PLAIN)
        self.log(lines, name="log %s.txt" % PLAIN)
        self.report(REPORT.format(headline="Key " + PLAIN, name=INSTAGRAM, secret=everything))
        write(os.path.join(self.config, "crashes", "Crash %s.txt" % TOKEN), "")
        # older than the log of the configuration folder, which stays the default one
        write(os.path.join(self.sent, "%s.log" % OBSKEY), "10:00:00.000: [ntj-obs-mcam] %s\n" % everything, mtime=1)
        write(os.path.join(self.sent, "switch-log.jsonl"),
              "".join(json.dumps(e) + "\n" for e in (
                  {"t_ms": 0, "event": "start", "plugin_version": PLAIN, "log_version": 1, "utc": "", "items": [],
                   "studio_mode": False, "streaming": False, "recording": False},
                  {"t_ms": 1, "event": "file_started", "file": "cam %s.mp4" % INSTAGRAM, "item": "u1", "fps_num": 30,
                   "fps_den": 1, "width": 2, "height": 2},
                  {"t_ms": 2, "event": "file_ended", "item": "u1", "reason": everything, "pictures": 1, "lost": 0})))

    def every_call(self):
        calls = [("obs_list_files", {"kind": k}) for k in ("log", "report", "crash")]
        for plugin in ("mcam", "vertical", "capture", "all"):
            calls.append(("obs_log_summary", {"plugin": plugin}))
            for untagged in (False, True):
                calls.append(("obs_log_lines", {"plugin": plugin, "include_untagged": untagged, "limit": 200}))
        calls += [("obs_log_lines", {"contains": s}) for s in (PLAIN, INSTAGRAM, TOKEN[:5])]
        calls += [("obs_log_lines", {"path": os.path.join(self.sent, OBSKEY + ".log")}),
                  ("doctor_report", {}), ("doctor_report", {"only_problems": True}),
                  ("doctor_report", {"path": PLAIN}), ("doctor_report", {"report_id": PLAIN}),
                  ("obs_log_lines", {"log_id": TOKEN}), ("obs_log_lines", {PLAIN: 1}),
                  ("obs_list_files", {"kind": TOKEN}), ("obs_list_files", {"kind": "log", "cursor": OBSKEY})]
        if "switch_log_check" in self.server().tools:
            calls.append(("switch_log_check", {"path": os.path.join(self.sent, "switch-log.jsonl")}))
        return calls

    def talk(self, messages):
        source = io.BytesIO(b"".join(json.dumps(m).encode() + b"\n" for m in messages))
        sink = io.BytesIO()
        self.server().serve(source, sink)
        return sink.getvalue().decode("ascii")

    def test_no_secret_in_any_output(self):
        self.plant_settings()
        self.plant_texts()
        calls = self.every_call()
        output = self.talk([{"jsonrpc": "2.0", "id": n, "method": "tools/call", "params": {"name": name, "arguments": a}}
                            for n, (name, a) in enumerate(calls)])
        self.assertEqual(len(output.splitlines()), len(calls))
        self.assertIn("[hidden]", output)
        self.assertNotIn("internal error", output)
        # a short key is too short for the halves, and 'contains' echoes nothing
        self.assert_clean(output)

    def test_contains_cannot_probe_for_a_hidden_value(self):
        self.plant_settings()
        self.log(["[ntj-obs-mcam] sent " + PLAIN])
        self.assertEqual(self.call("obs_log_lines", {"contains": PLAIN[:6]})["lines"], [])
        self.assertEqual(len(self.call("obs_log_lines", {"contains": "sent [hidden]"})["lines"]), 1)

    def test_a_secrets_file_that_cannot_be_read_stops_every_tool(self):
        profile = os.path.join("basic", "profiles", "Main")
        damaged = (os.path.join(profile, "ntj-vertical.json"), os.path.join(profile, "ntj-vertical.json.bak"),
                   os.path.join(profile, "service.json"),
                   os.path.join("plugin_config", "ntj-obs-mcam", "whip_output.json.tmp"))
        self.log(["[ntj-obs-mcam] failed with " + PLAIN], name=PLAIN + ".txt")
        self.report()
        for name in damaged:
            with self.subTest(name=name):
                path = os.path.join(self.config, name)
                write(path, '{"dest1_key": "%s' % PLAIN)
                for tool, args in self.every_call():
                    data = self.call(tool, args, failed=True)
                    self.assertEqual(list(data), ["error"])
                    self.assert_clean(json.dumps(data))
                os.remove(path)
        self.call("obs_log_lines")

    def test_a_permission_error_is_not_a_missing_file(self):
        self.plant_settings()
        self.log(["[ntj-obs-mcam] failed with " + PLAIN, "untagged " + PLAIN])
        profile = os.path.join(os.path.realpath(self.config), "basic", "profiles", "Main")
        # a file that cannot be examined, and a profile folder that cannot be examined
        for function, denied in (("lstat", os.path.join(profile, "ntj-vertical.json")), ("stat", profile)):
            with self.subTest(function=function):
                real = getattr(os, function)

                def refuse(path, *args, **kwargs):
                    if path == denied:
                        raise PermissionError(13, "Permission denied")
                    return real(path, *args, **kwargs)

                with mock.patch.object(mcp.os, function, refuse):
                    data = self.call("obs_log_lines", {"include_untagged": True}, failed=True)
                self.assertEqual(list(data), ["error"])
                self.assert_clean(json.dumps(data))
        self.call("obs_log_lines")

    def sent_log(self):
        """A log inside a sent configuration folder whose key is only in that folder's settings."""
        obs = os.path.join(self.sent, "case", "obs-studio")
        path = os.path.join(obs, "logs", "sent.txt")
        write(path, "10:00:00.000: CPU Name: box %s\n10:00:01.000: [ntj-obs-mcam] ok\n" % PLAIN)
        return obs, path

    def test_settings_above_a_sent_log_are_used(self):
        obs, path = self.sent_log()
        write(os.path.join(obs, "basic", "profiles", "Main", "ntj-vertical.json"), json.dumps({"dest1_key": PLAIN}))
        # the parent of the sent folder, and the logs folder of a portable OBS
        for allowed in (self.sent, os.path.join(obs, "logs")):
            with self.subTest(allowed=allowed):
                server = mcp.Server([self.config], [allowed], "all")

                def ask(name, args):
                    return json.loads(server.call(name, args)["content"][0]["text"])

                data = ask("obs_log_lines", {"path": path, "include_untagged": True})
                self.assertEqual([x["text"] for x in data["lines"]], ["CPU Name: box [hidden]", "ok"])
                self.assertTrue(data["secrets_known"])
                data = ask("obs_log_summary", {"path": path})
                self.assertEqual((data["cpu"], data["secrets_known"]), ("box [hidden]", True))

    def test_damaged_settings_above_a_sent_log_stop_the_read(self):
        obs, path = self.sent_log()
        write(os.path.join(obs, "basic", "profiles", "Main", "service.json"), '{"key": "%s' % PLAIN)
        data = self.call("obs_log_lines", {"path": path}, failed=True)
        self.assertEqual(list(data), ["error"])
        self.assert_clean(json.dumps(data))

    def test_without_settings_a_sent_file_keeps_its_untagged_lines(self):
        obs, path = self.sent_log()
        # holds no stream key, so it says nothing about the sender's keys
        write(os.path.join(obs, "plugin_config", "obs-websocket", "config.json"), '{"server_password": "invented-ws"}')
        data = self.call("obs_log_lines", {"path": path, "include_untagged": True}, failed=True)
        self.assertEqual(list(data), ["error"])
        data = self.call("obs_log_lines", {"path": path})
        self.assertEqual(([x["text"] for x in data["lines"]], data["secrets_known"]), (["ok"], False))
        self.assertFalse(self.call("obs_log_summary", {"path": path})["secrets_known"])
        report = os.path.join(self.sent, "report.txt")
        write(report, REPORT.format(headline="h", name="n", secret="s"))
        self.assertFalse(self.call("doctor_report", {"path": report})["secrets_known"])
        self.log(["[ntj-obs-mcam] own"])
        self.assertTrue(self.call("obs_log_lines", {"include_untagged": True})["secrets_known"])

    def test_empty_secrets_file_is_no_problem(self):
        write(os.path.join(self.config, "basic", "profiles", "Main", "ntj-vertical.json.tmp"), "")
        self.log(["[ntj-obs-mcam] ok"])
        self.call("obs_log_lines")

    def test_a_key_too_short_to_replace_refuses_untagged_lines(self):
        write(os.path.join(self.config, "basic", "profiles", "Main", "ntj-vertical.json"), '{"dest1_key": "q7"}')
        self.log(["plain q7", "[ntj-obs-mcam] ok"])
        self.call("obs_log_lines", {"include_untagged": True}, failed=True)
        self.assertEqual([x["text"] for x in self.call("obs_log_lines")["lines"]], ["ok"])

    def test_every_result_is_scrubbed_whatever_the_tool(self):
        self.plant_settings()
        server = self.server()

        def leaky(ctx, args):
            return {"nested": [{"text": TOKEN}], "address": "rtmp://a.example/x"}

        server.tools["leaky"] = (leaky, "", {}, [])
        data = json.loads(server.call("leaky", {})["content"][0]["text"])
        self.assertEqual(data, {"nested": [{"text": "[hidden]"}], "address": "[address]"})

        def broken(ctx, args):
            raise ValueError(TOKEN)

        server.tools["broken"] = (broken, "", {}, [])
        stderr, sys.stderr = sys.stderr, io.StringIO()
        try:
            result = server.call("broken", {})
            said = sys.stderr.getvalue()
        finally:
            sys.stderr = stderr
        self.assert_clean(result["content"][0]["text"] + said)


class ToolTest(Base):
    def test_list_pages_and_cap_with_equal_times(self):
        for i in range(55):
            self.log(["x"], name="log%02d.txt" % i, mtime=5000000)
        self.log(["x"], name="newest.txt", mtime=6000000)
        first = self.call("obs_list_files", {"kind": "log", "limit": 1000})
        self.assertEqual(len(first["files"]), 50)
        self.assertEqual(first["total"], 56)
        self.assertEqual([f["file"] for f in first["files"][:3]], ["newest.txt", "log00.txt", "log01.txt"])
        second = self.call("obs_list_files", {"kind": "log", "limit": 50, "cursor": first["next_cursor"]})
        self.assertEqual([f["file"] for f in second["files"]], ["log%02d.txt" % i for i in range(49, 55)])
        self.assertIsNone(second["next_cursor"])
        self.assertEqual(len({f["id"] for f in first["files"] + second["files"]}), 56)

    def test_log_lines_pages_and_cap(self):
        self.log(["[ntj-obs-mcam] line %d" % i for i in range(1, 451)])
        first = self.call("obs_log_lines", {"limit": 10000})
        self.assertEqual(len(first["lines"]), 200)
        self.assertEqual(first["next_after_line"], 200)
        second = self.call("obs_log_lines", {"after_line": 200, "limit": 200})
        self.assertEqual(second["lines"][0]["text"], "line 201")
        third = self.call("obs_log_lines", {"after_line": 400, "limit": 200})
        self.assertEqual(len(third["lines"]), 50)
        self.assertIsNone(third["next_after_line"])
        self.assertEqual(len(self.call("obs_log_lines")["lines"]), 100)

    def test_log_lines_by_plugin_and_long_lines(self):
        self.log(["[ntj-obs-mcam] m", "[ntj-vertical] v", "[ntj-doctor] d", "[other] o", "bare",
                  "[ntj-obs-mcam] " + "a " * 400, "[ntj-obs-mcam] " + "a " * 20000, "[ntj-obs-mcam] last"])
        lines = self.call("obs_log_lines", plugin="vertical")["lines"]
        self.assertEqual([x["text"] for x in lines], ["v", "d"])
        lines = self.call("obs_log_lines", {"plugin": "mcam"})["lines"]
        self.assertEqual([x["line_no"] for x in lines], [1, 3, 6, 7, 8])
        self.assertEqual(len(lines[2]["text"]), mcp.MAX_SHOWN_LINE)
        self.assertEqual(lines[3]["text"], "(line too long, not shown)")
        untagged = self.call("obs_log_lines", {"include_untagged": True, "contains": "bare"})["lines"]
        self.assertEqual([x["line_no"] for x in untagged], [5])

    def test_summary(self):
        self.log(["OBS 31.0.0 (64-bit, windows)", "CPU Name: Example CPU", "Windows Version: 10.0 Build 26100",
                  "Loading up D3D11 on adapter Example GPU (0)", "[ntj-obs-vertical] version 0.1.2 loaded",
                  "[ntj-obs-vertical] side panel added to the Docks menu",
                  "[ntj-obs-vertical] encoder nvenc did not start: busy",
                  "[ntj-obs-vertical] vertical picture 1080x1920 at 30 fps with obs_x264, composed in memory",
                  "[ntj-obs-vertical] the PC is too slow (x): the vertical picture now has half the pictures per second",
                  "[ntj-obs-vertical] stopping: OBS closes",
                  "Video stopped, number of skipped frames due to encoding lag: 7/100 (7.0%)",
                  "Output 'a': Number of lagged frames due to rendering lag/stalls: 3 (3.0%)"])
        data = self.call("obs_log_summary", plugin="vertical")
        self.assertEqual(data["obs_version"], "31.0.0 (64-bit, windows)")
        self.assertEqual((data["cpu"], data["renderer"]), ("Example CPU", "Example GPU (0)"))
        self.assertEqual(data["plugins"], {"ntj-obs-vertical": {"loaded_version": "0.1.2", "side_panel": "added"}})
        self.assertEqual(data["tags"]["ntj-obs-vertical"], {"lines": 6, "suspicious_lines": 3})
        self.assertEqual((data["totals"]["skipped_frames"], data["totals"]["lagged_frames"]), (7, 3))
        self.assertEqual(data["vertical"]["encoder_failures"], 1)
        self.assertEqual(data["vertical"]["half_rate_events"], 1)
        self.assertEqual(data["vertical"]["last_stopping"], "OBS closes")
        self.assertTrue(data["vertical"]["last_encoder_line"].startswith("vertical picture 1080x1920"))
        self.assertFalse(data["complete"])
        self.log(["Number of memory leaks: 0"])
        data = self.call("obs_log_summary", plugin="mcam")
        self.assertTrue(data["complete"])
        self.assertIsNone(data["plugins"]["ntj-obs-mcam"]["loaded_version"])
        self.assertNotIn("vertical", data)

    def test_report(self):
        self.report()
        data = self.call("doctor_report")
        self.assertEqual((data["headline"], data["advice"]), ("All fine", "Close other programs."))
        self.assertEqual([b["title"] for b in data["blocks"]], ["This PC", "Vertical"])
        self.assertEqual([x["level"] for x in data["blocks"][0]["lines"]], ["info", "warning"])
        self.assertIn("age", data)
        data = self.call("doctor_report", {"only_problems": True})
        self.assertEqual([x["level"] for b in data["blocks"] for x in b["lines"]], ["warning", "problem"])

    def test_report_cap_and_missing(self):
        self.assertIn("Save report", self.call("doctor_report", failed=True)["error"])
        self.report(REPORT.format(headline="h", name="n", secret="s") + "- more\n" * 1000)
        data = self.call("doctor_report")
        self.assertTrue(data["truncated"])
        self.assertLess(sum(len(b["lines"]) for b in data["blocks"]), mcp.MAX_REPORT_LINES)
        self.report("something else\n")
        self.call("doctor_report", failed=True)

    def test_allowed_folder_tells_reports_from_logs(self):
        write(os.path.join(self.sent, "a.txt"), REPORT.format(headline="sent", name="n", secret="s"))
        write(os.path.join(self.sent, "b.log"), "10:00:00.000: [ntj-obs-mcam] sent\n")
        self.assertEqual([f["file"] for f in self.call("obs_list_files", {"kind": "report"})["files"]], ["a.txt"])
        self.assertEqual([f["file"] for f in self.call("obs_list_files", {"kind": "log"})["files"]], ["b.log"])
        self.assertEqual(self.call("doctor_report")["headline"], "sent")

    def test_paths_outside_are_refused(self):
        outside = os.path.join(self.temp, "outside.txt")
        write(outside, "10:00:00.000: [ntj-obs-mcam] outside\n")
        json_file = os.path.join(self.config, "global.json")
        write(json_file, "{}")
        paths = [outside, os.path.join(self.sent, "..", "outside.txt"), json_file, self.config, ""]
        if hasattr(os, "symlink"):
            link = os.path.join(self.sent, "link.log")
            try:
                os.symlink(outside, link)
                paths.append(link)
            except OSError:
                pass  # Windows without the right to make links
        for path in paths:
            with self.subTest(path=path):
                self.assertNotIn("outside\"", json.dumps(self.call("obs_log_lines", {"path": path}, failed=True)))
        self.assertEqual(self.call("obs_list_files", {"kind": "log"})["files"], [])

    def test_missing_folders(self):
        server = mcp.Server([os.path.join(self.temp, "none")], [os.path.join(self.temp, "nothing")], "all")
        data = json.loads(server.call("obs_list_files", {"kind": "log"})["content"][0]["text"])
        self.assertEqual(data["files"], [])
        self.assertTrue(server.call("obs_log_summary", {})["isError"])

    def test_switch_log_check(self):
        if not os.path.isfile(os.path.join(ROOT, "tools", "switch_labels.py")):
            self.assertNotIn("switch_log_check", self.server().tools)
            return
        path = os.path.join(self.sent, "switch-log.jsonl")
        start = {"t_ms": 0, "event": "start", "log_version": 1, "plugin_version": "0.1.2", "obs_version": "31.0.0",
                 "utc": "2026-01-02T10:00:00Z", "items": [], "studio_mode": False, "streaming": False, "recording": True}
        events = [start]
        for item in ("bbbbbbbbbb", "aaaaaaaaaa"):
            events.append({"t_ms": 5, "event": "file_started", "file": "C:/rec/%s.mp4" % item[:2], "item": item,
                           "fps_num": 30, "fps_den": 1, "width": 1280, "height": 720})
        events.append({"t_ms": 900, "event": "file_ended", "item": "aaaaaaaaaa", "reason": "stopped", "pictures": 27,
                       "lost": 2})
        events.append({"t_ms": 901, "event": "dropped", "lines": 3})
        text = "".join(json.dumps(e) + "\n" for e in events)
        write(path, text + "not json\n" * 150 + "x" * (1 << 20) + "y\n" + '{"t_ms": 99')
        first = self.call("switch_log_check", {"path": path, "limit": 1000})
        self.assertFalse(first["complete"])
        self.assertEqual(first["problem_count"], 151)
        self.assertEqual(len(first["problems"]), 100)
        self.assertEqual(len(first["notes"]), 1)
        second = self.call("switch_log_check", {"path": path, "after": first["next_after"]})
        self.assertEqual(second["problems"][0]["line"], first["next_after"] + 1)
        self.assertEqual(len(second["problems"]), 50)
        self.assertEqual(len(self.call("switch_log_check", {"path": path, "limit": 100})["problems"]), 100)
        self.assertEqual([(f["file"], f["ended"], f["lost"]) for f in first["files"]],
                         [("aa.mp4", True, 2), ("bb.mp4", False, None)])
        self.assertEqual((first["dropped_lines"], first["plugin_version"], first["obs_version"]), (3, "0.1.2", "31.0.0"))
        write(path, text + json.dumps({"t_ms": 1000, "event": "end"}) + "\n")
        data = self.call("switch_log_check", {"path": path})
        self.assertEqual((data["complete"], data["duration_ms"], data["problem_count"]), (True, 1000, 0))
        other = os.path.join(self.sent, "other.jsonl")
        write(other, text)
        self.call("switch_log_check", {"path": other}, failed=True)

    def test_protocol_over_stdio(self):
        self.log(["[ntj-obs-mcam] ok"])
        messages = [
            {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"protocolVersion": "2025-06-18"}},
            {"jsonrpc": "2.0", "method": "notifications/initialized"},
            {"jsonrpc": "2.0", "id": 2, "method": "tools/list"},
            {"jsonrpc": "2.0", "id": 3, "method": "ping"},
            {"jsonrpc": "2.0", "id": 4, "method": "tools/call", "params": {"name": "obs_log_lines", "arguments": {"plugin": "mcam"}}},
            {"jsonrpc": "2.0", "id": 5, "method": "resources/list"},
            {"jsonrpc": "2.0", "id": 6, "method": "tools/call", "params": {"name": "nothing"}},
            [1],
        ]
        sent = "".join(json.dumps(m) + "\n" for m in messages) + "{not json\n" + "x" * (mcp.MAX_MESSAGE + 10) + "\n"
        sent += json.dumps({"jsonrpc": "2.0", "id": 7, "method": "ping"}) + "\n"
        done = subprocess.run([sys.executable, "-I", "-B", SERVER, "--obs-config", self.config], input=sent.encode(),
                              capture_output=True, timeout=30, check=True)
        replies = [json.loads(line) for line in done.stdout.decode("ascii").splitlines()]
        self.assertEqual([r["id"] for r in replies], [1, 2, 3, 4, 5, 6, None, None, None, 7])
        self.assertEqual(replies[0]["result"]["protocolVersion"], "2025-06-18")
        names = [t["name"] for t in replies[1]["result"]["tools"]]
        self.assertEqual(names[:4], ["obs_list_files", "obs_log_summary", "obs_log_lines", "doctor_report"])
        for tool in replies[1]["result"]["tools"]:
            self.assertTrue(tool["annotations"]["readOnlyHint"])
        self.assertIn("ok", replies[3]["result"]["content"][0]["text"])
        self.assertEqual([r["error"]["code"] for r in replies[4:9]], [-32601, -32602, -32600, -32700, -32600])
        self.assertEqual(done.stderr, b"")

    def test_default_plugin_is_read_from_the_project(self):
        self.assertIn(mcp.default_plugin(), ("mcam", "vertical", "capture"))


if __name__ == "__main__":
    unittest.main()
