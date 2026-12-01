/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdbool.h>
#include "registers.h"

struct Gm206VramPartition {
    uint32_t size_mib;
    unsigned ltc_count;
};

struct Gm206VramRange {
    uint64_t start, size;
};

struct Gm206Vram {
    unsigned partition_count;
    struct Gm206VramPartition partitions[32];
    uint64_t total;
    struct Gm206VramRange normal, mixed;
};

// Probe after DEVINIT. Ranges are GPU physical extents after the VGA/VBIOS
// reservations. An allocator must also exclude existing scanout, instance
// memory, protected regions and any other live allocations. Mixed memory
// may have engine-specific restrictions. Output is updated only on success.
bool readGm206Vram(const struct NvidiaRegisters* registers, struct Gm206Vram* vram);
