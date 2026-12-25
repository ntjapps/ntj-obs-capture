#!/usr/bin/env python3
"""Starts the real OBS on Linux or macOS with the installed plugin and checks what it did. The Windows part is
src/dock/try/try-in-obs.ps1; the steps and the test module (src/dock/try/obs_driver.cpp) are the same.

  try_in_obs.py --obs <OBS's program> --config <OBS's config folder> --out <folder> [--runs 1|2] [--no-driver]

The caller has installed the plugin and the test module. With the module OBS is started twice: tests/panel-try/run1.txt with
nothing set up, then run2.txt in the light theme with the settings in tests/panel-try/profile and config. The panel has to show
what the steps expect, and its dock has to be where it was. --no-driver is for a plugin without a side panel: OBS is started,
gets 20 seconds, is told to end, and its log has to say that the plugin was loaded.
The folder gets OBS's logs and pictures of the panel. The same file is in all NTJ plugins.
"""
import argparse
import os
import re
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
CASE = ROOT / "tests" / "panel-try"
TIME_LIMIT = 180
SHOWN = ("OBS ", "OS Name", "OS Version", "Kernel Version", "Distribution", "Session Type", "CPU Name", "Rosetta", "Qt Version",
         "OpenGL loaded", "Number of memory leaks",
         "obs_hotkey_thread(", "obs_graphics_thread(")  # how exact the timers were

failed = []


def fail(text):
    print("FAIL: " + text, flush=True)
    failed.append(text)


def project():
    m = re.search(r"^project\(([A-Za-z0-9_-]+) VERSION ([0-9.]+)", (ROOT / "CMakeLists.txt").read_text(encoding="utf-8"), re.M)
    return m.group(1), m.group(2)


def set_ini(path, section, key, value):
    lines = path.read_text(encoding="utf-8-sig").splitlines() if path.exists() else []
    head = "[%s]" % section
    if head not in lines:
        lines.append(head)
    at = lines.index(head) + 1
    end = next((i for i in range(at, len(lines)) if lines[i].startswith("[")), len(lines))
    kept = [line for line in lines[at:end] if not line.startswith(key + "=")]
    lines[at:end] = ["%s=%s" % (key, value)] + kept
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def picture_of_the_screen(path):
    if sys.platform == "darwin":
        subprocess.run(["screencapture", "-x", str(path)], check=False, timeout=30)


def run_obs(args, name, version, label, script):
    print("== " + label, flush=True)
    out = args.out / label
    out.mkdir(parents=True, exist_ok=True)
    logs = args.config / "logs"
    before = set(logs.glob("*.txt")) if logs.is_dir() else set()
    env = dict(os.environ)
    if script:
        env.update(NTJ_TRY_DOCK=name + "-panel", NTJ_TRY_SCRIPT=str(script), NTJ_TRY_OUT=str(out))
    with open(out / "stdout.txt", "wb") as sink:
        obs = subprocess.Popen([str(args.obs), "--multi", "--disable-updater", "--disable-missing-files-check"], env=env,
                               stdin=subprocess.DEVNULL, stdout=sink, stderr=subprocess.STDOUT)
        if not script:
            time.sleep(20)
            if obs.poll() is None:
                obs.send_signal(signal.SIGINT)
        try:
            code = obs.wait(TIME_LIMIT if script else 30)
        except subprocess.TimeoutExpired:
            code = None
            if script:
                picture_of_the_screen(out / "screen-at-time-limit.png")
                fail("%s: OBS did not end within %d seconds" % (label, TIME_LIMIT))
            obs.kill()
            obs.wait()
    if code and script:
        fail("%s: OBS ended with exit code %d" % (label, code))

    new = sorted(set(logs.glob("*.txt")) - before) if logs.is_dir() else []
    log = ""
    if new:
        log = new[-1].read_text(encoding="utf-8", errors="replace")
        (out / "obs-log.txt").write_text(log, encoding="utf-8")
    for line in log.splitlines():
        text = re.sub(r"^[0-9:.]+: ", "", line)
        if "[%s]" % name in line or text.startswith(SHOWN):
            print("   log: " + text)
    result = []
    if script:
        path = out / "result.txt"
        result = path.read_text(encoding="utf-8").splitlines() if path.exists() else []
        for line in result:
            print("   " + line)
            if line.startswith("FAIL"):
                fail("%s: %s" % (label, line))
        if "done" not in result:
            fail(label + ": the steps were not finished")
        if "Number of memory leaks" not in log:
            fail(label + ": OBS's log has no end line")
        if "[%s] side panel added" % name not in log:
            fail(label + ": the log has no line for the panel")
    if "[%s] version %s loaded" % (name, version) not in log:
        fail("%s: the log does not say that %s %s was loaded" % (label, name, version))
    crashes = args.config / "crashes"
    if crashes.is_dir() and any(crashes.iterdir()):
        fail(label + ": OBS wrote a crash file")
    secrets = CASE / "secrets.txt"
    for secret in secrets.read_text(encoding="utf-8").split("\n") if secrets.exists() else []:
        if secret.strip() and secret.strip() in log:
            fail("%s: '%s' is in OBS's log" % (label, secret.strip()))
    sys.stdout.flush()
    if failed:
        print("---- the end of what OBS printed\n" + (out / "stdout.txt").read_text(encoding="utf-8", errors="replace")[-6000:])
    return result


def place(result):
    for line in result:
        if line.startswith("place: "):
            return {k: int(v) for k, v in (pair.split("=") for pair in line[7:].split())}
    return None


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--obs", type=Path, required=True)
    p.add_argument("--config", type=Path, required=True)
    p.add_argument("--out", type=Path, required=True)
    p.add_argument("--runs", type=int, default=2)
    p.add_argument("--no-driver", action="store_true")
    args = p.parse_args()
    args.out = args.out.resolve()
    name, version = project()

    # no first-run wizard, no update check, no window about the permissions of macOS
    args.config.mkdir(parents=True, exist_ok=True)
    for key, value in (("LastVersion", "553648131"), ("EnableAutoUpdates", "false"), ("MacOSPermissionsDialogLastShown", "99")):
        set_ini(args.config / "global.ini", "General", key, value)
    set_ini(args.config / "user.ini", "General", "FirstRun", "true")

    if args.no_driver:
        run_obs(args, name, version, "run1", None)
    else:
        first = run_obs(args, name, version, "run1-dark", CASE / "run1.txt")
        if not any(re.match(r"dock: .*floating=1 visible=0$", line) for line in first):
            fail("run1: the new dock is not hidden and floating")
        if args.runs > 1:
            set_ini(args.config / "user.ini", "Appearance", "Theme", "com.obsproject.Yami.Light")
            profiles = args.config / "basic" / "profiles"
            for folder in profiles.iterdir() if profiles.is_dir() else []:
                if folder.is_dir() and (CASE / "profile").is_dir():
                    shutil.copytree(CASE / "profile", folder, dirs_exist_ok=True)
            if (CASE / "config").is_dir():
                shutil.copytree(CASE / "config", args.config, dirs_exist_ok=True)
            second = run_obs(args, name, version, "run2-light", CASE / "run2.txt")
            was, now = place(first), place(second)
            if not was or not now:
                fail("the place of the dock was not written down")
            else:
                if now["floating"] != 0 or now["visible"] != 1:
                    fail("run2: the dock is not docked and visible again")
                for key in ("area", "x", "y", "width"):
                    if abs(now[key] - was[key]) > 4:
                        fail("run2: the dock's %s was %d and is %d" % (key, was[key], now[key]))

    if failed:
        print("== NOT proved in OBS")
        for text in failed:
            print("FAIL: " + text)
        return 1
    print("== the plugin works in OBS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
