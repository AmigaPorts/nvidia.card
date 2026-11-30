#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Exercise the production GM206 readback and command encoder without GPU writes."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix="nvidia-gm206-") as directory:
    for source in ("gm206", "display_mode", "g84", "devinit", "pll", "post"):
        output = Path(directory) / source
        subprocess.run([
            os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
            "-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            "-I", str(root / "include/private"), str(root / f"src/{source}.c"),
            *([str(root / "src/devinit.c"), str(root / "src/pll.c")] if source == "post" else []),
            str(root / f"tests/{source}_test.c"), "-o", str(output),
        ], check=True)
        subprocess.run([str(output)], check=True)
