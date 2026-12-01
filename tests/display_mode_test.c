/* SPDX-License-Identifier: MPL-2.0 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "display_mode.h"

static uint32_t word(const uint8_t* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int main(void)
{
    struct NvidiaMode mode = {.width = 1920,
        .height = 1080,
        .htotal = 2200,
        .vtotal = 1125,
        .hsync_start = 2008,
        .hsync_end = 2052,
        .vsync_start = 1084,
        .vsync_end = 1089,
        .pixel_clock_hz = 148500000,
        .output_depth = 24};
    // Golden GM206 core-channel stream for progressive 1080p60 on head 0.
    // Values are GPU method words, not host-endian array bytes.
    static const uint32_t expected[] = {0x00180410, 0, 0x04650898, 0x0004002b, 0x002800bf, 0x0460083f, 1, 0x0008042c, 0,
        0xffffff00, 0x000c0450, 148500000, 0x00200000, 148500000, 0x00040494, 0, 0x000404b8, 0x04380780, 0x000c04c0,
        0x04380780, 0x04380780, 0x04380780, 0x00080404, 0x00000141, 0x31ec6000};
    _Static_assert(sizeof(expected) == GM206_MODE_COMMAND_BYTES, "complete mode packet");
    uint8_t guarded[GM206_MODE_COMMAND_BYTES + 2];
    memset(guarded, 0xa5, sizeof(guarded));
    // Deliberately unaligned: output is a byte stream even on big-endian 68k.
    uint8_t* output = guarded + 1;
    assert(encodeGm206Mode(0, &mode, output, GM206_MODE_COMMAND_BYTES));
    for (unsigned i = 0; i < sizeof(expected) / sizeof(*expected); ++i) {
        assert(word(output + i * 4) == expected[i]);
    }
    assert(guarded[0] == 0xa5 && guarded[sizeof(guarded) - 1] == 0xa5);

    mode.output_depth = 30;
    mode.negative_hsync = true;
    mode.negative_vsync = true;
    assert(encodeGm206Mode(3, &mode, output, GM206_MODE_COMMAND_BYTES));
    assert(word(output) == 0x00180d10);
    assert(word(output + 88) == 0x00080d04);
    assert(word(output + 92) == 0x199);
    assert(word(output + 96) == 0x37ec6000);

    uint8_t before[sizeof(guarded)];
    memcpy(before, guarded, sizeof(guarded));
    assert(!encodeGm206Mode(4, &mode, output, GM206_MODE_COMMAND_BYTES));
    assert(!encodeGm206Mode(0, NULL, output, GM206_MODE_COMMAND_BYTES));
    assert(!encodeGm206Mode(0, &mode, NULL, GM206_MODE_COMMAND_BYTES));
    assert(!encodeGm206Mode(0, &mode, output, GM206_MODE_COMMAND_BYTES - 1));
    mode.output_depth = 8;
    assert(!encodeGm206Mode(0, &mode, output, GM206_MODE_COMMAND_BYTES));
    mode.output_depth = 24;
    mode.hsync_end = mode.hsync_start;
    assert(!encodeGm206Mode(0, &mode, output, GM206_MODE_COMMAND_BYTES));
    mode.hsync_end = 2052;
    mode.htotal = 65536;
    assert(!encodeGm206Mode(0, &mode, output, GM206_MODE_COMMAND_BYTES));
    mode.htotal = 2200;
    mode.width = mode.hsync_start + 1;
    assert(!encodeGm206Mode(0, &mode, output, GM206_MODE_COMMAND_BYTES));
    mode.width = 1920;
    mode.pixel_clock_hz = 0;
    assert(!encodeGm206Mode(0, &mode, output, GM206_MODE_COMMAND_BYTES));
    assert(!memcmp(before, guarded, sizeof(guarded)));
    puts("GM206 mode encoding: native timings, GPU byte order, head selection and atomic rejection passed");
    return 0;
}
