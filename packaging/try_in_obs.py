#!/usr/bin/env python3
"""Starts the real OBS with the installed plugin and checks what it did. For a plugin with a side panel the Windows part is
src/dock/try/try-in-obs.ps1; the steps and the test module (src/dock/try/obs_driver.cpp) are the same.

  try_in_obs.py --obs <OBS's program> --config <OBS's config folder> --out <folder> [--runs 1|2] [--no-driver]

The caller has installed the plugin and the test module. With the module OBS is started twice: tests/panel-try/run1.txt with
nothing set up, then run2.txt in the light theme with the settings in tests/panel-try/profile and config. The panel has to show
what the steps expect, and its dock has to be where it was. --no-driver is for a plugin without a side panel, also on Windows
(packaging/windows/try-in-obs.ps1): OBS is started once, gets 20 seconds, is told to end and has to do that by itself, and its log
has to say that the plugin was loaded. When the plugin has programs tests/obs-try/run*.py, OBS is started once for each of them, and
they decide instead of the 20 seconds: each is started before OBS and gets the folders in NTJ_TRY_CONFIG (OBS's settings; it may
write a scene there), NTJ_TRY_LOGS (OBS's logs) and NTJ_TRY_OUT (for its results). When it prints "ready", OBS is started; when it
ends, OBS is told to end. Any exit code but 0 is a failure. Where OBS itself is known to end badly, without the plugin too, the
program writes the reason to known-bad-end.txt in NTJ_TRY_OUT: then an exit code of OBS is only shown, but only when OBS had
finished all its work, which is when its log has the last line.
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
HELPERS = sorted((ROOT / "tests" / "obs-try").glob("run*.py"))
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


def start_helper(program, args, out):
    env = dict(os.environ, NTJ_TRY_CONFIG=str(args.config), NTJ_TRY_LOGS=str(args.config / "logs"), NTJ_TRY_OUT=str(out))
    helper = subprocess.Popen([sys.executable, "-I", "-B", "-u", str(program)], env=env, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE)
    ready = helper.stdout.readline().decode(errors="replace").strip()
    if ready != "ready":
        fail("the helper is not ready: " + ready)
    return helper


def finish_helper(helper, obs, label):
    """Waits until the helper has seen what it wants to see, or OBS or the time has ended."""
    until = time.monotonic() + TIME_LIMIT
    while helper.poll() is None and obs.poll() is None and time.monotonic() < until:
        time.sleep(0.5)
    if obs.poll() is not None:
        fail("%s: OBS ended by itself, exit code %d" % (label, obs.returncode))
    if helper.poll() is None:
        fail("%s: the helper did not end" % label)
        helper.kill()
    print("".join("   " + line + "\n" for line in helper.stdout.read().decode(errors="replace").splitlines()), end="")
    if helper.wait() != 0:
        fail("%s: the helper says that something is wrong" % label)


def picture_of_the_screen(path):
    if sys.platform == "darwin":
        subprocess.run(["screencapture", "-x", str(path)], check=False, timeout=30)


def start_obs(obs, sets, sink):
    """macOS: through "open", as the Finder does. A program that a service starts directly gets the timers of a background
    service, and then OBS loses pictures whatever the plugin does. "open" waits for the end of OBS."""
    options = ["--multi", "--disable-updater", "--disable-missing-files-check"]
    folder = None
    if sys.platform == "win32":
        options.append("--portable")
        folder = obs.parent  # OBS for Windows finds its own files from there
    if sys.platform != "darwin":
        return subprocess.Popen([str(obs)] + options, cwd=folder, env=dict(os.environ, **sets), stdin=subprocess.DEVNULL,
                                stdout=sink, stderr=subprocess.STDOUT)
    command = ["/usr/bin/open", "-n", "-W", "--stdout", sink.name, "--stderr", sink.name]
    for key, value in sets.items():
        command += ["--env", "%s=%s" % (key, value)]
    return subprocess.Popen(command + [str(obs.parents[2]), "--args"] + options)


def signal_obs(process, obs, number):
    if sys.platform == "win32" and number == signal.SIGINT:  # without /F it only asks the windows to close
        subprocess.run(["taskkill", "/PID", str(process.pid)], check=False)
        return
    if sys.platform != "darwin":
        process.send_signal(number)
        return
    # only the OBS of this trial: by the path of its program
    subprocess.run(["/usr/bin/pkill", "-%d" % number, "-f", "^" + re.escape(str(obs))], check=False)


def crash_reports():
    folder = Path.home() / "Library" / "Logs" / "DiagnosticReports"
    return set(folder.glob("OBS*")) if sys.platform == "darwin" and folder.is_dir() else set()


def run_obs(args, name, version, label, script, program=None):
    print("== " + label, flush=True)
    out = args.out / label
    out.mkdir(parents=True, exist_ok=True)
    logs = args.config / "logs"
    before = set(logs.glob("*.txt")) if logs.is_dir() else set()
    env = {}
    reports = crash_reports()
    if script:
        env.update(NTJ_TRY_DOCK=name + "-panel", NTJ_TRY_SCRIPT=str(script), NTJ_TRY_OUT=str(out))
    helper = start_helper(program, args, out) if program else None
    with open(out / "stdout.txt", "wb") as sink:
        obs = start_obs(args.obs, env, sink)
        if not script:
            if helper:
                finish_helper(helper, obs, label)
            else:
                time.sleep(20)
            picture_of_the_screen(out / "screen.png")
            if obs.poll() is None:
                signal_obs(obs, args.obs, signal.SIGINT)
        try:
            code = obs.wait(TIME_LIMIT if script else 30)
        except subprocess.TimeoutExpired:
            code = None
            picture_of_the_screen(out / "screen-at-time-limit.png")
            fail("%s: OBS did not end within %d seconds" % (label, TIME_LIMIT if script else 30))
            signal_obs(obs, args.obs, getattr(signal, "SIGKILL", signal.SIGTERM))  # Windows ends a program with SIGTERM
            obs.wait()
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
        if "[%s] side panel added" % name not in log:
            fail(label + ": the log has no line for the panel")
    known = out / "known-bad-end.txt"
    if code and known.exists() and "Number of memory leaks" in log:
        print("   NOTE: OBS ended with exit code %d after its last log line: %s" % (code, known.read_text(encoding="utf-8").strip()))
    elif code:
        fail("%s: OBS ended with exit code %d" % (label, code))
    if "Number of memory leaks" not in log:
        fail(label + ": OBS's log has no end line")
    if "[%s] version %s loaded" % (name, version) not in log:
        fail("%s: the log does not say that %s %s was loaded" % (label, name, version))
    if crash_reports() - reports:  # "open" does not hand on the exit code of OBS
        fail(label + ": macOS wrote a crash report for OBS")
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
        for program in HELPERS or [None]:
            run_obs(args, name, version, program.stem if program else "run1", None, program)
    else:
        first = run_obs(args, name, version, "run1-dark", CASE / "run1.txt")
        if not any(re.match(r"dock: .*floating=1 visible=0$", line) for line in first):
            fail("run1: the new dock is not hidden and floating")
        if args.runs > 1:
            set_ini(args.config / "user.ini", "Appearance", "Theme", "com.obsproject.Yami.Light")
            # OBS's own preview took 27 of the 33 ms for each picture on a virtual Mac without a graphics card
            set_ini(args.config / "user.ini", "BasicWindow", "PreviewEnabled", "false")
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
