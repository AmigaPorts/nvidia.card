#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Exercise the GPU firmware reader, initialization and command encoders on the host."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix="nvidia-gm206-") as directory:
    for source in (
        "program", "gm206_program_layout", "gm206", "gm206_2d", "gm206_ce", "gm206_vm", "gm206_hdmi", "gm206_firmware", "gm206_gr_firmware",
        "gm206_clock", "gm206_acr", "gm206_gr", "gm206_grctx", "gm206_3d", "gm206_index", "gm206_queued", "gm206_texture",
        "gm206_vram", "gm206_channel", "gm206_output", "gm206_audio", "gm206_post", "display_mode", "g84", "devinit", "pll", "post",
    ):
        implementation = "gm206_3d" if source in ("gm206_index", "gm206_queued") else source
        output = Path(directory) / source
        subprocess.run([
            os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
            "-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            "-I", str(root / "include"), "-I", str(root / "include/private"), str(root / f"src/{implementation}.c"),
            *([str(root / f"src/{name}.c") for name in ("gm206", "gm206_vram", "gm206_vm", "gm206_channel",
                "gm206_post", "gm206_rom", "gm206_firmware", "gm206_gr_firmware", "display_mode", "post",
                "devinit", "pll")] if source == "gm206_acr" else []),
            *([str(root / "src/gm206_dp.c")] if source in ("gm206_output", "gm206_channel", "gm206_acr", "post", "gm206_hdmi") else []),
            *([str(root / "src/gm206_rom.c")] if source in ("gm206_hdmi", "gm206_firmware") else []),
            *([str(root / "src/gm206.c"), str(root / "src/gm206_rom.c"), str(root / "src/gm206_firmware.c")]
              if source == "gm206_post" else []),
            *([str(root / "src/devinit.c"), str(root / "src/pll.c")] if source == "post" else []),
            *([str(root / f"src/{name}.c") for name in ("gm206_vram", "display_mode", "post", "devinit", "pll")]
              if source == "gm206_channel" else []),
            *([str(root / f"src/{name}.c") for name in ("gm206", "gm206_rom", "gm206_firmware", "gm206_hdmi",
                                                         "display_mode", "pll", "post", "devinit", "gm206_audio", "hdmi_edid")]
              if source == "gm206_output" else []),
            *([str(root / "src/hdmi_edid.c")] if source == "gm206_audio" else []),
            *([str(root / f"src/{name}.c") for name in ("gm206_fifo", "gm206_vm")] if implementation in ("gm206_ce", "gm206_3d") else []),
            *([str(root / "src/gm206_vm.c")] if source == "gm206_grctx" else []),
            *([str(root / "src/gm206_texture.c")] if implementation == "gm206_3d" else []),
            str(root / f"tests/{source}_test.c"), "-o", str(output),
        ], check=True)
        subprocess.run([str(output)], check=True)
