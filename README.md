# nvidia.card

Picasso96 driver for AmigaOS 3.x. Both cards support RGB565 and 32-bit BGRA
display modes, hardware rectangle fills and copies, and textured 3D rendering.

| Card | PCI ID | Supported output |
|---|---|---|
| GeForce 8600 GT (G84) | `10de:0402` | Digital DVI |
| GeForce GTX 960 (GM206) | `10de:1401` | HDMI, digital DVI and DisplayPort (SST) |

GTX 960 hotplug, DVI and native DisplayPort are experimental. The card can
register without a monitor. It drives one display at a time and keeps the
current output until disconnected. Reconnect a monitor that supports the
selected screen mode. HDMI at 1920×1080 was verified with the previous driver.

Install `nvidia.card` in `LIBS:Picasso96/` and set `BOARDTYPE=nvidia` in the
Picasso96 monitor tooltypes. The driver and `NvidiaInfo` open `pcie.library`
or [`bcmpcie.library`](https://github.com/rondoval/emu68-pcie-library) version 2 or later.
On PiStorm, keep the Pi PCI stack. Run `NvidiaInfo PCI` to check the library,
device ID and BAR assignments without claiming the GPU or reading its registers.
Run `NvidiaInfo PORTS` before starting the monitor to inspect digital connectors
and EDID. An A1200 PiStorm user reported working GTX 960 video with 1.13,
pink artifacts in Workbench and lockups in games using GL.

When the monitor supplies EDID, the driver publishes it as
`ENV:P96-<board>-<unit>.edid`. `P96Modes` reads it automatically and adds
screen modes for an existing board profile to a new Picasso96 settings file.
Use the profile's board name when generating modes. [P96Modes source](https://github.com/AmigaPorts/P96Modes)

```text
P96Modes DEVS:Picasso96Settings RAM:Picasso96Settings.new ALL BOARD="GTX 960"
```

For GTX 960 3D, install [rtg3d.library](https://github.com/AmigaPorts/rtg3d.library/releases),
`gm206glslc` and your choice of MiniGL, GLES2 or GLES3 in `LIBS:` before
loading the monitor. Both GLES archives include `gm206glslc`. The GTX 960 fetches
vertices by DMA and accelerates overlapping framebuffer copies for scrolling.
The GTX 960 programmable interface supports compiled vertex and fragment
shaders and uniforms. The GLES libraries use independent texture bindings for
each shader stage (1.4), 24-bit depth and two-sided 8-bit stencil (1.5),
and GPU uploads and trilinear filtering of RGBA8 mipmaps (1.6). The SDK
includes the shader reflection reader and its headers.

Version 1.11 supports GPU-resident vertex streams, queued indexed draws and
masked clears with completion fences, and front- and back-face culling.

For GTX 960 3D, copy `acr/` and `gr/` from the `linux-firmware`
package's `nvidia/gm206/` directory into `DEVS:Firmware/nvidia/gm206/`.
Use all 15 uncompressed files. A source checkout has six files under GM206
and nine links to GM200 listed in `WHENCE`. On the host, run
`python3 prepare-gm206.py /path/to/linux-firmware gm206` to resolve the links.

On the GTX 960, activating an HDMI mode publishes the monitor's audio capabilities
to the NVIDIA HD Audio codec. The separate [hdaudio.audio](https://github.com/AmigaPorts/hdaudio.audio/releases)
AHI driver provides stereo playback.

## NvidiaControl

Run `NvidiaControl` for PCIe, Picasso96 memory, display and engine status.
Live driver readings require 1.15 or later. Temperature requires an enabled
GTX 960 sensor. Save and Use set the sampling interval and log groups.
Export Log writes up to 60 samples to `RAM:NvidiaControl.log`.
Version 1.16 reads GTX 960 core and memory clocks from the clock registers.
`--` indicates an unavailable or unstable reading. The driver does not change
power profiles.

`NvidiaControl CHECK > RAM:NvidiaCheck.txt` checks the public screen's
RTG3D provider and the GTX 960 installation without starting a 3D context.
It also works with older drivers.

## Building

Use the m68k-amigaos toolchain with the AmigaOS SDK, Picasso96 developer headers,
`sfdc`, CMake, Git and `xxd`.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$PWD/install" \
    -DM68K_CPU=custom -DM68K_FPU=custom -DM68K_CRT=custom
cmake --build build --parallel
cmake --build build --target install
```

## License

MPL-2.0 with MIT-licensed hardware routines. [Sources and notices](SOURCES.md).
