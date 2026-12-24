# Patchwyrm

A virtual audio cable for Windows, macOS and Linux. Apps play to the
**Patchwyrm** output, and other apps record the same audio from the
**Patchwyrm** input. You can also mix in a real input, such as your
microphone, with separate levels for each side.

```
 app audio ──► Patchwyrm (output) ──► × app level ──┐
                                                    + ──► Patchwyrm (input) ──► call, recorder, stream
 microphone ─► patchwyrm run --mic ─► × mic level ──┘
```

The cable runs at 48 kHz stereo; the operating system converts for apps that
use anything else.

## Status

Early: version 0.2.

| Platform | Needs | How it works | Tested |
|---|---|---|---|
| Linux | PipeWire 1.0+ | User-space sink and source | End to end, in CI, and with desktop apps [in a container](tests/docker/README.md) |
| macOS | Tahoe 26.5.1+ | User-space Core Audio HAL plug-in | **Not yet compiled or tested** |
| Windows x64 | 11 26H2+ (build 26300) | Kernel-mode WaveRT driver | In a Hyper-V machine under Driver Verifier: audio, levels, exclusive mode, reinstall. **Not yet on real hardware** |

**Try the Windows driver in a virtual machine first.** A bug in a kernel driver
can crash the whole system.

## Download

[Releases](https://github.com/stroebs/patchwyrm/releases) has builds for Linux
x64 and Windows x64. The Windows driver there is unsigned, so it is only for
test machines: follow [docs/windows.md](docs/windows.md).

## Use

`patchwyrm-ui` opens a small window with a level, a mute and a meter for each
side, and a list of inputs to mix in. It remembers its settings.

The `patchwyrm` command does the same in a terminal. Use one or the other:

```
patchwyrm devices                                  # inputs you can mix in
patchwyrm run --mic default --mic-level -6         # cable plus microphone
patchwyrm run --mic "H Series" --app-level -12
```

While it runs, type `app -6`, `mic +3`, `mute mic`, `unmute mic`, `levels` or
`quit`. Levels are in dB, from -90 (silent) to +12.

On Windows and macOS the cable works as soon as the driver is installed; the
window or `patchwyrm run` is only needed for the mix and the levels. On Linux
the window or `patchwyrm run` *is* the device, so keep one of them open;
[`drivers/linux/patchwyrm.service`](drivers/linux/patchwyrm.service) does that.

## Build and install

- **Linux:** install `cmake`, `pkg-config` and `libpipewire-0.3-dev` (or your
  distribution's equivalent), then
  `cmake -B build && cmake --build build && cmake --install build --prefix ~/.local`.
  For the window, also install `xorg-dev`, `libwayland-dev`, `libxkbcommon-dev` and
  `libgl-dev`, and add `-DPATCHWYRM_UI=ON` to the first command.
- **macOS:** `cmake -B build && cmake --build build`, then
  `sh scripts/install-macos.sh build/Patchwyrm.driver`. It asks for your
  password and briefly restarts system audio. Giving the plug-in to other people
  requires a Developer ID signature and notarization.
- **Windows:** see [docs/windows.md](docs/windows.md). Windows only loads
  drivers signed by Microsoft, or test-signed ones on a machine set up for that.

## How it fits together

- [`core/`](core/include/patchwyrm): the mixing engine the Windows driver
  compiles (integer C), and the resampler and drift control used by the bridge.
- [`drivers/`](drivers): the Windows driver, the macOS plug-in, the Linux service.
- [`bridge/`](bridge): the `patchwyrm` command and the `patchwyrm-ui` window, which
  is built with [Dear ImGui](https://github.com/ocornut/imgui) and [GLFW](https://www.glfw.org).
- [`tests/`](tests): unit tests and the end-to-end tests.

A microphone and the cable run on different clocks, which drift apart by a few
milliseconds a minute. On Windows and macOS the bridge measures how full its
buffer is and resamples very slightly to hold it steady. PipeWire does this itself.

## Limits

- 48 kHz stereo only, and one input mixed in at a time.
- Mixing hard-clips at full scale. If `levels` shows an output peak of 0 dB,
  turn something down.
- macOS shows no meter for app audio.
- Bridged audio passes through a buffer of about 20 ms on Windows and 32 ms on
  macOS, on top of the input device's own latency.
- Whatever plays to Patchwyrm can be recorded by any app that is allowed to use
  audio inputs, as with any virtual cable.

## License

[MIT](LICENSE)
