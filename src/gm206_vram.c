/* SPDX-License-Identifier: MIT
 * Copyright 2013, 2017 Red Hat Inc. See COPYING.MIT.
 * Based on Nouveau nvkm/subdev/fb/{ramgf100,ramgm107,ramgm200}.c in
 * AROS 3793aefc6f2d8498b9629eec852e1613cf69f21f.
 */
#include "gm206_vram.h"

enum {
    FBP_COUNT = 0x022438,
    LTC_PER_FBP = 0x022450,
    FBPA_PER_FBP = 0x022458,
    FBP_DISABLED = 0x021d38,
    FBPA_DISABLED = 0x021c14,
    LTC_DISABLED = 0x021d70,
    FBPA_SIZE_MIB = 0x11020c,
    FBPA_STRIDE = 0x1000,
    VGA_BYTES = 256 << 10,
    FIRMWARE_BYTES = 1 << 20
};

bool readGm206Vram(const struct NvidiaRegisters* registers, struct Gm206Vram* vram)
{
    if (!registers || !registers->read32 || !vram || registers->size < FBPA_PER_FBP + 4) {
        return false;
    }

    void* context = registers->context;
    uint32_t (*read32)(void*, uint32_t) = registers->read32;
    if (((read32(context, 0) >> 20) & 0x1ff) != 0x126) {
        return false;
    }

    unsigned count = read32(context, FBP_COUNT);
    unsigned ltcs = read32(context, LTC_PER_FBP);
    unsigned fbpas = read32(context, FBPA_PER_FBP);
    if (!count || count > 32 || !ltcs || ltcs > 32 || !fbpas || fbpas > 32 / count) {
        return false;
    }

    struct Gm206Vram result = {.partition_count = count};
    uint32_t disabled_fbps = read32(context, FBP_DISABLED);
    uint32_t disabled_fbpas = read32(context, FBPA_DISABLED);
    uint32_t ltc_mask = UINT32_MAX >> (32 - ltcs);
    unsigned total_ltcs = 0;
    uint32_t common_mib = UINT32_MAX;

    for (unsigned fbp = 0; fbp < count; fbp++) {
        if (disabled_fbps & (UINT32_C(1) << fbp)) {
            continue;
        }

        struct Gm206VramPartition* part = &result.partitions[fbp];
        uint32_t active = ltc_mask & ~read32(context, LTC_DISABLED + 4 * fbp);
        part->ltc_count = __builtin_popcount(active);

        for (unsigned i = 0; i < fbpas; i++) {
            unsigned fbpa = fbp * fbpas + i;
            if (disabled_fbpas & (UINT32_C(1) << fbpa)) {
                continue;
            }

            uint32_t offset = FBPA_SIZE_MIB + FBPA_STRIDE * fbpa;
            if (registers->size < offset + 4) {
                return false;
            }
            uint32_t amount = read32(context, offset);
            // Capacity must fit the GM206 40-bit address space, including
            // when the read returns all ones on an unavailable controller.
            if (amount > (1u << 20) - part->size_mib) {
                return false;
            }
            part->size_mib += amount;
        }

        if (part->size_mib) {
            if (!part->ltc_count) {
                return false;
            }
            uint32_t per_ltc = part->size_mib / part->ltc_count;
            if (common_mib > per_ltc) {
                common_mib = per_ltc;
            }
            total_ltcs += part->ltc_count;
            result.total += (uint64_t)part->size_mib << 20;
        }
    }

    if (!total_ltcs || !common_mib || result.total > (UINT64_C(1) << 40)) {
        return false;
    }

    // Only the smallest common amount per LTC is interleaved at address 0.
    uint64_t common = (uint64_t)common_mib << 20;
    uint64_t lower = common * total_ltcs;
    uint64_t extra = result.total - lower;
    result.normal.start = VGA_BYTES;
    result.normal.size = lower - VGA_BYTES;

    if (extra) {
        uint64_t upper = UINT64_C(0x1000000000) + common;
        if (lower > upper || extra < FIRMWARE_BYTES || upper + extra > (UINT64_C(1) << 40)) {
            return false;
        }
        result.mixed.start = upper;
        result.mixed.size = extra - FIRMWARE_BYTES;
    } else {
        if (result.normal.size <= FIRMWARE_BYTES) {
            return false;
        }
        result.normal.size -= FIRMWARE_BYTES;
    }

    *vram = result;
    return true;
}
