#!/usr/bin/env python3
"""Runs against the PipeWire session it is started in: ordinary (PulseAudio)
clients, the virtual microphone, and every live command.

usage: session_test.py [path/to/patchwyrm]     test a new bridge
       session_test.py --analyse file.wav      report the two tones in a recording
"""
import array, os, subprocess, sys, tempfile, time, wave

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
import linux_e2e
from linux_e2e import APP_AMP, APP_HZ, MIC_AMP, MIC_HZ, RATE, glitches, level, tone


def load(path):
    with wave.open(path) as w:
        assert (w.getframerate(), w.getsampwidth()) == (RATE, 2), f"want 48 kHz 16-bit, got {w.getparams()}"
        return array.array("h", w.readframes(w.getnframes()))[::w.getnchannels()]


def analyse(path):
    with wave.open(path) as w:
        rate = linux_e2e.RATE = w.getframerate()  # level() and glitches() use it
        assert w.getsampwidth() == 2, "want a 16-bit WAV file"
        x = array.array("h", w.readframes(w.getnframes()))[::w.getnchannels()]
    print(f"{path}: {len(x) / rate:.2f} s at {rate} Hz")
    for t in range(len(x) // rate):
        s = x[t * rate:(t + 1) * rate]
        print(f"  second {t}: app {level(s, APP_HZ):.3f}, mic {level(s, MIC_HZ):.3f}, "
              f"{glitches(s)} glitched samples")


def main():
    binary = sys.argv[1] if len(sys.argv) > 1 else "patchwyrm"
    tmp = tempfile.mkdtemp(prefix="wyrm-session-")
    failures, procs = [], []
    db = lambda v: 10 ** (v / 20)

    def check(ok, what):
        print("ok  " if ok else "FAIL", what, flush=True)
        if not ok:
            failures.append(what)

    def pactl(*a):
        return subprocess.run(["pactl", *a], capture_output=True, text=True, check=True).stdout

    def names(kind):
        return [l.split("\t")[1] for l in pactl("list", "short", kind).splitlines()]

    def expect(what, app, mic):
        path = f"{tmp}/rec.wav"
        r = subprocess.Popen(["parecord", "-d", "patchwyrm_source", "--rate=48000", "--channels=2",
                              "--format=s16le", "--file-format=wav", path])
        time.sleep(3.5)
        r.terminate()
        r.wait(5)
        x = load(path)
        x = x[len(x) - RATE - RATE // 4:][:RATE]
        a, m, g = level(x, APP_HZ), level(x, MIC_HZ), glitches(x)
        check(len(x) == RATE and abs(a - app) < 0.01 and abs(m - mic) < 0.01 and g == 0,
              f"{what}: app {a:.3f} (want {app:.3f}), mic {m:.3f} (want {mic:.3f}), {g} glitched samples")

    try:
        check("patchwyrm_sink" not in names("sinks"), "no Patchwyrm devices before the bridge runs")
        tone(f"{tmp}/app.wav", APP_HZ, APP_AMP, 90)
        log = open(f"{tmp}/bridge.log", "w+")
        bridge = subprocess.Popen([binary, "run", "--mic", "Virtual Mic", "--mic-level", "-6", "--app-level", "-3"],
                                  stdin=subprocess.PIPE, stdout=log, stderr=log, text=True)
        procs.append(bridge)
        for _ in range(50):
            if "patchwyrm_source" in names("sources"):
                break
            time.sleep(0.1)

        def command(text):
            bridge.stdin.write(text + "\n")
            bridge.stdin.flush()
            time.sleep(0.5)

        check("patchwyrm_sink" in names("sinks") and "patchwyrm_source" in names("sources"),
              "PulseAudio clients see the output and the input")
        procs.append(subprocess.Popen(["paplay", "-d", "patchwyrm_sink", f"{tmp}/app.wav"]))
        time.sleep(1)
        expect("--app-level -3 --mic-level -6", APP_AMP * db(-3), MIC_AMP * db(-6))
        command("app -6")
        expect("app -6", APP_AMP * db(-6), MIC_AMP * db(-6))
        command("mic +3")
        expect("mic +3", APP_AMP * db(-6), MIC_AMP * db(3))
        command("mute mic")
        expect("mute mic", APP_AMP * db(-6), 0)
        command("unmute mic")
        expect("unmute mic", APP_AMP * db(-6), MIC_AMP * db(3))
        command("mute app")
        expect("mute app", 0, MIC_AMP * db(3))
        command("unmute app")
        command("levels")   # clears peaks from before
        time.sleep(1)
        command("levels")
        command("quit")
        check(bridge.wait(5) == 0, "quit exits cleanly")
        time.sleep(0.5)
        check("patchwyrm_sink" not in names("sinks"), "the devices go away on quit")
        log.seek(0)
        out = log.read()
        print(out.rstrip())
        check("app -6.0 dB, peak -12.0 | mic +3.0 dB, peak -9.0 | out peak -4." in out.splitlines()[-1],
              "levels reports the settings and the peaks")
    finally:
        for p in procs:
            if p.poll() is None:
                p.terminate()
    print("FAILED" if failures else "passed")
    return bool(failures)


if __name__ == "__main__":
    if sys.argv[1:2] == ["--analyse"]:
        analyse(sys.argv[2])
    else:
        sys.exit(main())
