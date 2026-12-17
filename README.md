# nvidia.card

Picasso96 driver for AmigaOS 3.x. Both cards support RGB565 and 32-bit BGRA
display modes, hardware rectangle fills and copies, and textured 3D rendering.

| Card | PCI ID | Supported output |
|---|---|---|
| GeForce 8600 GT (G84) | `10de:0402` | Digital DVI |
| GeForce GTX 960 (GM206) | `10de:1401` | HDMI, including 1920×1080 |

Install `nvidia.card` in `LIBS:Picasso96/` and set `BOARDTYPE=nvidia` in the
Picasso96 monitor tooltypes. The driver and `NvidiaInfo` open `pcie.library`
or [`bcmpcie.library`](https://github.com/rondoval/emu68-pcie-library) version 2 or later.
On PiStorm, keep the Pi PCI stack. Run `NvidiaInfo PCI` to check the library,
device ID and BAR assignments without claiming the GPU or reading its registers.
PiStorm hardware testing is pending.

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

On the GTX 960, activating an HDMI mode publishes the monitor's audio capabilities
to the NVIDIA HD Audio codec. The separate `hdaudio.audio` AHI driver provides stereo playback.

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
