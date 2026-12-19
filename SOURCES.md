# Sources and licenses

The Amiga driver and build files use MPL-2.0. Resident organization follows
[VideoCore.card](https://github.com/michalsc/VideoCore.card/tree/8deb024c6991be89c5f389f405fa4f39660e73ce).
The project uses the public `pcie.library` SDK.

| Hardware code | Source | Notice |
|---|---|---|
| G84 display, DCB and DDC | NVIDIA’s `g80_display.c`, `g80_output.c`, `g80_sor.c` and `g80_driver.c` in [xf86-video-nv 2.1.24](https://www.x.org/releases/individual/driver/xf86-video-nv-2.1.24.tar.xz) | [NVIDIA MIT](COPYING.NVIDIA) |
| G84 ROM access and VRAM size | Nouveau `bios/shadowrom.c`, `bios/shadowramin.c`, `pci/base.c` and `fb/ramnv50.c` at [fe6ff8d](https://github.com/torvalds/linux/tree/fe6ff8d5d675c01793b9f051d16055dd4aa75244/drivers/gpu/drm/nouveau/nvkm/subdev) | [Red Hat MIT](COPYING.MIT) |
| GM206 HDMI discovery and DDC | [NVIDIA DCB 4.x](https://download.nvidia.com/open-gpu-doc/DCB/2/DCB-4.x-Specification.html) and Nouveau `busgf119.c`, `padgm200.c`, `shadowrom.c` and `shadowramin.c` at [fe6ff8d](https://github.com/torvalds/linux/tree/fe6ff8d5d675c01793b9f051d16055dd4aa75244/drivers/gpu/drm/nouveau/nvkm/subdev) | [Red Hat MIT](COPYING.MIT) |
| GM206 firmware images and PMU startup | Nouveau [BIOS parser](https://github.com/torvalds/linux/tree/fe6ff8d5d675c01793b9f051d16055dd4aa75244/drivers/gpu/drm/nouveau/nvkm/subdev/bios), [DEVINIT](https://github.com/torvalds/linux/blob/fe6ff8d5d675c01793b9f051d16055dd4aa75244/drivers/gpu/drm/nouveau/nvkm/subdev/devinit/gm200.c) and [Falcon](https://github.com/torvalds/linux/blob/fe6ff8d5d675c01793b9f051d16055dd4aa75244/drivers/gpu/drm/nouveau/nvkm/falcon/gm200.c) | [Red Hat MIT](COPYING.MIT) |
| GM206 copy engine, FIFO and GPU page tables | NVIDIA [Maxwell copy engine](https://github.com/NVIDIA/open-gpu-kernel-modules/blob/515.43.04/kernel-open/nvidia-uvm/uvm_maxwell_ce.c) and [B0B5 methods](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/dma-copy/clb0b5.h), Nouveau [FIFO and MMU](https://github.com/aros-development-team/AROS/tree/3793aefc6f2d8498b9629eec852e1613cf69f21f/workbench/hidds/nouveau/drm/nouveau/nvkm) and `nouveau_copya0b5.c` in [xf86-video-nouveau 1.0.18](https://www.x.org/releases/individual/driver/xf86-video-nouveau-1.0.18.tar.xz) | [NVIDIA MIT](COPYING.NVIDIA) and [Red Hat MIT](COPYING.MIT) |
| GM206 core and memory clock readback | [nvdriver](https://github.com/nvdriver/nvdriver/tree/16895dc2c3cf3752a4236aa6b697c8787b135dd5/src/nvidia/src/gpu) `maxwell_clock.rs`, `gm107_clock.rs` and `pmu_level.rs` | [MIT](COPYING.MIT) |
| GM206 sensor readback | Nouveau [therm/g84.c, therm/gm200.c and fuse/gm107.c](https://github.com/torvalds/linux/tree/fe6ff8d5d675c01793b9f051d16055dd4aa75244/drivers/gpu/drm/nouveau/nvkm/subdev) | [MIT](COPYING.MIT) |
| GM206 VRAM topology | Nouveau [ramgf100.c, ramgm107.c and ramgm200.c](https://github.com/aros-development-team/AROS/tree/3793aefc6f2d8498b9629eec852e1613cf69f21f/workbench/hidds/nouveau/drm/nouveau/nvkm/subdev/fb) | [Red Hat MIT](COPYING.MIT) |
| GM206 2D, shaders and graphics firmware | NVIDIA [2D class 902D](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/twod/cl902d.h) and [Maxwell texture descriptors](https://github.com/NVIDIA/open-gpu-doc/blob/master/classes/3d/clb197tex.h), Nouveau `nvc0_exa.c` and NV110 shader headers in [xf86-video-nouveau 1.0.18](https://www.x.org/releases/individual/driver/xf86-video-nouveau-1.0.18.tar.xz), and [GM200 graphics engine](https://github.com/torvalds/linux/blob/fe6ff8d5d675c01793b9f051d16055dd4aa75244/drivers/gpu/drm/nouveau/nvkm/engine/gr/gm200.c) | [NVIDIA MIT](COPYING.NVIDIA), [Nouveau MIT](COPYING.NOUVEAU) and per-file MIT notices |
| G84 and GM206 display readback, GM206 timing encoder | `headnv50.c`, `headgf119.c`, `dispnv50/head.c` and `head907d.c` in [AROS Nouveau at 3793aef](https://github.com/aros-development-team/AROS/tree/3793aefc6f2d8498b9629eec852e1613cf69f21f/workbench/hidds/nouveau) | [Red Hat MIT](COPYING.MIT) |

The GM206 display channel follows Nouveau’s `dispnv50/disp.c` and `coregf119.c` in the AROS revision above. The protected VRAM range, output sequencing and scanout LUT follow `acr/gm200.c`, `disp/nv50.c` and `dispnv50/head907d.c` in [Nouveau at fe6ff8d](https://github.com/torvalds/linux/tree/fe6ff8d5d675c01793b9f051d16055dd4aa75244/drivers/gpu/drm/nouveau). [Red Hat MIT](COPYING.MIT)

The install and release archives include these notices and the [MPL-2.0 license](LICENSE).

The G84 3D context generator uses Nouveau's [ctxnv50.c and ctxnv40.h](https://github.com/torvalds/linux/tree/fe6ff8d5d675c01793b9f051d16055dd4aa75244/drivers/gpu/drm/nouveau/nvkm/engine/gr).
Shader setup follows [xf86-video-nouveau 1.0.18](https://www.x.org/releases/individual/driver/xf86-video-nouveau-1.0.18.tar.xz).
Both use the [MIT license](COPYING.NOUVEAU).
Tiled surfaces, blending and texture-cache control follow [Mesa’s NV50 driver](https://android.googlesource.com/platform/external/mesa3d/+/224e91e39836d3ca31f80df2e0379e55c70574f8/src/gallium/drivers/nouveau/nv50/) under the same MIT license.

GM206 color and depth layouts were checked against Mesa’s MIT-licensed [NIL page kinds](https://gitlab.freedesktop.org/mesa/mesa/-/blob/0826d58109e70c0e78eadec7ebe441c28441edc2/src/nouveau/nil/image.rs) and [NVK render targets](https://gitlab.freedesktop.org/mesa/mesa/-/blob/0826d58109e70c0e78eadec7ebe441c28441edc2/src/nouveau/vulkan/nvk_cmd_draw.c), by Collabora and Red Hat.

GM206 CPU-written vertex DMA uses the coherent HOST aperture, read-only and
volatile PTE fields documented by `gf100_vmm_aper` and `gf100_vmm_valid` in
[Nouveau vmmgf100.c at AROS 3793aef](https://github.com/aros-development-team/AROS/blob/3793aefc6f2d8498b9629eec852e1613cf69f21f/workbench/hidds/nouveau/drm/nouveau/nvkm/subdev/mmu/vmmgf100.c),
under [Red Hat MIT](COPYING.MIT). PCI allocation, translation, bus-master
ownership and CPU cache maintenance use the public pcie.library and Exec APIs.
The legacy vertex-array flush method is deliberately absent: Mesa's
[nvc0_vbo.c](https://github.com/chaotic-cx/mesa-mirror/blob/main/src/gallium/drivers/nouveau/nvc0/nvc0_vbo.c)
restricts it to classes older than GM107. This MIT reference was checked on
2026-12-01; its Christoph Bumiller notice is retained in [COPYING.NOUVEAU](COPYING.NOUVEAU).

## GM206 display hotplug and DisplayPort

The GPIO, AUX, link training, firmware scripts and display supervisor use the
individually MIT-licensed [Nouveau nvkm sources at fe6ff8d](https://github.com/torvalds/linux/tree/fe6ff8d5d675c01793b9f051d16055dd4aa75244/drivers/gpu/drm/nouveau/nvkm).
See `subdev/gpio/gf119.c`, `subdev/i2c/{auxgm200,gm200,padgm200}.c`,
`subdev/bios/{dp,init}.c` and `engine/disp/{dp,g94,gf119,gm107,gm200,nv50}.c`.
Red Hat Inc. copyright and permission notices are in [COPYING.MIT](COPYING.MIT).

## GM206 HDMI audio handoff

`src/gm206_audio.c` adapts display-owned HDMI packet enable and HDA presence/ELD
publication from these individually MIT-licensed Nouveau files at Linux `v6.12`:

- `drivers/gpu/drm/nouveau/nvkm/engine/disp/gf119.c`
  (`gf119_sor_hda_device_entry`, `gf119_sor_hda_hpd`, `gf119_sor_hda_eld`),
  Copyright 2012 Red Hat Inc.
- `drivers/gpu/drm/nouveau/nvkm/engine/disp/gk104.c`
  (`gk104_sor_hdmi_ctrl`, AVI packet register layout), Copyright 2012 Red Hat Inc.
- `drivers/gpu/drm/nouveau/nvkm/engine/disp/gm200.c`
  (GM206 HDA-capability selection and inherited SOR operations), Copyright
  2012 Red Hat Inc.
- `drivers/gpu/drm/nouveau/dispnv50/disp.c`
  (HDMI rekey/audio-packet budget), Copyright 2011 Red Hat Inc.

Source: https://github.com/torvalds/linux/tree/v6.12/drivers/gpu/drm/nouveau
The enclosing Linux repository license does not replace these files' explicit
MIT notices, retained in `COPYING.MIT` and the implementation.

`src/hdmi_edid.c` is an independent bounded EDID/CTA parser. Its ELD field
layout follows MIT-licensed `include/drm/drm_eld.h` at Linux `v6.12`, Copyright
2023 Intel Corporation. Original MIT notice is retained in `COPYING.MIT`.
No Linux HDA driver implementation is used.

NVIDIA's public description of the display/audio ownership boundary:
https://download.nvidia.com/XFree86/gpu-hdmi-audio-document/
The graphics driver supplies monitor presence and ELD to the hardware codec;
the AHI driver accesses only the HDA function. No private guest service or
cross-library graphics register access is introduced.
