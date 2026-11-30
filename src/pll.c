/*
 * SPDX-License-Identifier: MIT
 * Firmware table format: Nouveau bios/pll.c, NetBSD revision 1.4.
 * Copyright 2005-2006 Erik Waling
 * Copyright 2006 Stephane Marchesin
 * Copyright 2007-2009 Stuart Bennett
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
 * WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF
 * OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 *
 * NV50 register encoding: Nouveau devinit/nv50.c, Copyright 2013 Red Hat Inc.
 * See COPYING.MIT.
 */
#include "g84.h"
#include <stddef.h>

static unsigned u16le(const uint8_t* data)
{
    return data[0] | (unsigned)data[1] << 8;
}

static uint32_t u32le(const uint8_t* data)
{
    return u16le(data) | (uint32_t)u16le(data + 2) << 16;
}

static const uint8_t* findLimits(const uint8_t* image, unsigned size, unsigned table, uint32_t reg)
{
    if (!image || !table || table > size || size - table < 4) {
        return NULL;
    }
    const uint8_t* header = image + table;
    unsigned stride = header[2];
    if ((header[0] != 0x20 && header[0] != 0x21) || header[1] < 4 || stride < 35 ||
        header[1] + stride * header[3] > size - table) {
        return NULL;
    }

    const uint8_t* limits = NULL;
    for (unsigned i = 0; i < header[3]; ++i) {
        const uint8_t* record = header + header[1] + i * stride;
        if (u32le(record) == reg) {
            limits = record;
            break;
        }
        if (i == 0 && !u32le(record)) {
            limits = record;
        }
    }
    return limits;
}

bool calculateG84BootPll(
    const uint8_t* image, unsigned size, unsigned table, uint32_t reg, uint32_t khz, struct G84PllProgram* program)
{
    if (!program || !khz || (reg != 0x4008 && reg != 0x4020 && reg != 0x4028 && reg != 0x4030)) {
        return false;
    }
    const uint8_t* limits = findLimits(image, size, table, reg);
    if (!limits || u32le(limits + 24) != 0x01010101 || !limits[20] || !limits[22] || limits[28] > limits[29] ||
        limits[29] > 7 || (reg == 0x4008 && limits[30] > 7)) {
        return false;
    }

    uint32_t ref = u32le(limits + 31);
    uint32_t min_vco = u16le(limits + 4) * 1000u;
    uint32_t max_vco = u16le(limits + 6) * 1000u;
    uint32_t min_input = u16le(limits + 12) * 1000u;
    uint32_t max_input = u16le(limits + 16) * 1000u;
    if (!ref || !min_vco || min_vco > max_vco) {
        return false;
    }

    // Output in kHz is ref * N / (M * 2^P). Compare rational errors before rounding.
    uint64_t best_error = 0;
    unsigned best_divisor = 0, best_m = 0, best_n = 0, best_p = 0;
    for (unsigned p = limits[28]; p <= limits[29]; ++p) {
        uint64_t vco = (uint64_t)khz << p;
        if (vco < min_vco || vco > max_vco) {
            continue;
        }
        for (unsigned m = limits[22]; m <= limits[23]; ++m) {
            if (ref < (uint64_t)min_input * m || ref > (uint64_t)max_input * m) {
                continue;
            }
            // Clamp the nearest numerator to the intersection of both firmware ranges.
            uint64_t low = ((uint64_t)min_vco * m + ref - 1) / ref;
            uint64_t high = (uint64_t)max_vco * m / ref;
            if (low < limits[20]) {
                low = limits[20];
            }
            if (high > limits[21]) {
                high = limits[21];
            }
            if (low > high) {
                continue;
            }

            uint64_t target = vco * m;
            uint64_t n = (target + ref / 2) / ref;
            if (n < low) {
                n = low;
            } else if (n > high) {
                n = high;
            }
            uint64_t actual = n * ref;
            uint64_t error = actual > target ? actual - target : target - actual;
            unsigned divisor = m << p;
            if (!best_divisor || error * best_divisor < best_error * divisor) {
                best_error = error;
                best_divisor = divisor;
                best_n = n;
                best_m = m;
                best_p = p;
            }
        }
    }
    if (!best_divisor) {
        return false;
    }

    program->coefficient = (best_n << 8) | best_m;
    program->mask = reg == 0x4008 ? 0x01ff0000 : 0x00070000;
    program->control = best_p << 16;
    if (reg == 0x4008) {
        program->control |= best_p << 22 | limits[30] << 19;
    }
    return true;
}

// Frequencies exposed by the Picasso96 card, in Hz. The hardware values
// returned to P96 are the closest achievable within this head's VBIOS limits.
static const uint32_t targets[G84_PIXEL_CLOCK_COUNT] = {
    25175000,
    31500000,
    40000000,
    49500000,
    65000000,
    74250000,
    78750000,
    83500000,
    108000000,
    119000000,
    135000000,
    146250000,
    148500000,
    162000000,
};

unsigned calculateG84PixelClocks(
    const uint8_t* image, unsigned size, unsigned table, unsigned head, struct G84Clock clocks[G84_PIXEL_CLOCK_COUNT])
{
    if (head > 1 || !clocks) {
        return 0;
    }
    const uint8_t* limits = findLimits(image, size, table, 0x614100 + head * 0x800);
    if (!limits || !limits[20] || !limits[22] || !limits[24] || !limits[26] || limits[28] > limits[29] ||
        limits[29] > 7 || !u32le(limits + 31)) {
        return 0;
    }

    uint64_t ref = (uint64_t)u32le(limits + 31) * 1000;
    uint64_t vco1_min = (uint64_t)u16le(limits + 4) * 1000000;
    uint64_t vco1_max = (uint64_t)u16le(limits + 6) * 1000000;
    uint64_t vco2_min = (uint64_t)u16le(limits + 8) * 1000000;
    uint64_t vco2_max = (uint64_t)u16le(limits + 10) * 1000000;
    uint64_t in1_min = (uint64_t)u16le(limits + 12) * 1000000;
    uint64_t in1_max = (uint64_t)u16le(limits + 16) * 1000000;
    uint64_t in2_min = (uint64_t)u16le(limits + 14) * 1000000;
    uint64_t in2_max = (uint64_t)u16le(limits + 18) * 1000000;

    uint32_t errors[G84_PIXEL_CLOCK_COUNT];
    for (unsigned i = 0; i < G84_PIXEL_CLOCK_COUNT; ++i) {
        errors[i] = UINT32_MAX;
    }
    for (unsigned ma = limits[22]; ma <= limits[23]; ++ma) {
        if (ref < in1_min * ma || ref > in1_max * ma) {
            continue;
        }
        for (unsigned na = limits[20]; na <= limits[21]; ++na) {
            uint64_t stage = ref * na;
            if (stage < vco1_min * ma || stage > vco1_max * ma) {
                continue;
            }
            for (unsigned mb = limits[26]; mb <= limits[27]; ++mb) {
                unsigned m = ma * mb;
                if (stage < in2_min * m || stage > in2_max * m) {
                    continue;
                }
                uint64_t min_n = (vco2_min * m + stage - 1) / stage;
                uint64_t max_n = vco2_max * m / stage;
                if (min_n > limits[25]) {
                    continue;
                }
                unsigned low = min_n < limits[24] ? limits[24] : (unsigned)min_n;
                unsigned high = max_n < limits[25] ? (unsigned)max_n : limits[25];
                for (unsigned nb = low; nb <= high; ++nb) {
                    uint64_t rate = stage * nb;
                    for (unsigned p = limits[28]; p <= limits[29]; ++p) {
                        unsigned divisor = m << p;
                        uint64_t hz = (rate + divisor / 2) / divisor;
                        if (!hz || hz > UINT32_MAX) {
                            continue;
                        }
                        for (unsigned i = 0; i < G84_PIXEL_CLOCK_COUNT; ++i) {
                            uint64_t requested_vco = (uint64_t)targets[i] << p;
                            if (requested_vco < vco2_min || requested_vco > vco2_max) {
                                continue;
                            }
                            uint32_t error = hz > targets[i] ? hz - targets[i] : targets[i] - hz;
                            if (error < errors[i]) {
                                clocks[i] = (struct G84Clock){hz, na, ma, nb, mb, p};
                                errors[i] = error;
                            }
                        }
                    }
                }
            }
        }
    }

    unsigned count = 0;
    for (unsigned i = 0; i < G84_PIXEL_CLOCK_COUNT; ++i) {
        if (errors[i] != UINT32_MAX && (!count || clocks[i].hz != clocks[count - 1].hz)) {
            clocks[count++] = clocks[i];
        }
    }
    return count;
}
