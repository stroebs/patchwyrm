# A desktop in a browser with PipeWire inside, for trying Patchwyrm on Linux.
# Start it with run.sh; see README.md.
FROM ubuntu:24.04 AS base
ENV DEBIAN_FRONTEND=noninteractive

# The published release, checked against its own checksum file.
FROM base AS release
ARG RELEASE=v0.1.0
ADD https://github.com/stroebs/patchwyrm/releases/download/${RELEASE}/patchwyrm-linux-x64.tar.gz /dl/
ADD https://github.com/stroebs/patchwyrm/releases/download/${RELEASE}/SHA256SUMS.txt /dl/
ADD --chmod=644 https://raw.githubusercontent.com/stroebs/patchwyrm/${RELEASE}/tests/linux_e2e.py /release/
RUN cd /dl && grep ' [ *]\?patchwyrm-linux-x64.tar.gz$' SHA256SUMS.txt > sum && sha256sum -c sum \
 && tar -xzf patchwyrm-linux-x64.tar.gz --strip-components=1 --one-top-level=/release --no-same-owner

# A build from this checkout, the way CI does it.
FROM base AS build
RUN apt-get update && apt-get install -y --no-install-recommends ca-certificates cmake g++ make pkg-config \
      libpipewire-0.3-dev xorg-dev libwayland-dev libxkbcommon-dev libgl-dev
WORKDIR /src
COPY CMakeLists.txt ./
COPY core core
COPY bridge bridge
COPY drivers/linux drivers/linux
COPY tests/*.cpp tests/
RUN cmake -B build -DPATCHWYRM_UI=ON -DCMAKE_EXE_LINKER_FLAGS="-static-libstdc++ -static-libgcc" && cmake --build build -j
COPY tests/docker/virtual_mic.cpp /mic/
RUN g++ -O2 /mic/virtual_mic.cpp -o /mic/virtual-mic $(pkg-config --cflags --libs libpipewire-0.3)

FROM base
RUN apt-get update && apt-get install -y --no-install-recommends \
      pipewire pipewire-bin pipewire-pulse pipewire-alsa pipewire-jack wireplumber pulseaudio-utils dbus dbus-x11 \
      tigervnc-standalone-server tigervnc-tools novnc websockify python3 cmake \
      xfce4-session xfce4-panel xfwm4 xfdesktop4 xfce4-settings xfce4-terminal xfce4-pulseaudio-plugin thunar \
      adwaita-icon-theme elementary-xfce-icon-theme fonts-dejavu-core x11-utils xdotool scrot libgl1 libgl1-mesa-dri \
      pavucontrol qpwgraph audacity vlc \
 && rm -rf /var/lib/apt/lists/* \
 && useradd -m -u 1000 -s /bin/bash wyrm 2>/dev/null || usermod -l wyrm -d /home/wyrm -m ubuntu; \
    id wyrm && install -d -m 700 -o 1000 -g 1000 /run/user/1000 && install -d -m 1777 /tmp/.X11-unix
COPY --from=build --chown=1000:1000 /src /src
COPY --from=build /mic/virtual-mic /usr/local/bin/
COPY --from=release /release /opt/patchwyrm-release
COPY tests/linux_e2e.py /src/tests/
COPY tests/docker /src/tests/docker
RUN ln -s /src/build/patchwyrm /src/build/patchwyrm-ui /usr/local/bin/ \
 && install -Dm644 /src/drivers/linux/patchwyrm-ui.desktop -t /usr/share/applications \
 && ln -s /opt/patchwyrm-release/patchwyrm /usr/local/bin/patchwyrm-release \
 && install -Dm644 /src/tests/docker/patchwyrm.desktop /etc/xdg/autostart/patchwyrm.desktop
# WirePlumber's Bluetooth monitor needs systemd-logind and exits without it.
RUN mkdir -p /etc/wireplumber/bluetooth.lua.d \
 && echo 'bluez_monitor.enabled = false; bluez_midi_monitor.enabled = false' \
      > /etc/wireplumber/bluetooth.lua.d/80-disable.lua
RUN python3 -c "import sys; sys.path.insert(0, '/src/tests'); from linux_e2e import tone; tone('/home/wyrm/tone-440.wav', 440, 0.5, 120)"
USER 1000
ENV HOME=/home/wyrm USER=wyrm XDG_RUNTIME_DIR=/run/user/1000 LANG=C.UTF-8
WORKDIR /home/wyrm
EXPOSE 6080
CMD ["sh", "/src/tests/docker/desktop.sh"]
