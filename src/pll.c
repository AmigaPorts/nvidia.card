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

bool calculateG84BootPll(
    const uint8_t* image, unsigned size, unsigned table, uint32_t reg, uint32_t khz, struct G84PllProgram* program)
{
    if (!image || !program || !table || table > size || size - table < 4 || !khz ||
        (reg != 0x4008 && reg != 0x4020 && reg != 0x4028 && reg != 0x4030)) {
        return false;
    }

    const uint8_t* header = image + table;
    unsigned stride = header[2];
    if ((header[0] != 0x20 && header[0] != 0x21) || header[1] < 4 || stride < 35 ||
        header[1] + stride * header[3] > size - table) {
        return false;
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
