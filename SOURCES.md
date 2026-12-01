# Sources and licenses

The Amiga driver and build files use MPL-2.0. Resident organization follows
[VideoCore.card](https://github.com/michalsc/VideoCore.card/tree/8deb024c6991be89c5f389f405fa4f39660e73ce).
The project uses the public `pcie.library` SDK.

| Hardware code | Source | Notice |
|---|---|---|
| G84 display, DCB and DDC | NVIDIA’s `g80_display.c`, `g80_output.c`, `g80_sor.c` and `g80_driver.c` in [xf86-video-nv 2.1.24](https://www.x.org/releases/individual/driver/xf86-video-nv-2.1.24.tar.xz) | [NVIDIA MIT](COPYING.NVIDIA) |
| G84 ROM access and VRAM size | Nouveau `bios/shadowrom.c`, `bios/shadowramin.c`, `pci/base.c` and `fb/ramnv50.c` at [fe6ff8d](https://github.com/torvalds/linux/tree/fe6ff8d5d675c01793b9f051d16055dd4aa75244/drivers/gpu/drm/nouveau/nvkm/subdev) | [Red Hat MIT](COPYING.MIT) |
| G84 and GM206 display readback, GM206 timing encoder | `headnv50.c`, `headgf119.c`, `dispnv50/head.c` and `head907d.c` in [AROS Nouveau at 3793aef](https://github.com/aros-development-team/AROS/tree/3793aefc6f2d8498b9629eec852e1613cf69f21f/workbench/hidds/nouveau) | [Red Hat MIT](COPYING.MIT) |

The install and release archives include these notices and the [MPL-2.0 license](LICENSE).

The G84 3D context generator uses Nouveau's [ctxnv50.c and ctxnv40.h](https://github.com/torvalds/linux/tree/fe6ff8d5d675c01793b9f051d16055dd4aa75244/drivers/gpu/drm/nouveau/nvkm/engine/gr).
Shader setup follows [xf86-video-nouveau 1.0.18](https://www.x.org/releases/individual/driver/xf86-video-nouveau-1.0.18.tar.xz).
Both use the [MIT license](COPYING.NOUVEAU).
Tiled surfaces, blending and texture-cache control follow [Mesa’s NV50 driver](https://android.googlesource.com/platform/external/mesa3d/+/224e91e39836d3ca31f80df2e0379e55c70574f8/src/gallium/drivers/nouveau/nv50/) under the same MIT license.
