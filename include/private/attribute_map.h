/* SPDX-License-Identifier: MPL-2.0 */
#ifndef GM206_RTG_ATTRIBUTE_MAP_H
#define GM206_RTG_ATTRIBUTE_MAP_H

#include <nvidia/program.h>

enum { RTG_ATTRIBUTE_COUNT = 16, RTG_ATTRIBUTE_UNUSED = UINT8_MAX };

static unsigned attributeColumns(uint32_t type)
{
    switch (type) {
        case 0x8b5a: case 0x8b65: case 0x8b66: return 2;
        case 0x8b5b: case 0x8b67: case 0x8b68: return 3;
        case 0x8b5c: case 0x8b69: case 0x8b6a: return 4;
        default: return 1;
    }
}

static bool mapRtgAttributes(const struct NvidiaProgram* program, uint8_t slots[RTG_ATTRIBUTE_COUNT])
{
    for (unsigned i = 0; i < RTG_ATTRIBUTE_COUNT; ++i) {
        slots[i] = RTG_ATTRIBUTE_UNUSED;
    }

    uint32_t occupied = 0;
    for (uint32_t i = 0; i < program->symbol_count; ++i) {
        struct NvidiaProgramSymbol symbol;
        if (!getNvidiaProgramSymbol(program, i, &symbol) || symbol.kind != NVIDIA_ATTRIBUTE) {
            continue;
        }

        unsigned count = attributeColumns(symbol.type) * symbol.array_size;
        if (!count || symbol.vertex >= RTG_ATTRIBUTE_COUNT || symbol.location >= RTG_ATTRIBUTE_COUNT ||
            count > RTG_ATTRIBUTE_COUNT - symbol.vertex || count > RTG_ATTRIBUTE_COUNT - symbol.location) {
            return false;
        }
        uint32_t mask = ((UINT32_C(1) << count) - 1) << symbol.vertex;
        if (occupied & mask) {
            return false;
        }
        occupied |= mask;
        for (unsigned column = 0; column < count; ++column) {
            if (slots[symbol.location + column] != RTG_ATTRIBUTE_UNUSED) {
                return false;
            }
            slots[symbol.location + column] = symbol.vertex + column;
        }
    }

    // The SPH's native fetch mask must be covered by compiler reflection.
    for (unsigned i = 0; i < RTG_ATTRIBUTE_COUNT; ++i) {
        unsigned width = (program->vertex.image[24 + i / 2] >> ((i % 2) * 4)) & 15;
        if (width && !(occupied & (1u << i))) {
            return false;
        }
    }
    return true;
}

#endif
