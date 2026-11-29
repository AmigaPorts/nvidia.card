# nvidia.card

Picasso96 driver for the GeForce 8600 GT (G84, PCI ID `10de:0402`). The driver discovers a digital DVI monitor through the card’s firmware and DDC, programs progressive single-link modes and exposes linear 16- and 32-bit surfaces. Picasso96 supplies software drawing. Physical display validation is in progress.

Build the `nvidia.card` and `NvidiaInfo` targets with the m68k-amigaos CMake toolchain. Install the card in `LIBS:Picasso96/`. The standalone `NvidiaInfo` AmigaShell command reports G84 firmware routing and can also inspect GM206 display registers.

See [SOURCES.md](SOURCES.md) for source and license notices.
