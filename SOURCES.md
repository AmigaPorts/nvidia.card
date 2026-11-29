# Source and license record

The Picasso96 card targets the GeForce 8600 GT (G84). The GM206 code is diagnostic.
No GPL NVIDIA implementation is imported.

Read-only source reference: AROS commit
`3793aefc6f2d8498b9629eec852e1613cf69f21f`, under
[`workbench/hidds/nouveau`](https://github.com/aros-development-team/AROS/tree/3793aefc6f2d8498b9629eec852e1613cf69f21f/workbench/hidds/nouveau).

* `src/gm206.c` adapts the register-state reads in
  `drm/nouveau/nvkm/engine/disp/headgf119.c` and `headnv50.c`. Both files have
  explicit MIT notices, copyright 2017 Red Hat Inc., author Ben Skeggs.
  Their notice is retained in the derived file. Linux/NVKM object dependencies
  are replaced by the driver's internal register transport, backed by the
  public Amiga PCI library.
* `drm/nouveau/nvkm/engine/device/base.c` and `disp/gm200.c` establish the GM206
  chipset number and selection of the GF119 head implementation. The older
  AROS `nvidia` driver covers earlier chipsets and is not this backend.
* `src/display_mode.c` adapts progressive timing conversion and timing/view/output
  methods from `drm/nouveau/dispnv50/head.c` and `head907d.c`, with their explicit
  MIT notice, copyright 2018 Red Hat Inc., retained. The GM206 core-channel
  selection of these methods was checked through `core.c`, `core917d.c`,
  `head917d.c` and `nvkm/engine/disp/rootgm200.c`. The encoder uses a bounded
  little-endian byte stream instead of Linux/DRM objects or command submission.
* `cmake/verstring.cmake` retains Michal Schulz's MPL-2.0 notice and follows
  the existing Emu68 tools projects. The local VideoCore.card reference is
  commit `8deb024c6991be89c5f389f405fa4f39660e73ce`.
* `src/g84.c` and `src/scanout.c` use the MIT-licensed display, DCB and DDC sequences from NVIDIA’s `g80_display.c`, `g80_output.c`, `g80_sor.c` and `g80_driver.c` in [xf86-video-nv 2.1.24](https://www.x.org/releases/individual/driver/xf86-video-nv-2.1.24.tar.xz). The NVIDIA notice is in COPYING.NVIDIA. G84 raster position and armed blanking registers also follow the MIT-licensed `headnv50.c` above. PRAMIN shadow validity follows `nvkm/subdev/bios/shadowramin.c`, copyright 2012 Red Hat Inc., under the same MIT notice.
* The remaining current source, build and test files are independently written
  MPL-2.0 code. PCI access uses the existing `pcie.library` SDK, not the GPL
  rondoval implementation.

Per-file license checks remain required when adding display-channel, BIOS,
connector or acceleration code; a directory-level license summary is not a
substitute for these checks. Ship this record and the applicable source notices
with derived distributions.
