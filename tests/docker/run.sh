#!/bin/sh
# Builds the image and starts the desktop, or runs the automated tests.
# usage: run.sh [test]
# PORT=6080 chooses the port on 127.0.0.1. HOST_AUDIO=1 (WSLg only) connects the
# desktop's "Speakers" to the host's.
set -eu
cd "$(dirname "$0")/../.."
port=${PORT:-6080}
docker build -t patchwyrm-desktop -f tests/docker/Dockerfile .
common="--rm --init --cap-drop ALL --security-opt no-new-privileges"
[ -t 0 ] && common="$common -it"
if [ "${1:-}" = test ]; then
  exec docker run $common patchwyrm-desktop sh /src/tests/docker/test.sh
fi
if [ "${HOST_AUDIO:-0}" = 1 ]; then
  [ -S /mnt/wslg/PulseServer ] || { echo "HOST_AUDIO needs WSLg's /mnt/wslg/PulseServer" >&2; exit 1; }
  common="$common -v /mnt/wslg/PulseServer:/run/host-pulse"
fi
exec docker run $common --name patchwyrm-desktop -e PORT="$port" -p "127.0.0.1:$port:6080" patchwyrm-desktop
