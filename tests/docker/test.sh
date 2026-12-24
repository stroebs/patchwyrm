#!/bin/sh
# Runs inside the container, without the desktop: every automated check, on the
# build from source and on the published release.
set -u
out=$(mktemp -d)
start() { name=$1; shift; { "$@" > "$out/$name" 2>&1; echo $? > "$out/$name.rc"; } & }

# Each session gets its own PipeWire and D-Bus, so they can run side by side.
session() {
  export XDG_RUNTIME_DIR=$(mktemp -d)
  dbus-run-session -- sh -c '
    log=$XDG_RUNTIME_DIR/pipewire.log
    wait_for() { timeout 15 sh -c "until $1; do sleep 0.1; done" > /dev/null 2>&1 || { cat $log; exit 1; }; }
    pipewire > $log 2>&1 &
    wait_for "pw-cli info 0"
    wireplumber >> $log 2>&1 & pipewire-pulse >> $log 2>&1 &
    virtual-mic >> $log 2>&1 &
    wait_for "pactl list short sources | grep virtual_mic"
    timeout 100 python3 /src/tests/docker/$1 "$0"; rc=$?
    [ $rc = 0 ] || cat $log
    exit $rc' "$1" "$2"
}

start 1-unit-tests ctest --test-dir /src/build --output-on-failure -j5
start 2-e2e-source dbus-run-session -- python3 /src/tests/linux_e2e.py /src/build/patchwyrm
# The release is held to the end-to-end test it was published with.
start 2-e2e-release dbus-run-session -- python3 /opt/patchwyrm-release/linux_e2e.py /opt/patchwyrm-release/patchwyrm
start 3-session-source session patchwyrm session_test.py
start 3-session-release session patchwyrm-release session_test.py
start 4-window session patchwyrm-ui ui_test.py
wait
failed=0
for f in "$out"/*.rc; do
  echo "=== $(basename "$f" .rc): exit $(cat "$f")"
  cat "${f%.rc}"
  [ "$(cat "$f")" = 0 ] || failed=1
done
[ $failed = 0 ] && echo "ALL PASSED" || echo "SOME FAILED"
exit $failed
