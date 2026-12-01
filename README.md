# nvidia.card

Picasso96 driver for AmigaOS 3.x. Both cards support RGB565 and 32-bit BGRA
display modes, hardware rectangle fills and copies, and textured 3D rendering.

| Card | PCI ID | Supported output |
|---|---|---|
| GeForce 8600 GT (G84) | `10de:0402` | Digital DVI |
| GeForce GTX 960 (GM206) | `10de:1401` | HDMI, including 1920×1080 |

Install `nvidia.card` in `LIBS:Picasso96/` and set `BOARDTYPE=nvidia` in the
Picasso96 monitor tooltypes. Requires Picasso96 and `pcie.library` 2.0 or
later. Use `NvidiaInfo` to inspect the card and its output routing.

For textured 3D, install `minigl.library` in `LIBS:`. The GTX 960 fetches
vertices by DMA and accelerates overlapping framebuffer copies for scrolling.
For GTX 960 3D, copy `acr/` and `gr/` from the `linux-firmware`
package's `nvidia/gm206/` directory into `DEVS:Firmware/nvidia/gm206/`.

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
