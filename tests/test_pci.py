#!/usr/bin/env python3
# SPDX-License-Identifier: MPL-2.0
"""Test PCI client call semantics; the Docker cross-build checks the actual 68k ABI."""
from pathlib import Path
import os
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
headers = {
    # Pointer-width tags allow the host fixture to pass its stack addresses.
    # These declarations are test-only, not exported ABI headers.
    "exec/types.h": """#pragma once
#include <stdint.h>
#include <stddef.h>
typedef uintptr_t ULONG;
typedef unsigned char UBYTE;
typedef unsigned short UWORD;
typedef int BOOL;
typedef void* APTR;
#define TRUE 1
#define FALSE 0
""",
    "exec/nodes.h": """#pragma once
#include <exec/types.h>
struct Node { UBYTE* ln_Name; };
""",
    "proto/exec.h": """#pragma once
#include <exec/types.h>
struct ExecBase;
struct Library* mockOpen(struct ExecBase*, const char*, ULONG);
#define OpenLibrary(name,version) mockOpen(SysBase,name,version)
""",
    "proto/pcie.h": """#pragma once
#include <exec/nodes.h>
#include <libraries/openpci.h>
struct Library { int unused; };
struct TagItem { ULONG ti_Tag, ti_Data; };
#define TAG_DONE 0
ULONG mockGet(struct Library*, struct pci_dev*, struct TagItem*);
BOOL mockSet(struct Library*, struct pci_dev*, struct TagItem*);
UWORD mockConfig(struct Library*, UBYTE, struct pci_dev*);
APTR mockTranslate(struct Library*, APTR, struct pci_dev*);
APTR mockObtain(struct Library*, struct pci_dev*, ULONG, ULONG);
void mockRelease(struct Library*, struct pci_dev*, APTR);
ULONG mockRead(struct Library*, APTR);
void mockMmioWrite(struct Library*, APTR, ULONG);
#define GetBoardAttrsA(d,t) mockGet(PCIEBase,d,t)
#define SetBoardAttrsA(d,t) mockSet(PCIEBase,d,t)
void mockWriteConfig(struct Library*, UBYTE, UWORD, struct pci_dev*);
#define pci_write_config_word(r,v,d) mockWriteConfig(PCIEBase,r,v,d)
#define pci_read_config_word(r,d) mockConfig(PCIEBase,r,d)
#define pci_logic_to_physic_addr(a,d) mockTranslate(PCIEBase,a,d)
#define ObtainPCIRegion(d,a,n) mockObtain(PCIEBase,d,a,n)
#define ReleasePCIRegion(d,a) mockRelease(PCIEBase,d,a)
UBYTE mockByteRead(struct Library*, APTR);
void mockByteWrite(struct Library*, APTR, UBYTE);
#define pci_inb(a) mockByteRead(PCIEBase,a)
#define pci_outb(v,a) mockByteWrite(PCIEBase,a,v)
#define pci_inl(a) mockRead(PCIEBase,a)
#define pci_outl(v,a) mockMmioWrite(PCIEBase,a,v)
""",
}
sdk = os.environ.get("PCIE_INCLUDE_DIR")
if not sdk:
    candidates = sorted((root / "external" / "pcie.library").glob("*/include"))
    if not candidates:
        raise SystemExit("Configure the project first or set PCIE_INCLUDE_DIR to the pcie.library SDK.")
    sdk = str(candidates[0])

with tempfile.TemporaryDirectory(prefix="nvidia-pci-") as directory:
    build = Path(directory)
    for name, content in headers.items():
        path = build / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content)
    output = build / "pci_test"
    subprocess.run([
        os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
        "-g", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
        "-I", str(build), "-I", str(root / "include/private"),
        "-I", sdk,
        str(root / "src/pci.c"), str(root / "tests/pci_test.c"), "-o", str(output),
    ], check=True)
    subprocess.run([str(output)], check=True)
