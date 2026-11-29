# nvidia.card

Picasso96 driver for the GeForce 8600 GT (G84, `10de:0402`) on AmigaOS 3.x.
The driver supports digital DVI and linear RGB565 and 32-bit modes on a board with
initialized video memory. Picasso96 currently supplies software drawing. DVI output
on the PowerEdge R230 is still under test.

Install `nvidia.card` in `LIBS:Picasso96/`. The Picasso96 monitor tooltype is
`BOARDTYPE=nvidia`. Requires Picasso96 and `pcie.library` 2.0 or later.
The included `NvidiaInfo` command reports the GPU and firmware output routing.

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
