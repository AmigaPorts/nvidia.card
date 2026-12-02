/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdbool.h>
#include "gm206.h"

struct Gm206Memory {
    struct NvidiaRegisters bar1;
    void (*write32)(void*, uint32_t, uint32_t);
};

// The GPU uses a page kind as well as a target layout to interpret tiled VRAM.
enum Gm206PageKind {
    GM206_PITCH = 0, GM206_Z16 = 0x01, GM206_Z24S8 = 0x46, GM206_ZF32 = 0x7b, GM206_BLOCK = 0xfe
};

#define GM206_COLOR_VA (UINT64_C(2) << 32)
#define GM206_Z16_VA   (UINT64_C(3) << 32)
#define GM206_ZF32_VA  (UINT64_C(4) << 32)
#define GM206_Z24S8_VA (UINT64_C(5) << 32)

struct Gm206VmMapping {
    uint64_t va, physical, size;
    bool privileged;
    enum Gm206PageKind kind;
};

struct Gm206Vm {
    uint32_t directory, table_bytes;
    uint64_t limit;
    unsigned big_page_shift;
};

// Read the existing global MMU page policy without changing other clients.
unsigned gm206VmBigPageShift(const struct NvidiaRegisters* registers);

// Build a fresh, inactive GM206 address space. The caller owns the BAR1
// backing for all page tables and the physical allocations being mapped.
// Mappings must be in increasing GPU VA order and use 4 KiB aligned ranges.
bool buildGm206Vm(const struct Gm206Memory* memory, uint32_t backing, uint32_t capacity,
    unsigned big_page_shift, const struct Gm206VmMapping* mappings, unsigned count, struct Gm206Vm* vm);

// Join an inactive engine/channel instance to this page directory.
bool joinGm206Vm(const struct Gm206Memory* memory, uint32_t instance, const struct Gm206Vm* vm);

// Replace an existing pitch-linear VRAM range in an inactive address space
// with read-only, coherent system-memory pages. The bus address belongs to
// a PCI DMA allocation, not a CPU pointer. Validate all PTEs before writing;
// the caller retains the allocation and flushes this PDB before activation.
bool mapGm206SystemMemory(const struct Gm206Memory* memory, const struct Gm206Vm* vm,
    uint64_t va, uint64_t bus, uint32_t bytes);

// Drain BAR writes, then invalidate this PDB before activating the engine.
bool flushGm206Vm(const struct Gm206HdmiIo* io, const struct Gm206Vm* vm);

bool mapGm206EmptySystemMemory(const struct Gm206Memory* memory, const struct Gm206Vm* vm,
    uint64_t va, uint64_t bus, uint32_t bytes);
