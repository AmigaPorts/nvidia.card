#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Copy the GTX 960 graphics firmware from a linux-firmware source checkout."""
import argparse
from pathlib import Path
from shutil import copyfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("source", type=Path, help="linux-firmware root containing WHENCE and nvidia/")
parser.add_argument("destination", type=Path, help="new directory for the gm206 tree")
args = parser.parse_args()
source = args.source.resolve()
files = {}
for row in (source / "WHENCE").read_text().splitlines():
    fields = row.split()
    if len(fields) < 2 or fields[0] not in ("Link:", "File:"):
        continue
    path = Path(fields[1])
    if path.parent not in (Path("nvidia/gm206/acr"), Path("nvidia/gm206/gr")) or path.suffix != ".bin":
        continue
    src = source / path
    if fields[0] == "Link:":
        if len(fields) != 4 or fields[2] != "->":
            parser.error("Unknown WHENCE link format")
        src = src.parent / fields[3]
    src = src.resolve()
    if source / "nvidia" not in src.parents or not src.is_file() or not src.stat().st_size:
        parser.error(f"Missing or invalid firmware file {src}")
    files[Path(path.parent.name) / path.name] = src
if len(files) != 15:
    parser.error(f"Expected 15 GM206 graphics firmware files, found {len(files)}")
args.destination.mkdir(parents=True, exist_ok=False)
for relative, src in files.items():
    out = args.destination / relative
    out.parent.mkdir(exist_ok=True)
    copyfile(src, out)
print(f"Prepared {len(files)} files. Copy acr and gr into DEVS:Firmware/nvidia/gm206/ and reboot.")
