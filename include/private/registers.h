/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdint.h>

// Internal register transport. The Amiga implementation uses pcie.library's
// little-endian MMIO accessors and an owned ObtainPCIRegion mapping.
struct NvidiaRegisters {
    void* context;
    uint32_t size;
    uint32_t (*read32)(void* context, uint32_t offset);
};
