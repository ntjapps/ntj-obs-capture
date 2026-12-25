#!/usr/bin/env python3
"""Reads switch-log.jsonl of an ISO recording (written by NTJ Capture).

  switch_labels.py labels   LOG [--all | --file NAME ...] [--step-ms N] [-o OUT]
  switch_labels.py segments LOG [-o OUT]       build switch-segments.csv again (OBS crashed before the end)
  switch_labels.py check    LOG                read everything, report what is wrong

labels: one row for each picture of an ISO file (or for each --step-ms milliseconds of it): the time, the picture
number, the file, a label (live / selected / off), the live scene, the seconds until the next cut and whether the
time is inside a transition. The log is read twice and the rows are written while they are made, so a log of hours
with eight files needs memory only for its events, never for the pictures.

Standard library only. Exit code: 0 all fine, 1 the input had problems that were skipped, 2 it cannot be used.
The rules of the table are the same as in switch_log.cpp (docs/switch-log.md): keep the two in step.
"""
import argparse
import bisect
import json
import re
import sys
from decimal import Decimal, InvalidOperation

MAX_NAME, MAX_SHORT, MAX_ITEMS, MAX_VISIBLE, MAX_ROW_SCENES = 256, 64, 64, 64, 16
PAIR_US = 100000
SWAP_US = 250000
MAX_SEGMENTS = 100000
MAX_LINE = 1 << 20
MAX_TIMELINE = 2000000
MAX_PICTURE_NUM = 1 << 32

HEADER = ("kind,name,uuid,file,state,scene,start_ms,end_ms,start_utc,first_picture,last_picture,went_live,"
          "ms_to_live,already_live,selected_by,from_preview,transition,transition_ms,streaming,recording")


class Fatal(Exception):
    pass


class Report:
    """Problems of the input: the first ones are printed, all are counted."""

    def __init__(self, limit=20, strict=False):
        self.count = 0
        self.limit = limit
        self.strict = strict
        self.notes = []

    def problem(self, line, text):
        self.count += 1
        msg = "line %d: %s" % (line, text) if line else text
        if self.strict:
            raise Fatal(msg)
        if self.count <= self.limit:
            print("warning: " + msg, file=sys.stderr)
        elif self.count == self.limit + 1:
            print("warning: more problems follow, not printed", file=sys.stderr)

    def note(self, text):
        self.notes.append(text)
        print("note: " + text, file=sys.stderr)


# ---- text ----------------------------------------------------------------------------------------------------------

def clean(s, max_bytes):
    """Valid UTF-8, cut at max_bytes on a character boundary (the same as the plugin does)."""
    b = s.encode("utf-8", "surrogatepass").decode("utf-8", "replace").encode("utf-8")
    if len(b) <= max_bytes:
        return b.decode("utf-8")
    b = b[:max_bytes]
    try:
        return b.decode("utf-8")
    except UnicodeDecodeError as e:  # the last character was cut in the middle
        return b[:e.start].decode("utf-8")


def csv_cell(s):
    v = "".join(" " if (ord(c) < 0x20 or ord(c) == 0x7F) else c for c in s)
    k = len(v) - len(v.lstrip(" "))
    if k < len(v) and v[k] in "=+-@":
        v = "'" + v
    if "," in v or '"' in v:
        v = '"' + v.replace('"', '""') + '"'
    return v


def fmt_ms(us, trim=False):
    sign = "-" if us < 0 else ""
    u = abs(us)
    s = "%s%d.%03d" % (sign, u // 1000, u % 1000)
    if trim:
        s = s.rstrip("0").rstrip(".")
    return s


def ceil_div(a, b):
    return -((-a) // b)


# ---- time ----------------------------------------------------------------------------------------------------------

def days_from_civil(y, m, d):
    y -= m <= 2
    era = (y if y >= 0 else y - 399) // 400
    yoe = y - era * 400
    doy = (153 * (m + (-3 if m > 2 else 9)) + 2) // 5 + d - 1
    doe = yoe * 365 + yoe // 4 - yoe // 100 + doy
    return era * 146097 + doe - 719468


def civil_from_days(z):
    z += 719468
    era = (z if z >= 0 else z - 146096) // 146097
    doe = z - era * 146097
    yoe = (doe - doe // 1460 + doe // 36524 - doe // 146096) // 365
    y = yoe + era * 400
    doy = doe - (365 * yoe + yoe // 4 - yoe // 100)
    mp = (5 * doy + 2) // 153
    d = doy - (153 * mp + 2) // 5 + 1
    m = mp + 3 if mp < 10 else mp - 9
    return y + (m <= 2), m, d


_UTC = re.compile(r"^(\d{4})-(\d{2})-(\d{2})T(\d{2}):(\d{2}):(\d{2})(?:\.(\d+))?Z\Z", re.ASCII)


def parse_utc(s):
    m = _UTC.match(s)
    if not m:
        return None
    Y, M, D, h, mi, se = (int(m.group(i)) for i in range(1, 7))
    if not (1 <= M <= 12 and 1 <= D <= 31 and h <= 23 and mi <= 59 and se <= 60):
        return None
    frac = (m.group(7) or "")[:6].ljust(6, "0") if m.group(7) else "000000"
    return (days_from_civil(Y, M, D) * 86400 + h * 3600 + mi * 60 + se) * 1000000 + int(frac)


def fmt_utc(us):
    secs = us // 1000000
    frac = us - secs * 1000000
    days = secs // 86400
    rem = secs - days * 86400
    y, m, d = civil_from_days(days)
    return "%04d-%02d-%02dT%02d:%02d:%02d.%06dZ" % (y, m, d, rem // 3600, rem % 3600 // 60, rem % 60, frac)


def to_us(v):
    """A t_ms of the log (an int, or the text of a number: json is read with parse_float=str) as exact microseconds."""
    if isinstance(v, bool):
        raise ValueError("not a number")
    if isinstance(v, int):
        return v * 1000
    if isinstance(v, Num) and re.match(r"^-?\d+(\.\d{1,3})?\Z", v):
        d = Decimal(v) * 1000
        return int(d)
    raise ValueError("not a time in milliseconds")


# ---- reading the log -----------------------------------------------------------------------------------------------

class Num(str):
    """The text of a JSON number with a fraction or an exponent (a real JSON string is a plain str)."""


def _no_const(x):
    raise ValueError("constant %s" % x)


def _int(o, key, lo=0, hi=1 << 63):
    v = o.get(key)
    if isinstance(v, bool) or not isinstance(v, int) or not (lo <= v < hi):
        raise ValueError("%s is not a whole number in range" % key)
    return v


def _str(o, key):
    v = o.get(key)
    if not isinstance(v, str):
        raise ValueError("%s is not a text" % key)
    return v


def _bool(o, key):
    v = o.get(key)
    if not isinstance(v, bool):
        raise ValueError("%s is not true or false" % key)
    return v


def _strlist(o, key):
    v = o.get(key)
    if not isinstance(v, list) or not all(isinstance(x, str) for x in v):
        raise ValueError("%s is not a list of texts" % key)
    return v


def parse_event(o):
    """Checks the fields of one event and returns it with its time in microseconds ("t")."""
    if not isinstance(o, dict):
        raise ValueError("not an object")
    ev = _str(o, "event")
    if "t_ms" not in o:
        raise ValueError("no t_ms")
    e = {"event": ev, "t": to_us(o["t_ms"])}
    if ev == "start":
        e["log_version"] = _int(o, "log_version", 1, 1000)
        e["utc"] = _str(o, "utc")
        e["items"] = []
        items = o.get("items")
        if not isinstance(items, list):
            raise ValueError("items is not a list")
        for it in items:
            if not isinstance(it, dict):
                raise ValueError("an item is not an object")
            e["items"].append((_str(it, "uuid"), _str(it, "name"), _bool(it, "scene")))
        e["studio_mode"] = _bool(o, "studio_mode")
        e["streaming"] = _bool(o, "streaming")
        e["recording"] = _bool(o, "recording")
    elif ev in ("program", "preview"):
        e["look"] = (_str(o, "scene_uuid"), _str(o, "scene"), _strlist(o, "visible"))
        if ev == "program":
            e["transition"] = _str(o, "transition")
            e["transition_ms"] = _int(o, "transition_ms", 0, 1 << 32)
    elif ev == "studio_mode":
        e["on"] = _bool(o, "on")
    elif ev == "on_air":
        e["streaming"] = _bool(o, "streaming")
        e["recording"] = _bool(o, "recording")
    elif ev == "program_file":
        e["file"] = _str(o, "file")
    elif ev == "file_started":
        e["file"] = _str(o, "file")
        e["item"] = _str(o, "item")
        e["num"] = _int(o, "fps_num", 0, MAX_PICTURE_NUM)
        e["den"] = _int(o, "fps_den", 0, MAX_PICTURE_NUM)
        e["width"] = _int(o, "width", 0, 1 << 20)
        e["height"] = _int(o, "height", 0, 1 << 20)
        if "logged_ms" in o:
            e["logged"] = to_us(o["logged_ms"])
    elif ev == "file_ended":
        e["item"] = _str(o, "item")
        e["reason"] = _str(o, "reason")
        e["pictures"] = _int(o, "pictures")
        e["lost"] = _int(o, "lost")
    elif ev in ("transition_end", "end", "dropped"):
        if ev == "dropped":
            e["lines"] = _int(o, "lines")
        elif ev == "end" and "until_ms" in o:
            e["until"] = to_us(o["until_ms"])
    else:
        e["event"] = "?" + ev
    return e


def read_events(path, report):
    """Yields (line number, event) for every good line. Streams: one line in memory at a time."""
    try:
        f = open(path, "rb")
    except OSError as ex:
        raise Fatal("cannot open %s: %s" % (path, ex.strerror))
    with f:
        n = 0
        while True:
            raw = f.readline(MAX_LINE + 1)
            if not raw:
                return
            n += 1
            complete = raw.endswith(b"\n")
            if len(raw) > MAX_LINE and not complete:
                while True:  # skip the rest of a line that is too long
                    chunk = f.readline(MAX_LINE)
                    if not chunk or chunk.endswith(b"\n"):
                        break
                report.problem(n, "line longer than %d bytes, skipped" % MAX_LINE)
                continue
            if not raw.strip():
                continue
            try:
                text = raw.decode("utf-8")
            except UnicodeDecodeError:
                report.problem(n, "not valid UTF-8, skipped")
                continue
            try:
                obj = json.loads(text, parse_float=Num, parse_constant=_no_const)
                ev = parse_event(obj)
            except (ValueError, RecursionError) as ex:
                if not complete:
                    report.note("the last line (%d) is cut off, as after a crash; it was not used" % n)
                else:
                    report.problem(n, "%s, skipped" % ex)
                continue
            yield n, ev


# ---- the model (the same rules as Recorder) --------------------------------------------------------------------------

class Open:
    __slots__ = ("seq", "uuid", "name", "is_scene", "preview", "start", "end", "scenes", "more", "live",
                 "already_live", "swap", "from_preview", "transition", "transition_ms", "streaming", "recording")

    def __init__(self):
        self.more = False
        self.live = -1
        self.already_live = self.swap = self.from_preview = False
        self.transition = ""
        self.transition_ms = 0
        self.scenes = []
        self.end = 0


class FileInfo:
    __slots__ = ("file", "start", "num", "den", "ended", "pictures", "item")

    def __init__(self, file, start, num, den, item):
        self.file, self.start, self.num, self.den, self.item = file, start, num, den, item
        self.ended = False
        self.pictures = 0


def clean_look(look):
    uuid, name, vis = look
    out = []
    for u in vis:
        if len(out) >= MAX_VISIBLE:
            break
        c = clean(u, MAX_SHORT)
        if c not in out:
            out.append(c)
    return (clean(uuid, MAX_SHORT), clean(name, MAX_NAME), out)


def same_look(a, b):
    return a[0] == b[0] and a[1] == b[1] and sorted(a[2]) == sorted(b[2])


def picture_range(s, e, f):
    if f.num == 0 or f.den == 0 or e <= s or e <= f.start:
        return None
    den6 = f.den * 1000000
    first = 0 if s <= f.start else ceil_div((s - f.start) * f.num, den6)
    last = ceil_div((e - f.start) * f.num, den6) - 1
    if f.ended:
        if f.pictures == 0:
            return None
        last = min(last, f.pictures - 1)
    return (first, last) if first <= last else None


class Model:
    """Replays the events like switch_log.cpp's Recorder and keeps the rows, and (for labels) a timeline."""

    def __init__(self, report, timeline=False):
        self.report = report
        self.timeline = [] if timeline else None
        self.cuts = []
        self.started = False
        self.ended = False
        self.last = 0
        self.files = {}
        self.rows = []
        self.dropped_rows = 0

    # -- helpers --
    def clock(self, t):
        if t < self.last:
            t = self.last
        self.last = t
        return t

    def entities(self, look):
        uuid, name, vis = look
        out = [(uuid, name, True)]
        for u in vis:
            if u == uuid:
                continue
            it = self.items.get(u)
            if it:
                out.append((u, it[0], it[1]))
        return out

    def find_open(self, uuid, preview):
        for r in self.open:
            if r.preview == preview and r.uuid == uuid:
                return r
        return None

    def finalize(self, r):
        if r.preview and r.end <= r.start:
            return
        if len(self.rows) >= MAX_SEGMENTS:
            self.dropped_rows += 1
            return
        sc = " | ".join(r.scenes) + (" | ..." if r.more else "")
        self.rows.append((r.start, r.seq, r))
        r.scenes = sc  # joined; rows are only read afterwards

    def expire(self, t, everything):
        keep = []
        for r in self.pending:
            if everything or t - r.end > PAIR_US:
                self.finalize(r)
            else:
                keep.append(r)
        self.pending = keep

    def reconcile(self, t, taken, transition, transition_ms, preview_changed=False):
        self.last_look = t
        self.expire(t, False)
        P = self.entities(self.prog) if self.has_prog else []
        V = self.entities(self.prev) if self.studio and self.has_prev else []
        inP = {e[0] for e in P}
        if self.has_prog and self.prev[0] == self.prog[0]:
            V = [e for e in V if e[0] != self.prev[0] and e[0] not in inP]
        inV = {e[0] for e in V}
        for r in self.open:
            if r.preview and r.live < 0 and r.uuid in inP:
                r.live = t
        for r in self.pending:
            if r.live < 0 and r.uuid in inP:
                r.live = t
        fresh = []
        for uuid, name, is_scene in P:
            if self.find_open(uuid, False):
                continue
            r = Open()
            r.seq = self.next_seq
            self.next_seq += 1
            r.uuid, r.name, r.is_scene, r.preview, r.start = uuid, name, is_scene, False, t
            r.from_preview = self.find_open(uuid, True) is not None or any(p.uuid == uuid for p in self.pending)
            if taken:
                r.transition, r.transition_ms = transition, transition_ms
            r.streaming, r.recording = self.streaming, self.recording
            fresh.append(r)
        still = []
        for r in self.open:
            if (r.uuid in inV) if r.preview else (r.uuid in inP):
                still.append(r)
                continue
            r.end = t
            if r.preview and r.end > r.start:
                self.pending.append(r)
            else:
                self.finalize(r)
        self.open = still + fresh
        left_recent = bool(self.left_scene) and (
            self.in_transition or (self.last_change >= 0 and t - self.last_change <= SWAP_US))
        swap_now = left_recent and self.has_prev and self.prev[0] == self.left_scene
        for uuid, name, is_scene in V:
            have = self.find_open(uuid, True)
            if have:
                if preview_changed and not swap_now:
                    have.swap = False
                continue
            r = Open()
            r.seq = self.next_seq
            self.next_seq += 1
            r.uuid, r.name, r.is_scene, r.preview, r.start = uuid, name, is_scene, True, t
            r.already_live = uuid in inP
            if r.already_live:
                r.live = t
            r.swap = swap_now
            r.streaming, r.recording = self.streaming, self.recording
            self.open.append(r)
        for r in self.open:
            scene = self.prev[1] if r.preview else self.prog[1]
            if r.scenes and r.scenes[-1] == scene:
                continue
            if len(r.scenes) >= MAX_ROW_SCENES:
                r.more = True
            else:
                r.scenes.append(scene)

    def snapshot(self, t):
        if self.timeline is None:
            return
        if len(self.timeline) >= MAX_TIMELINE:
            raise Fatal("more than %d state changes: too many for a labels table" % MAX_TIMELINE)
        live = frozenset(r.uuid for r in self.open if not r.preview)
        sel = tuple(sorted((r.uuid, r.swap) for r in self.open if r.preview))
        self.timeline.append([t, live, sel, self.prog[1] if self.has_prog else "", self.trans_until])

    # -- events --
    def feed(self, line, e):
        ev = e["event"]
        if ev == "start":
            if self.started:
                self.report.problem(line, "a second start event, skipped")
                return
            self.do_start(e)
            return
        if not self.started:
            if ev.startswith("?") or ev in ("dropped",):
                return
            self.report.problem(line, "%s before the start event, skipped" % ev)
            return
        if self.ended:
            self.report.problem(line, "%s after the end event, skipped" % ev)
            return
        if ev == "file_started":
            self.do_file_started(e)
            return
        if ev == "dropped":
            self.report.note("the plugin dropped %d lines of the log (it was not read in time): rows may be missing" % e["lines"])
            return
        if ev.startswith("?"):
            return
        t = e["t"]
        if t < self.last:
            self.report.problem(line, "time goes back (%s ms after %s ms), raised" % (fmt_ms(t, True), fmt_ms(self.last, True)))
        t = self.clock(t)
        if ev == "program":
            self.do_program(t, e)
        elif ev == "transition_end":
            if self.in_transition:
                self.in_transition = False
                self.last_change = t
                self.trans_until = t
                for r in self.open:  # how long it really took
                    if not r.preview and r.start == self.trans_start:
                        r.transition_ms = min((t - self.trans_start + 500) // 1000, 0xFFFFFFFF)
                if self.timeline is not None:
                    for x in self.timeline[self.trans_index:]:
                        x[4] = t
                self.snapshot(t)
        elif ev == "preview":
            if not self.studio:
                return
            look = clean_look(e["look"])
            if self.has_prev and same_look(look, self.prev):
                return
            self.prev, self.has_prev = look, True
            self.reconcile(t, False, "", 0, True)
            self.snapshot(t)
        elif ev == "studio_mode":
            if self.studio == e["on"]:
                return
            self.studio = e["on"]
            self.has_prev = False
            self.prev = ("", "", [])
            self.reconcile(t, False, "", 0)
            self.snapshot(t)
        elif ev == "on_air":
            self.streaming, self.recording = e["streaming"], e["recording"]
        elif ev == "file_ended":
            f = self.files.get(clean(e["item"], MAX_SHORT))
            if f and not f.ended:
                f.ended = True
                f.pictures = e["pictures"]
        elif ev == "end":
            self.finish(t, e.get("until", t))

    def do_start(self, e):
        if e["log_version"] != 1:
            raise Fatal("log_version %d is not known (this tool reads 1)" % e["log_version"])
        self.started = True
        self.t0 = self.last = 0
        self.base_utc = parse_utc(clean(e["utc"], MAX_SHORT))
        self.utc_text = e["utc"]
        self.items = {}
        self.item_order = []
        for uuid, name, scene in e["items"]:
            if len(self.items) >= MAX_ITEMS:
                break
            u = clean(uuid, MAX_SHORT)
            if u in self.items:
                continue
            self.items[u] = (clean(name, MAX_NAME), scene)
            self.item_order.append(u)
        self.studio, self.streaming, self.recording = e["studio_mode"], e["streaming"], e["recording"]
        self.has_prog = self.has_prev = self.in_transition = False
        self.prog = self.prev = ("", "", [])
        self.left_scene = ""
        self.last_change = -1
        self.last_look = 0
        self.trans_until = self.trans_start = self.trans_index = 0
        self.open, self.pending = [], []
        self.next_seq = 0
        self.t_start = 0

    def do_program(self, t, e):
        look = clean_look(e["look"])
        tr = clean(e["transition"], MAX_SHORT)
        if self.has_prog and same_look(look, self.prog):
            return
        scene_changed = not self.has_prog or self.prog[0] != look[0]
        taken = scene_changed or tr != ""
        if taken:
            if self.has_prog:
                self.cuts.append(t)
            self.left_scene = self.prog[0] if self.has_prog and scene_changed else ""
            self.last_change = self.trans_start = t
            self.trans_index = len(self.timeline) if self.timeline is not None else 0
            self.in_transition = self.has_prog and e["transition_ms"] > 0
            self.trans_until = t + e["transition_ms"] * 1000 if self.in_transition else 0
        self.prog, self.has_prog = look, True
        self.reconcile(t, taken, tr, e["transition_ms"])
        self.snapshot(t)

    def do_file_started(self, e):
        uuid = clean(e["item"], MAX_SHORT)
        if len(self.files) < MAX_ITEMS and uuid not in self.files:
            self.files[uuid] = FileInfo(clean(e["file"], MAX_NAME), e["t"], e["num"], e["den"], uuid)

    def finish(self, t, until):
        """`until`: when the log stopped listening. What was live after that is not known."""
        if self.ended:
            return
        t = self.clock(t)
        until = max(until, self.last_look)
        for r in self.open:
            r.end = until
            self.finalize(r)
        self.open = []
        self.expire(t, True)
        self.ended = True
        self.t_end = until

    # -- the table --
    def csv(self, out):
        rows = sorted(self.rows, key=lambda x: (x[0], x[1]))
        out.write(b"\xef\xbb\xbf" + HEADER.encode() + b"\r\n")
        yn = lambda b: "yes" if b else "no"
        for _, _, r in rows:
            f = self.files.get(r.uuid)
            c = ["scene" if r.is_scene else "item", csv_cell(r.name), csv_cell(r.uuid),
                 csv_cell(f.file) if f else "", "preview" if r.preview else "program", csv_cell(r.scenes),
                 fmt_ms(r.start), fmt_ms(r.end),
                 fmt_utc(self.base_utc + r.start) if self.base_utc is not None else ""]
            pic = picture_range(r.start, r.end, f) if f else None
            c += [str(pic[0]), str(pic[1])] if pic else ["", ""]
            if r.preview:
                c += [yn(r.live >= 0), fmt_ms(r.live - r.start) if r.live >= 0 else "", yn(r.already_live),
                      "swap" if r.swap else "operator", "", "", ""]
            else:
                c += ["", "", "", "", yn(r.from_preview), csv_cell(r.transition),
                      str(r.transition_ms) if (r.transition or r.transition_ms) else ""]
            c += [yn(r.streaming), yn(r.recording)]
            out.write((",".join(c) + "\r\n").encode("utf-8"))


def load(path, report, timeline=False):
    """Reads the log into a Model. Without an end event (a crash) the open rows end at the last time that was seen."""
    m = Model(report, timeline)
    n = 0
    for line, e in read_events(path, report):
        n += 1
        m.feed(line, e)
    if not m.started:
        raise Fatal("%s has no usable start event: it is not a switch log" % path)
    if not m.ended:
        report.note("no end event (OBS or the plugin stopped early): everything that was open ends at the last time in the log, %s ms" % fmt_ms(m.last, True))
        m.finish(m.last, m.last)
    m.events = n
    return m


# ---- labels ----------------------------------------------------------------------------------------------------------

def parse_step(text):
    try:
        d = Decimal(text)
    except InvalidOperation:
        raise Fatal("--step-ms %r is not a number" % text)
    us = int(d * 1000)
    if us <= 0 or d * 1000 != us:
        raise Fatal("--step-ms must be a positive number with at most three decimals")
    return us


def parse_time(text):
    if text is None:
        return None
    try:
        return to_us(Num(text))
    except ValueError:
        raise Fatal("%r is not a time in milliseconds (at most three decimals)" % text)


def pick_files(m, names, everything):
    if everything or not names:
        return list(m.files.values())
    out = []
    for n in names:
        hit = [f for f in m.files.values()
               if n in (f.file, f.item, m.items.get(f.item, ("", 0))[0])
               or (f.file.endswith(".mp4") and f.file[:-4] == n)]
        if not hit:
            raise Fatal("no ISO file matches %r (files: %s)" % (n, ", ".join(sorted(f.file for f in m.files.values())) or "none"))
        if len(hit) > 1:
            raise Fatal("%r matches %d files, use the exact file name" % (n, len(hit)))
        if hit[0] not in out:
            out.append(hit[0])
    return out


def write_labels(m, files, step_us, out, from_us=None, to_us_=None):
    tl = m.timeline
    times = [x[0] for x in tl]
    cuts = m.cuts
    out.write("time_ms,picture,file,label,live_scene,next_cut_s,in_transition,selected_by\r\n")
    for f in files:
        if f.num == 0 or f.den == 0:
            print("note: %s has no usable frame rate, skipped" % f.file, file=sys.stderr)
            continue
        den6 = f.den * 1000000
        fname = csv_cell(f.file)
        if f.ended:
            if f.pictures == 0:
                continue
            # time of the last picture, times num; no label for a picture that came after the log stopped listening
            last_num = min((f.pictures - 1) * den6, max(m.t_end - f.start, 0) * f.num)
        else:
            last_num = max(m.t_end - f.start, 0) * f.num
        # t_k (times num) = k * step_num, with step_num = den6 for a picture, step_us * num for a step
        step_num = den6 if step_us is None else step_us * f.num
        n = last_num // step_num + 1
        if last_num < 0:
            continue
        k = 0
        if from_us is not None:  # the first row at or after the time
            k = max(0, ceil_div((from_us - f.start) * f.num, step_num))
        if to_us_ is not None:   # rows before the time
            n = min(n, max(0, ceil_div((to_us_ - f.start) * f.num, step_num)))
        # snapshot at or before the time of row k: the greatest i with (times[i] - f.start) * num <= k * step_num
        i = bisect.bisect_right(times, f.start) - 1  # state at picture 0
        c = bisect.bisect_right(cuts, f.start)       # first cut after picture 0
        while k < n:
            tnum = k * step_num
            while i + 1 < len(times) and (times[i + 1] - f.start) * f.num <= tnum:
                i += 1
            while c < len(cuts) and (cuts[c] - f.start) * f.num <= tnum:
                c += 1
            if i >= 0:
                _, live, sel, scene, tend = tl[i]
            else:
                live, sel, scene, tend = frozenset(), (), "", 0
            if f.item in live:
                label, by = "live", ""
            else:
                by = ""
                label = "off"
                for u, swap in sel:
                    if u == f.item:
                        label, by = "selected", "swap" if swap else "operator"
                        break
            # the rows of this state change only in the numbers: write them in a run, up to the next change
            nxt = n
            if i + 1 < len(times):
                nxt = min(nxt, ceil_div((times[i + 1] - f.start) * f.num, step_num))
            if c < len(cuts):
                nxt = min(nxt, ceil_div((cuts[c] - f.start) * f.num, step_num))
            if tend and (tend - f.start) * f.num > tnum:
                nxt = min(nxt, ceil_div((tend - f.start) * f.num, step_num))
            nxt = max(nxt, k + 1)
            tail1 = "," + fname + "," + label + "," + csv_cell(scene) + ","
            tail2 = ("yes" if tend and (tend - f.start) * f.num > tnum else "no") + "," + by + "\r\n"
            cut = cuts[c] if c < len(cuts) else None
            buf = []
            for kk in range(k, nxt):
                tn = kk * step_num
                tus = f.start + (2 * tn + f.num) // (2 * f.num)
                pic = tn // den6  # the picture on screen at that time
                if cut is not None:
                    d = cut - tus
                    ns = "%d.%03d" % ((d + 500) // 1000 // 1000, (d + 500) // 1000 % 1000)
                else:
                    ns = ""
                buf.append("%s,%d%s%s,%s" % (fmt_ms(tus), pic, tail1, ns, tail2))
            out.write("".join(buf))
            k = nxt


# ---- command line ----------------------------------------------------------------------------------------------------

def open_out(path, binary):
    if path in (None, "-"):
        return sys.stdout.buffer if binary else sys.stdout
    return open(path, "wb" if binary else "w", newline=None if binary else "")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    for name in ("labels", "segments", "check"):
        p = sub.add_parser(name)
        p.add_argument("log", help="switch-log.jsonl")
        p.add_argument("--strict", action="store_true", help="stop at the first problem of the input")
        if name != "check":
            p.add_argument("-o", "--output", help="file to write (default: standard output)")
        if name == "labels":
            p.add_argument("--all", action="store_true", help="every ISO file (the default if no --file is given)")
            p.add_argument("--file", action="append", default=[], metavar="NAME",
                           help="an ISO file by its name, the name of its item or the uuid; may be repeated")
            p.add_argument("--from-ms", metavar="T", help="only rows at or after this time (milliseconds of the log)")
            p.add_argument("--to-ms", metavar="T", help="only rows before this time")
            p.add_argument("--step-ms", metavar="N", help="one row each N milliseconds of the file instead of one for each picture")
    a = ap.parse_args(argv)
    report = Report(strict=a.strict)
    try:
        m = load(a.log, report, timeline=a.cmd == "labels")
        if a.cmd == "check":
            print("%s: %d events, %d items, %d files, %d rows, last time %s ms" % (
                a.log, m.events, len(m.items), len(m.files), len(m.rows), fmt_ms(m.t_end, True)))
            if m.dropped_rows:
                print("note: %d rows over the limit of %d were left out" % (m.dropped_rows, MAX_SEGMENTS))
        elif a.cmd == "segments":
            out = open_out(a.output, True)
            m.csv(out)
            out.flush()
        else:
            step = parse_step(a.step_ms) if a.step_ms else None
            files = pick_files(m, a.file, a.all)
            out = open_out(a.output, False)
            write_labels(m, files, step, out, parse_time(a.from_ms), parse_time(a.to_ms))
            out.flush()
    except Fatal as ex:
        print("error: %s" % ex, file=sys.stderr)
        return 2
    except BrokenPipeError:
        return 0
    return 1 if report.count else 0


if __name__ == "__main__":
    sys.exit(main())
