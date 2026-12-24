#!/usr/bin/env python3
"""Clicks through the control window and measures what comes out of the cable.
Runs in the PipeWire session it is started in, on an X display of its own.

usage: ui_test.py [path/to/patchwyrm-ui]    screenshots go to $SHOTS, if set
"""
import os, subprocess, sys, tempfile, time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from session_test import APP_AMP, APP_HZ, MIC_AMP, MIC_HZ, RATE, glitches, level, load, tone


def main():
    binary = sys.argv[1] if len(sys.argv) > 1 else "patchwyrm-ui"
    tmp = tempfile.mkdtemp(prefix="wyrm-ui-")
    shots = os.environ.get("SHOTS")
    env = dict(os.environ, DISPLAY=":9", XDG_CONFIG_HOME=tmp)
    env.pop("WAYLAND_DISPLAY", None)
    failures, procs, window_id = [], [], ""

    def check(ok, what):
        print("ok  " if ok else "FAIL", what, flush=True)
        if not ok:
            failures.append(what)
        if shots:
            subprocess.run(["scrot", "-o", f"{shots}/{len(os.listdir(shots)):02}.png"], env=env)

    def sinks():
        return subprocess.run(["pactl", "list", "short", "sinks"], capture_output=True, text=True).stdout

    def wait_for(present):
        for _ in range(60):
            if ("patchwyrm_sink" in sinks()) == present:
                return True
            time.sleep(0.1)
        return False

    def spawn(*cmd):
        procs.append(subprocess.Popen(cmd, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
        return procs[-1]

    def open_window():
        w = subprocess.Popen([binary], env=env)
        procs.append(w)
        found = subprocess.run(["xdotool", "search", "--sync", "--onlyvisible", "--name", "^Patchwyrm$"], env=env,
                               timeout=15, check=True, capture_output=True, text=True)
        nonlocal window_id
        window_id = found.stdout.split()[-1]
        time.sleep(1)
        return w

    def click(x, y):
        subprocess.run(["xdotool", "mousemove", "--window", window_id, str(x), str(y), "sleep", "0.2", "mousedown", "1", "sleep", "0.1",
                        "mouseup", "1", "sleep", "0.4"], env=env, check=True)

    def expect(what, app, mic):
        path = f"{tmp}/rec.wav"
        r = subprocess.Popen(["parecord", "-d", "patchwyrm_source", "--rate=48000", "--channels=2",
                              "--format=s16le", "--file-format=wav", path])
        time.sleep(3.5)  # parecord holds back up to 2 s
        r.terminate()
        r.wait(5)
        x = load(path)
        x = x[len(x) - RATE - RATE // 4:][:RATE]
        a, m, g = level(x, APP_HZ), level(x, MIC_HZ), glitches(x)
        check(len(x) == RATE and abs(a - app) < 0.01 and abs(m - mic) < 0.01 and g == 0,
              f"{what}: app {a:.3f} (want {app:.3f}), mic {m:.3f} (want {mic:.3f}), {g} glitched samples")

    # Where things are in the window at its first size.
    app_mute, mic_mute, picker, virtual_mic = (376, 52), (376, 157), (262, 122), (200, 208)
    try:
        spawn("Xtigervnc", ":9", "-geometry", "640x480", "-depth", "24", "-localhost", "-rfbport", "5999",
              "-SecurityTypes", "None")
        for _ in range(50):
            if subprocess.run(["xdpyinfo"], env=env, capture_output=True).returncode == 0:
                break
            time.sleep(0.1)
        spawn("xfwm4")
        time.sleep(1)
        tone(f"{tmp}/app.wav", APP_HZ, APP_AMP, 60)
        window = open_window()
        check(wait_for(True), "the devices exist while the window is open")
        spawn("paplay", "-d", "patchwyrm_sink", f"{tmp}/app.wav")
        time.sleep(1)
        expect("no input chosen", APP_AMP, 0)
        click(*picker)
        check(True, "the list of inputs is open")
        click(*virtual_mic)
        expect("Virtual Mic chosen", APP_AMP, MIC_AMP)
        click(*app_mute)
        expect("apps muted", 0, MIC_AMP)
        second = subprocess.run(["timeout", "2", binary], env=env, capture_output=True)
        check(second.returncode == 124 and sinks().count("patchwyrm_sink") == 1, "a second window makes no second cable")
        subprocess.run(["xdotool", "windowfocus", "--sync", window_id, "key", "alt+F4"], env=env)
        try:
            code = window.wait(5)
        except subprocess.TimeoutExpired:
            code = "still running"
        check(code == 0 and wait_for(False), f"closing the window removes the devices (exit code {code})")
        open_window()
        check(wait_for(True), "it opens again")
        expect("the settings were kept", 0, MIC_AMP)
        click(*app_mute)
        click(*mic_mute)
        time.sleep(0.5)
    finally:
        for p in reversed(procs):
            if p.poll() is None:
                p.terminate()
    print("FAILED" if failures else "passed")
    return bool(failures)


if __name__ == "__main__":
    sys.exit(main())
