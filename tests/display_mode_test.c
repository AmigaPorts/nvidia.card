/* SPDX-License-Identifier: MPL-2.0 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "display_mode.h"

static uint32_t word(const uint8_t* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void testScanout(void)
{
    struct Gm206Surface surface = {.address = 512, .bytes = 4096 * 800, .pitch = 4096,
        .width = 1920, .height = 800, .format = GM206_R5G6B5};
    struct Gm206Rect viewport = {320, 32, 1280, 768};
    const uint32_t expected[] = {0x00040d60, 2, 0x00100d68, 0x03200780, 0x01001000,
        0xe800, 17, 0x00040db0, 0x00200140};
    _Static_assert(sizeof(expected) == GM206_SURFACE_COMMAND_BYTES, "complete scanout packet");

    uint8_t guarded[GM206_SURFACE_COMMAND_BYTES + 2];
    memset(guarded, 0xa5, sizeof(guarded));
    uint8_t* output = guarded + 1;
    assert(encodeGm206Scanout(3, 17, &surface, viewport, output, sizeof(expected)));
    for (unsigned i = 0; i < sizeof(expected) / sizeof(*expected); ++i) {
        assert(word(output + 4 * i) == expected[i]);
    }
    assert(guarded[0] == 0xa5 && guarded[sizeof(guarded) - 1] == 0xa5);

    surface.format = GM206_I8;
    surface.pitch = 2048;
    surface.bytes = surface.pitch * 799 + surface.width;
    assert(encodeGm206Scanout(0, 1, &surface, viewport, output, sizeof(expected)));
    assert(word(output + 16) == 0x01000800 && word(output + 20) == 0x1e00);
    surface.bytes--;
    assert(!encodeGm206Scanout(0, 1, &surface, viewport, output, sizeof(expected)));

    surface.format = GM206_A8R8G8B8;
    surface.pitch = 7680;
    surface.bytes = surface.pitch * surface.height;
    assert(encodeGm206Scanout(0, 1, &surface, viewport, output, sizeof(expected)));
    assert(word(output + 16) == 0x01001e00 && word(output + 20) == 0xcf00);

    uint8_t before[sizeof(guarded)];
    memcpy(before, guarded, sizeof(guarded));
    assert(!encodeGm206Scanout(4, 1, &surface, viewport, output, sizeof(expected)));
    assert(!encodeGm206Scanout(0, 0, &surface, viewport, output, sizeof(expected)));
    assert(!encodeGm206Scanout(0, 1, &surface, viewport, output, sizeof(expected) - 1));
    surface.bytes--;
    assert(!encodeGm206Scanout(0, 1, &surface, viewport, output, sizeof(expected)));
    surface.bytes++;
    viewport.y++;
    assert(!encodeGm206Scanout(0, 1, &surface, viewport, output, sizeof(expected)));
    viewport.y--;
    surface.address = (UINT64_C(1) << 40) - 512;
    assert(!encodeGm206Scanout(0, 1, &surface, viewport, output, sizeof(expected)));
    surface.address = 256;
    assert(!encodeGm206Scanout(0, 1, &surface, viewport, output, sizeof(expected)));
    surface.address = 0;
    surface.pitch++;
    assert(!encodeGm206Scanout(0, 1, &surface, viewport, output, sizeof(expected)));
    assert(!memcmp(before, guarded, sizeof(guarded)));
}

static void testDisplayInstance(void)
{
    uint8_t image[GM206_DISPLAY_INSTANCE_BYTES];
    memset(image, 0xa5, sizeof(image));
    const uint64_t limit = UINT64_C(1) << 40;
    assert(!encodeGm206DisplayInstance(256, 4096, image, sizeof(image)));
    assert(!encodeGm206DisplayInstance(0, 0, image, sizeof(image)));
    assert(!encodeGm206DisplayInstance(limit - 4096, 8192, image, sizeof(image)));
    assert(!encodeGm206DisplayInstance(0, 4096, image, sizeof(image) - 1));
    for (unsigned i = 0; i < sizeof(image); ++i) {
        assert(image[i] == 0xa5);
    }

    assert(encodeGm206DisplayInstance(limit - 8192, 8192, image, sizeof(image)));
    for (unsigned i = 0; i < 4096; i += 4) {
        uint32_t value = i == 8 ? GM206_SCANOUT_HANDLE : i == 12 ? 0x00200001 : 0;
        assert(word(image + i) == value);
    }
    assert(word(image + 4096) == 0x49);
    assert(word(image + 4100) == 0xffffffe0);
    assert(word(image + 4104) == UINT32_MAX);
    assert(!word(image + 4108) && !word(image + 4112) && !word(image + 4116));
}

int main(void)
{
    uint8_t route[GM206_SOR_COMMAND_BYTES];
    assert(encodeGm206TmdsOutput(2, 3, 2, true, route, sizeof(route)));
    assert(word(route) == 0x40240 && word(route + 4) == 0x208);
    assert(encodeGm206TmdsOutput(2, 3, 2, false, route, sizeof(route)));
    assert(!encodeGm206TmdsOutput(8, 3, 2, true, route, sizeof(route)));
    assert(!encodeGm206TmdsOutput(2, 4, 2, true, route, sizeof(route)));
    assert(!encodeGm206TmdsOutput(2, 3, 3, true, route, sizeof(route)));
    assert(word(route) == 0x40240 && word(route + 4) == 0);

    uint8_t update[GM206_UPDATE_COMMAND_BYTES];
    assert(encodeGm206Update(3, 0xffc, update, sizeof(update)));
    const uint32_t commands[] = {0x40088, 3, 0x40084, 0x80000ffc, 0x80080, 0, 0};
    assert(!encodeGm206Update(3, 1, update, sizeof(update)));
    assert(!encodeGm206Update(3, 4096, update, sizeof(update)));
    assert(!encodeGm206Update(0, 0, update, sizeof(update)));
    assert(!encodeGm206Update(1, 0, update, sizeof(update) - 1));
    for (unsigned i = 0; i < sizeof(commands) / sizeof(*commands); ++i) {
        assert(word(update + 4 * i) == commands[i]);
    }

    testDisplayInstance();
    testScanout();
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
