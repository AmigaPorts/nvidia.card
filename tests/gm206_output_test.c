/* SPDX-License-Identifier: MPL-2.0 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gm206_output.h"

struct Mock {
    unsigned pad_route, sor, control, status;
    unsigned submissions, enables, disables, delays;
    unsigned eld_writes, publications, withdrawals;
    uint32_t hda;
    uint32_t method[0x800 / 4];
    uint8_t seen[0x800 / 4];
    bool armed, pending, timeout;
};

static uint32_t le32(const uint8_t* p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put32(uint8_t* p, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i) {
        p[i] = value >> (i * 8);
    }
}

static uint32_t readReg(void* context, uint32_t reg)
{
    struct Mock* mock = context;
    if (reg == 0) {
        return 0x12600001;
    }
    if (reg == 0x08a15c) {
        return 0x40000000 | 1u << mock->sor;
    }
    if (reg == 0x10ec10 + mock->sor * 0x30) {
        return mock->hda;
    }
    if (reg == 0x612004) {
        return 1 | (0x100u << mock->sor);
    }
    if (reg == mock->pad_route) {
        return mock->sor + 1;
    }
    if (reg == 0x61c004 + mock->sor * 0x800) {
        return mock->control;
    }
    if (reg == 0x61c030 + mock->sor * 0x800) {
        return mock->status;
    }
    return 0;
}

static void writeReg(void* context, uint32_t reg, uint32_t value)
{
    struct Mock* mock = context;
    if (reg == 0x10ec00 + mock->sor * 0x30) {
        assert((mock->hda & 3) == 1);
        ++mock->eld_writes;
    }
    if (reg == 0x10ec10 + mock->sor * 0x30) {
        if ((value & 3) == 3) {
            assert(mock->submissions && !mock->timeout);
            ++mock->publications;
        } else if (!(value & 3)) {
            ++mock->withdrawals;
        }
        mock->hda = value;
    }
    if (reg == 0x61c004 + mock->sor * 0x800) {
        assert((value & 0x80001000) == 0x80001000);
        mock->control = value & ~0x80000000u;
        if (value & 1) {
            ++mock->enables;
        } else {
            ++mock->disables;
        }
    }
}

static uint8_t readByte(void* context, uint32_t reg)
{
    (void)context;
    (void)reg;
    return 0;
}

static void writeByte(void* context, uint32_t reg, uint8_t value)
{
    (void)context;
    (void)reg;
    (void)value;
}

static void delay(void* context, unsigned us)
{
    (void)us;
    ++((struct Mock*)context)->delays;
}

// Capture the output layer's publication to the display channel. Channel and
// supervisor tests separately exercise the GPU ring and interrupt handshake.
bool submitGm206Channel(struct Gm206Channel* ch, const void* methods, unsigned bytes,
    const struct NvidiaPostIo* firmware_io, const uint8_t* rom, unsigned rom_size, unsigned head,
    const struct Gm206TmdsMode* armed, const struct Gm206TmdsMode* pending)
{
    struct Mock* mock = ch->io.registers.context;
    assert(rom && rom_size && firmware_io && head == 0);
    assert(!ch->failed && bytes % 4 == 0);
    mock->armed = armed != NULL;
    mock->pending = pending != NULL;
    memset(mock->seen, 0, sizeof(mock->seen));
    const uint8_t* p = methods;
    while (bytes) {
        uint32_t packet = le32(p);
        unsigned count = packet >> 18;
        unsigned index = (packet & 0x3ffff) >> 2;
        assert(count && count < bytes / 4 && index + count <= sizeof(mock->method) / sizeof(mock->method[0]));
        for (unsigned i = 0; i < count; ++i) {
            mock->method[index + i] = le32(p + 4 + 4 * i);
            ++mock->seen[index + i];
        }
        p += (count + 1) * 4;
        bytes -= (count + 1) * 4;
    }
    ++mock->submissions;
    ch->failed = mock->timeout;
    return !ch->failed;
}

static void lutTest(void)
{
    uint8_t lut[GM206_LINEAR_LUT_BYTES + 2];
    memset(lut, 0xa5, sizeof(lut));
    assert(!writeGm206LinearLut(lut + 1, GM206_LINEAR_LUT_BYTES - 1));
    assert(writeGm206LinearLut(lut + 1, GM206_LINEAR_LUT_BYTES));
    assert(lut[0] == 0xa5 && lut[sizeof(lut) - 1] == 0xa5);
    for (unsigned i = 0; i < 257; ++i) {
        const uint8_t* color = lut + 1 + 8 * i;
        unsigned level = 0x6000 + ((i == 256 ? 255 : i) * 16383 + 127) / 255;
        assert(le32(color) == (level << 16 | level));
        assert(le32(color + 4) == level);
    }
}

static void syntheticRom(uint8_t* image)
{
    image[0] = 0x55;
    image[1] = 0xaa;
    image[0x18] = 0x20;
    memcpy(image + 0x20, "PCIR", 4);
    image[0x2a] = 0x18;
    image[0x30] = 1;
    image[0x35] = 0x80;

    const uint8_t bit[] = {0xff, 0xb8, 'B', 'I', 'T', 0, 0, 1, 12, 6, 2, 0,
        'U', 1, 2, 0, 0xa0, 0, 'C', 1, 10, 0, 0xa4, 0};
    memcpy(image + 0x60, bit, sizeof(bit));
    for (unsigned i = 0; i < 11; ++i) {
        image[0x6b] -= bit[i];
    }
    image[0xa0] = 0xc0;
    put32(image + 0xac, 0x100);
    const uint8_t directory[] = {0x21, 5, 2, 1, 12, 0xd0, 0};
    memcpy(image + 0xc0, directory, sizeof(directory));
    const uint8_t output[] = {2, 0, 0x41, 1, 0, 1, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0};
    memcpy(image + 0xd0, output, sizeof(output));

    const uint8_t pll[] = {0x40, 4, 11, 1, 0x80, 0x20, 1};
    memcpy(image + 0x100, pll, sizeof(pll));
    put32(image + 0x107, 0x614140);
    image[0x10d] = 27;
    uint8_t* limits = image + 0x120;
    put32(limits, 1200u << 16 | 600);
    put32(limits + 4, 75u << 16 | 25);
    put32(limits + 8, 0xff08ff01);
    limits[12] = 1;
    limits[13] = 63;
}

static void exercise(const uint8_t* rom, unsigned size, struct Gm206Hdmi port, bool hdmi)
{
    struct Mock mock = {.sor = 1, .control = 0x1000};
    mock.pad_route = 0x612308 + __builtin_ctz((unsigned)port.pads) * 0x100 + (port.links == 2 ? 0x80 : 0);
    struct Gm206Channel ch = {.io = {.registers = {&mock, 0x700000, readReg}, .write32 = writeReg,
        .timer = &mock, .delay = delay}, .dma_base = 0x20000, .pixels = 0x21000, .pixel_bytes = 16u << 20,
        .owned = true};
    struct Gm206Output out = {.ch = &ch, .display = ch.io, .firmware_io = {&mock, readReg, writeReg,
        readByte, writeByte, delay, &mock}, .rom = rom, .rom_size = size, .lut_offset = 512, .port = port,
        .binding = {.sor = 1, .links = port.links}, .cold_init = true};
    out.audio = (struct Gm206Audio){.hdmi = hdmi, .audio = hdmi, .eld_size = 24,
        .eld = {16, 0, 5}};
    struct NvidiaMode mode = {1920, 1080, 2200, 1125, 2008, 1084, 2052, 1089, 148500000, 24, false, false};
    struct Gm206Surface surface = {.address = 4096, .bytes = 16u << 20, .pitch = 3840,
        .width = 1920, .height = 1080, .format = GM206_R5G6B5};
    struct Gm206Rect viewport = {0, 0, 1920, 1080};

    out.lut_offset = 0;
    assert(!setGm206Output(&out, &mode, &surface, viewport, true));
    out.lut_offset = 512;
    assert(!mock.submissions && !mock.enables);
    assert(setGm206Output(&out, &mode, &surface, viewport, false));
    assert(!mock.armed && mock.pending && out.attached && !out.visible && !out.cold_init);
    assert(mock.method[0x474 / 4] == 0 && mock.method[0x45c / 4] == 0 && !mock.seen[0x460 / 4]);
    assert(mock.method[0x220 / 4] == 0x101 && mock.enables == 1);
    assert(out.audio.present == hdmi && mock.publications == hdmi);
    assert(mock.eld_writes == (hdmi ? 96u : 0u));
    uint32_t procamp = mock.method[0x498 / 4];
    assert(mock.seen[0x498 / 4] && (procamp & 0xff) == 0);
    assert(((procamp >> 8) & 0xfff) == 1024 && (procamp >> 20) == 0);

    surface.address += 4096;
    surface.bytes -= 4096;
    assert(setGm206Output(&out, &mode, &surface, viewport, false));
    assert(mock.submissions == 1);
    assert(displayGm206Output(&out, true));
    assert(mock.armed && mock.pending && out.visible && mock.method[0x474 / 4] == 1);
    assert(mock.method[0x460 / 4] == 32);
    assert(mock.method[0x448 / 4] == 0x87000000 && mock.method[0x44c / 4] == 2 && mock.method[0x45c / 4] == 1);
    assert(!mock.seen[0x220 / 4] && !mock.seen[0x450 / 4]);

    ++surface.height;
    ++viewport.y;
    assert(setGm206Output(&out, &mode, &surface, viewport, true));
    assert(mock.method[0x4b0 / 4] == (1 << 16) && mock.seen[0x4b0 / 4]);
    assert(!mock.seen[0x220 / 4] && !mock.seen[0x450 / 4] && !mock.seen[0x448 / 4]);
    assert(displayGm206Output(&out, false));
    assert(out.attached && !out.visible && !mock.disables && !mock.seen[0x220 / 4]);
    assert(blankGm206Output(&out));
    assert(mock.armed && !mock.pending && !out.attached && !out.powered && mock.method[0x220 / 4] == 0);
    assert(mock.submissions == 5 && mock.disables == 1 && out.binding.links == port.links);
    assert(!out.audio.present && !out.audio.enabled && mock.withdrawals == hdmi);
    assert(mock.publications == hdmi);
    assert(blankGm206Output(&out) && mock.submissions == 5);

    mock.timeout = true;
    assert(!setGm206Output(&out, &mode, &surface, viewport, true));
    assert(!out.attached && ch.failed && mock.submissions == 6);
    assert(!setGm206Output(&out, &mode, &surface, viewport, true) && mock.submissions == 6);
}

int main(int argc, char** argv)
{
    lutTest();
    uint8_t synthetic[512] = {0};
    syntheticRom(synthetic);
    exercise(synthetic, sizeof(synthetic), (struct Gm206Hdmi){.heads = 1, .pads = 1, .links = 1}, false);
    exercise(synthetic, sizeof(synthetic), (struct Gm206Hdmi){.heads = 1, .pads = 1, .links = 1}, true);
    if (argc == 2) {
        FILE* file = fopen(argv[1], "rb");
        assert(file);
        uint8_t* image = malloc(GM206_PROM_SIZE);
        assert(image);
        unsigned size = fread(image, 1, GM206_PROM_SIZE, file);
        assert(fgetc(file) == EOF && !ferror(file));
        fclose(file);
        struct Gm206Hdmi port;
        assert(findGm206Hdmi(image, size, 0, &port));
        exercise(image, size, port, false);
        exercise(image, size, port, true);
        free(image);
    }
    return 0;
}
