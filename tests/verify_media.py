#!/usr/bin/env python3
# Reads a recorded file with ffprobe and ffmpeg and prints key=value lines for headless_test.
#   verify_media.py FILE [--strip X,Y,BW,BITS] [--points X,Y;X,Y] [--tone INDEX:HZ ...] [--at SECONDS]
# --strip: a frame counter in BITS blocks of BW pixels, most significant first, from the pixel X,Y.
# --points: mean colour (r,g,b) of 4 x 4 pixels around each point, in the frame at --at (default 2 s).
# --tone: share of the sound energy that sits at HZ, in audio track INDEX (0 is track 1).
import array
import json
import math
import subprocess
import sys


def run(cmd, binary=False):
    r = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=120)
    return r.stdout if binary else r.stdout.decode("utf-8", "replace")


def probe(path):
    out = run(["ffprobe", "-v", "error", "-show_streams", "-show_format", "-of", "json", path])
    return json.loads(out or "{}")


def fps_of(s):
    num, _, den = (s.get("avg_frame_rate") or "0/1").partition("/")
    return float(num) / float(den or 1) if float(den or 1) else 0.0


def counters(path, w, h, x, y, bw, bits):
    # only the rows of the strip, as gray: a few bytes per frame
    vf = "crop=%d:%d:%d:%d,format=gray" % (bits * bw, bw, x, y)
    data = run(["ffmpeg", "-v", "error", "-i", path, "-vf", vf, "-f", "rawvideo", "-"], True)
    fw, fh = bits * bw, bw
    size = fw * fh
    values = []
    for off in range(0, len(data) - size + 1, size):
        frame = data[off:off + size]
        v = 0
        for b in range(bits):
            px = frame[(fh // 2) * fw + b * bw + bw // 2]
            v = (v << 1) | (1 if px > 125 else 0)
        values.append(v)
    return values


def colours(path, w, h, points, at):
    data = run(["ffmpeg", "-v", "error", "-ss", str(at), "-i", path, "-frames:v", "1", "-f", "rawvideo", "-pix_fmt", "rgb24", "-"], True)
    out = {}
    if len(data) < w * h * 3:
        return out
    for (px, py) in points:
        acc = [0, 0, 0]
        n = 0
        for yy in range(py - 2, py + 2):
            for xx in range(px - 2, px + 2):
                if 0 <= xx < w and 0 <= yy < h:
                    i = (yy * w + xx) * 3
                    acc[0] += data[i]
                    acc[1] += data[i + 1]
                    acc[2] += data[i + 2]
                    n += 1
        out[(px, py)] = tuple(int(a / max(n, 1)) for a in acc)
    return out


def tone_share(path, index, hz):
    rate = 8000
    data = run(["ffmpeg", "-v", "error", "-i", path, "-map", "0:a:%d" % index, "-ac", "1", "-ar", str(rate), "-f", "s16le", "-"], True)
    a = array.array("h")
    a.frombytes(data[: len(data) // 2 * 2])
    n = len(a)
    if n < rate:
        return 0.0, 0.0
    # skip the first half second (encoder start), use up to 4 seconds
    seg = a[rate // 2: rate // 2 + 4 * rate]
    m = len(seg)
    total = sum(float(v) * v for v in seg) / m
    if total <= 0:
        return 0.0, 0.0
    c = 2 * math.cos(2 * math.pi * hz / rate)
    s1 = s2 = 0.0
    for v in seg:
        s0 = v + c * s1 - s2
        s2 = s1
        s1 = s0
    power = s1 * s1 + s2 * s2 - c * s1 * s2
    # a pure tone has |X|^2 = total * m * m / 2, so this is 1 for a clean tone and near 0 for anything else
    share = 2 * power / (total * m * m)
    return min(share, 1.5), math.sqrt(total)


def main():
    argv = sys.argv[1:]
    path = argv[0]
    strip = None
    points = []
    tones = []
    at = 2.0
    i = 1
    while i < len(argv):
        if argv[i] == "--strip":
            strip = [int(v) for v in argv[i + 1].split(",")]
        elif argv[i] == "--points":
            points = [tuple(int(v) for v in p.split(",")) for p in argv[i + 1].split(";") if p]
        elif argv[i] == "--tone":
            idx, _, hz = argv[i + 1].partition(":")
            tones.append((int(idx), float(hz)))
        elif argv[i] == "--at":
            at = float(argv[i + 1])
        i += 2
    info = probe(path)
    streams = info.get("streams", [])
    video = [s for s in streams if s.get("codec_type") == "video"]
    audio = [s for s in streams if s.get("codec_type") == "audio"]
    print("opens=%d" % (1 if video else 0))
    print("size=%s" % (info.get("format", {}).get("size", "0")))
    print("duration=%s" % (info.get("format", {}).get("duration", "0")))
    print("video_streams=%d" % len(video))
    print("audio_tracks=%d" % len(audio))
    if not video:
        return
    v = video[0]
    w, h = int(v["width"]), int(v["height"])
    print("width=%d" % w)
    print("height=%d" % h)
    print("codec=%s" % v.get("codec_name"))
    print("fps=%.3f" % fps_of(v))
    print("video_start=%s" % v.get("start_time", "0"))
    print("video_duration=%s" % v.get("duration", "0"))
    for k, a in enumerate(audio):
        print("audio_start_%d=%s" % (k, a.get("start_time", "0")))
        print("audio_codec_%d=%s" % (k, a.get("codec_name")))
        print("audio_duration_%d=%s" % (k, a.get("duration", "0")))
    if strip:
        vals = counters(path, w, h, strip[0], strip[1], strip[2], strip[3])
        print("frames=%d" % len(vals))
        if vals:
            steps = [b - a for a, b in zip(vals, vals[1:])]
            print("first_counter=%d" % vals[0])
            print("last_counter=%d" % vals[-1])
            print("min_step=%d" % (min(steps) if steps else 0))
            print("max_step=%d" % (max(steps) if steps else 0))
            print("avg_step=%.3f" % (sum(steps) / len(steps) if steps else 0))
            print("monotonic=%d" % (1 if all(s >= 0 for s in steps) else 0))
            print("distinct=%d" % (1 + sum(1 for s in steps if s != 0)))
            # how often the last number is repeated at the end: nothing new came into the file any more
            print("tail_repeats=%d" % (len(vals) - 1 - vals.index(vals[-1])))
    if points:
        for p, c in colours(path, w, h, points, at).items():
            print("rgb_%d_%d=%d,%d,%d" % (p[0], p[1], c[0], c[1], c[2]))
    for idx, hz in tones:
        if idx < len(audio):
            share, rms = tone_share(path, idx, hz)
            print("tone_%d=%.3f" % (idx, share))
            print("rms_%d=%.1f" % (idx, rms))


main()
