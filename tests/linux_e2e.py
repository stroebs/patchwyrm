#!/usr/bin/env python3
"""End-to-end test: private PipeWire + WirePlumber, a fake microphone, a tone
played to Patchwyrm's sink, and a recording taken from Patchwyrm's source.

usage: linux_e2e.py path/to/patchwyrm
"""
import array, math, os, shutil, subprocess, sys, tempfile, time, wave

RATE, APP_HZ, MIC_HZ = 48000, 440, 1000
APP_AMP, MIC_AMP = 0.5, 0.25


def tone(path, hz, amp, seconds):
    n = RATE * seconds
    one = [int(32767 * amp * math.sin(2 * math.pi * hz * i / RATE)) for i in range(RATE)]
    a = array.array("h", (s for i in range(n) for s in (one[i % RATE],) * 2))
    with wave.open(path, "wb") as w:
        w.setparams((2, 2, RATE, 0, "NONE", ""))
        w.writeframes(a.tobytes())


def level(x, hz):
    """Amplitude of one frequency over a whole number of its periods."""
    s = sum(v * math.sin(2 * math.pi * hz * i / RATE) for i, v in enumerate(x))
    c = sum(v * math.cos(2 * math.pi * hz * i / RATE) for i, v in enumerate(x))
    return 2 * math.hypot(s, c) / len(x) / 32768


def glitches(x):
    """Samples that stray from the best fit of the two tones."""
    n = len(x)
    fit = [0.0] * n
    for hz in (APP_HZ, MIC_HZ):
        w = 2 * math.pi * hz / RATE
        s = 2 / n * sum(v * math.sin(w * i) for i, v in enumerate(x))
        c = 2 / n * sum(v * math.cos(w * i) for i, v in enumerate(x))
        fit = [f + s * math.sin(w * i) + c * math.cos(w * i) for i, f in enumerate(fit)]
    return sum(abs(v - f) > 330 for v, f in zip(x, fit))  # 1 % of full scale


def main():
    binary = os.path.abspath(sys.argv[1])
    tmp = tempfile.mkdtemp(prefix="wyrm-e2e-")
    env = dict(os.environ, XDG_RUNTIME_DIR=tmp, XDG_STATE_HOME=tmp + "/state", XDG_CONFIG_HOME=tmp + "/config",
               PIPEWIRE_RUNTIME_DIR=tmp)
    env.pop("PIPEWIRE_REMOTE", None)
    procs, failures = [], []

    def spawn(name, *cmd, **kw):
        log = open(f"{tmp}/{name}.log", "w")
        p = subprocess.Popen(cmd, env=env, stdout=log, stderr=log, **kw)
        procs.append(p)
        return p

    def wait_for(text, *cmd):
        for _ in range(100):
            if text in subprocess.run(cmd, env=env, capture_output=True, text=True).stdout:
                return
            time.sleep(0.1)
        raise RuntimeError(f"timed out waiting for {text!r} in {' '.join(cmd)}")

    def record(name):
        path = f"{tmp}/{name}.wav"
        p = spawn(name, "pw-record", "--target", "patchwyrm_source", "--rate", str(RATE), "--channels", "2",
                  "--format", "s16", path)
        time.sleep(3)
        p.send_signal(2)
        p.wait(5)
        with wave.open(path) as w:
            a = array.array("h", w.readframes(w.getnframes()))[::2]
        assert len(a) > 2 * RATE, f"{name}: only {len(a)} frames recorded"
        return a[len(a) - RATE - RATE // 4:][:RATE]  # one steady second

    def expect(name, x, app, mic):
        a, m, g = level(x, APP_HZ), level(x, MIC_HZ), glitches(x)
        ok = abs(a - app) < 0.01 and abs(m - mic) < 0.01 and g == 0
        print(f"{'ok  ' if ok else 'FAIL'} {name}: app {a:.3f} (want {app:.3f}), mic {m:.3f} (want {mic:.3f}), "
              f"{g} glitched samples")
        if not ok:
            failures.append(name)

    try:
        tone(tmp + "/app.wav", APP_HZ, APP_AMP, 60)
        tone(tmp + "/mic.wav", MIC_HZ, MIC_AMP, 60)
        pipewire = spawn("pipewire", "pipewire")
        time.sleep(1)
        spawn("wireplumber", "wireplumber")
        time.sleep(1)
        subprocess.run(["pw-cli", "create-node", "adapter",
                        "{ factory.name=support.null-audio-sink node.name=fake_mic node.description=\"Fake Mic\" "
                        "media.class=Audio/Source/Virtual audio.position=[FL FR] object.linger=true }"],
                       env=env, check=True, capture_output=True)
        subprocess.run(["pw-cli", "create-node", "adapter",
                        "{ factory.name=support.null-audio-sink node.name=speakers node.description=Speakers "
                        "media.class=Audio/Sink audio.position=[FL FR] priority.session=1000 object.linger=true }"],
                       env=env, check=True, capture_output=True)
        wait_for("fake_mic:input_FL", "pw-link", "-i")
        wait_for("speakers:playback_FL", "pw-link", "-i")
        spawn("mic", "pw-play", "--target", "0", "-P", "node.name=mic_tone", tmp + "/mic.wav")
        wait_for("mic_tone:output_FR", "pw-link", "-o")
        for ch in ("FL", "FR"):
            subprocess.run(["pw-link", f"mic_tone:output_{ch}", f"fake_mic:input_{ch}"], env=env, check=True)
            subprocess.run(["pw-link", f"mic_tone:output_{ch}", f"speakers:playback_{ch}"], env=env, check=True)

        out = subprocess.run([binary, "devices"], env=env, capture_output=True, text=True)
        print(out.stdout.rstrip())
        assert "Fake Mic" in out.stdout and "patchwyrm" not in out.stdout.lower(), out.stdout + out.stderr

        bridge = spawn("bridge", binary, "run", "--mic", "fake mic", "--app-level", "-6", stdin=subprocess.PIPE, text=True)
        wait_for("patchwyrm_source", "pw-link", "-o")

        def command(text):
            bridge.stdin.write(text + "\n")
            bridge.stdin.flush()
            time.sleep(0.5)

        expect("mic only, before any app plays", record("mic_only"), 0, MIC_AMP)
        spawn("app", "pw-play", "--target", "patchwyrm_sink", tmp + "/app.wav")
        time.sleep(1)
        half = 10 ** (-6 / 20)
        expect("app at -6 dB mixed with mic at 0 dB", record("mix"), APP_AMP * half, MIC_AMP)
        command("mic -12")
        command("app 0")
        expect("levels changed while running", record("levels"), APP_AMP, MIC_AMP * 10 ** (-12 / 20))
        command("mute mic")
        expect("mic muted", record("muted"), APP_AMP, 0)
        command("unmute mic")
        command("mic 0")
        # Unplug the microphone. The session manager then links the monitor of
        # the speakers, which play the microphone tone too.
        subprocess.run(["pw-cli", "destroy", "fake_mic"], env=env, check=True, capture_output=True)
        wait_for("speakers:monitor_FL", "pw-link", "-l")
        expect("input unplugged: no substitute is mixed in", record("unplugged"), APP_AMP, 0)
        command("levels")
        command("quit")
        assert bridge.wait(5) == 0, "bridge did not exit cleanly"
        with open(tmp + "/bridge.log") as f:
            print(f.read().rstrip())

        bridge = spawn("bridge2", binary, "run", stdin=subprocess.DEVNULL)
        wait_for("patchwyrm_source", "pw-link", "-o")
        pipewire.kill()
        ok = bridge.wait(5) == 1
        print("ok   the bridge fails when PipeWire dies" if ok else "FAIL the bridge exited without an error")
        if not ok:
            failures.append("PipeWire died")
    except Exception as e:
        failures.append(str(e))
        print("ERROR", e)
    finally:
        for p in reversed(procs):
            if p.poll() is None:
                p.terminate()
        for p in procs:
            try:
                p.wait(5)
            except subprocess.TimeoutExpired:
                p.kill()
        if failures:
            for f in sorted(os.listdir(tmp)):
                if f.endswith(".log"):
                    with open(f"{tmp}/{f}", errors="replace") as h:
                        print(f"--- {f}\n{h.read()[-2500:]}")
        shutil.rmtree(tmp, ignore_errors=True)
    print("FAILED" if failures else "passed")
    return bool(failures)


if __name__ == "__main__":
    sys.exit(main())
