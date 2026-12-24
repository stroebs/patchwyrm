# Patchwyrm on a Linux desktop, in a container

An Xfce desktop with PipeWire, WirePlumber and pipewire-pulse on Ubuntu 24.04,
shown in your browser. From the repository root, on Linux or inside WSL:

```
sh tests/docker/run.sh
```

From Windows, with Docker installed in your default WSL distribution:

```
wsl -- sh tests/docker/run.sh
```

It builds the image (the first time takes a minute or two), prints the address to
open, and runs until Ctrl-C. Everything in the container is thrown away then.
Keep the window open: WSL may shut down once nothing is attached to it.

## Try it

`patchwyrm run --mic "Virtual Mic" --mic-level -6` is already running in a
terminal; type `app -6`, `mute mic`, `levels` and so on there.

To try the window instead, type `quit` there and run `patchwyrm-ui`.

1. Open `tone-440.wav` from the home folder in VLC (Applications > Multimedia)
   and choose Audio > Audio Device > Patchwyrm.
2. Record in Audacity. Ubuntu's Audacity only lists "default" and "pipewire", so
   while it records, open PulseAudio Volume Control > Recording and switch
   Audacity to Patchwyrm.
3. Export a 16-bit WAV and measure it:
   `python3 /src/tests/docker/session_test.py --analyse Documents/untitled.wav`

"Virtual Mic" is a steady 1 kHz tone at -12 dB, because a container has no sound
hardware. "Speakers" is silent, unless you start with `HOST_AUDIO=1` in WSL,
which connects it to the Windows speakers. `PORT=7000` changes the port.

`patchwyrm` is built from this checkout; `patchwyrm-release` is the published
v0.1.0 binary, checked against its `SHA256SUMS.txt`.

## Automated tests

```
sh tests/docker/run.sh test
```

runs the unit tests, `linux_e2e.py`, `session_test.py` (PulseAudio clients and
every live command) and `ui_test.py` (mouse clicks in the `patchwyrm-ui` window).
`linux_e2e.py` and `session_test.py` also run on the release. The release runs the `linux_e2e.py` it was
published with, since the current one also covers bugs fixed later.

## Isolation

The container runs as an ordinary user with no capabilities, no `--privileged`
and no host network. The desktop is published on 127.0.0.1 only, behind a
password that is new at every start.
