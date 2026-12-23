#!/bin/sh
# Runs inside the container: PipeWire, an Xfce desktop, and noVNC in front.
set -eu
if [ -z "${DBUS_SESSION_BUS_ADDRESS:-}" ]; then
  exec dbus-run-session -- sh "$0"
fi
export DISPLAY=:1
wait_for() {
  timeout 15 sh -c 'until "$@" > /dev/null 2>&1; do sleep 0.1; done' - "$@" ||
    { echo "gave up waiting for: $*" >&2; tail -n 20 "$HOME"/logs/*.log >&2; exit 1; }
}
# Published on 127.0.0.1 only, but any web page the user has open could still
# reach that port, so ask for a password too. VNC uses at most 8 characters.
password=$(od -An -N4 -tx1 /dev/urandom | tr -d ' \n')
mkdir -p "$HOME/.vnc" "$HOME/logs"
printf '%s\n' "$password" | tigervncpasswd -f > "$HOME/.vnc/passwd"
chmod 600 "$HOME/.vnc/passwd"

# An ordinary default output, so that apps have to choose Patchwyrm. It is
# silent unless run.sh passed in the host's PulseAudio socket. Only in this
# user's config: linux_e2e.py's private PipeWire must not pick it up.
mkdir -p "$HOME/.config/pipewire/pipewire.conf.d"
if [ -S /run/host-pulse ]; then
  cat > "$HOME/.config/pipewire/pipewire.conf.d/speakers.conf" <<'EOF'
context.modules = [
  { name = libpipewire-module-pulse-tunnel
    args = {
      tunnel.mode = sink
      pulse.server.address = "unix:/run/host-pulse"
      audio.position = [ FL FR ]
      stream.props = { node.name = speakers node.description = "Speakers" priority.session = 1000 }
    }
  }
]
EOF
else
  cat > "$HOME/.config/pipewire/pipewire.conf.d/speakers.conf" <<'EOF'
context.objects = [
  { factory = adapter
    args = {
      factory.name = support.null-audio-sink
      node.name = speakers
      node.description = "Speakers"
      media.class = Audio/Sink
      audio.position = [ FL FR ]
      priority.session = 1000
    }
  }
]
EOF
fi

cd "$HOME/logs"
pipewire > pipewire.log 2>&1 &
wait_for pw-cli info 0
wireplumber > wireplumber.log 2>&1 &
pipewire-pulse > pipewire-pulse.log 2>&1 &
virtual-mic > virtual-mic.log 2>&1 &
Xtigervnc $DISPLAY -geometry "${GEOMETRY:-1440x900}" -depth 24 -localhost -rfbport 5901 \
  -rfbauth "$HOME/.vnc/passwd" -AlwaysShared > xvnc.log 2>&1 &
wait_for xdpyinfo
websockify --web /usr/share/novnc 6080 localhost:5901 > novnc.log 2>&1 &
cd "$HOME"
echo "Open  http://127.0.0.1:${PORT:-6080}/vnc.html#autoconnect=1&resize=scale&password=$password"
echo "Ctrl-C here stops it."
exec xfce4-session > logs/xfce.log 2>&1
