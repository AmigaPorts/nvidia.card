/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <stdint.h>

// Link Capabilities 2 has a bit per generation. Older ports only advertise
// the maximum in Link Capabilities. Respect the platform's target speed.
static inline unsigned gm206LinkSpeeds(uint32_t vector, unsigned maximum, unsigned target)
{
    if (vector == UINT32_MAX || !target || target > 7) {
        return 0;
    }

    unsigned mask = vector & 0xfe;
    if (!mask) {
        if (!maximum || maximum > 7) {
            return 0;
        }
        mask = (2u << maximum) - 2;
    }
    return mask & ((2u << target) - 2) & 0x0e;
}

// GM206 uses inverse speed codes for its hardware limit and link request.
// Register fields follow Nouveau nvkm/subdev/pci/gk104.c (COPYING.MIT).
static inline unsigned gm206LinkLimit(uint32_t cap, uint32_t features)
{
    unsigned enabled = (cap >> 16) & 3;
    unsigned limit = (cap >> 20) & 3;
    if (cap == UINT32_MAX || features == UINT32_MAX || (features & 0x81) != 0x81 ||
        !(cap & 4) || limit >= 2 || enabled < 2) {
        return 1;
    }
    return enabled == 3 && !limit ? 3 : 2;
}

static inline unsigned gm206LinkRequest(unsigned generation)
{
    return (3u - generation) << 18;
}

static inline unsigned gm206FasterLink(unsigned speeds, unsigned current, unsigned limit)
{
    while (limit > current) {
        if (speeds & (1u << limit)) {
            return limit;
        }
        --limit;
    }
    return 0;
}
