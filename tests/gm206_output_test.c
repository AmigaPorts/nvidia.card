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
    unsigned aux, request, status_aux, address, sent, lanes;
    uint8_t pattern;
    bool unplugged, bad_link;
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
    if (reg == mock->aux + 0x24) {
        return mock->request;
    }
    if (reg == mock->aux + 0x28) {
        return mock->unplugged ? 0 : 0x10000000 | mock->status_aux;
    }
    if (reg == mock->aux + 0x10) {
        if (mock->address == 0) {
            return 0x00841412;
        }
        if (mock->address == 0x202 && !mock->bad_link) {
            return mock->pattern == 1 ? 0x1111 : 0x17777;
        }
    }
    if (reg == 0x61c130 + mock->sor * 0x800) {
        return mock->lanes;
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
    if (reg == mock->pad_route + 0x80) {
        return 0x10 | (mock->sor + 1);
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
    if (reg == mock->aux) {
        mock->sent = value;
    }
    if (reg == mock->aux + 0x20) {
        mock->address = value;
    }
    if (reg == mock->aux + 0x24) {
        mock->request = (value & 0x100000) ? 0x1100000 : 0;
        if (value & 0x10000) {
            mock->status_aux = (value & 15) + 1;
            if (mock->address == 0x102 && !(value & 0x1000)) {
                mock->pattern = mock->sent & 3;
            }
        }
    }
    if (reg == 0x61c130 + mock->sor * 0x800) {
        mock->lanes = value & 15;
    }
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

static uint32_t readLut(void* context, uint32_t offset)
{
    assert(offset >= 512 && offset < 512 + GM206_LINEAR_LUT_BYTES && !(offset & 3));
    return le32((const uint8_t*)context + offset - 512);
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

    struct Gm206Channel channel = {.owned = true, .dma_base = 256, .pixels = 4096,
        .bar1 = {lut + 1, 4096, readLut}};
    struct Gm206Output output = {.ch = &channel, .lut_offset = 256};
    uint16_t rgb[3];
    assert(checkGm206LinearLut(&output, rgb) == 257);
    lut[1 + 8 * 192 + 2] ^= 0x80;
    assert(checkGm206LinearLut(&output, rgb) == 192);
    assert(rgb[0] == rgb[2] && rgb[1] == (rgb[0] ^ 0x80));
    lut[1 + 8 * 192 + 2] ^= 0x80;
    lut[1 + 8 * 256 + 4] ^= 1;
    assert(checkGm206LinearLut(&output, rgb) == 256);
    assert(rgb[0] == rgb[1] && rgb[2] == (rgb[0] ^ 1));

    channel.pixels = 512 + GM206_LINEAR_LUT_BYTES - 1;
    assert(checkGm206LinearLut(&output, rgb) == -1);
    channel.pixels = 4096;
    output.lut_offset = UINT64_MAX - 255;
    assert(checkGm206LinearLut(&output, rgb) == -1);
    output.lut_offset = 256;
    channel.owned = false;
    assert(checkGm206LinearLut(&output, rgb) == -1);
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

static void writePalette(void* context, uint32_t offset, uint32_t value)
{
    assert(offset >= 0x20000 && offset < 0x20000 + GM206_HEAD_BYTES && !(offset & 3));
    ((uint32_t*)context)[(offset - 0x20000) / 4] = value;
}

static void exercise(const uint8_t* rom, unsigned size, struct Gm206Hdmi port, bool hdmi)
{
    struct Mock mock = {.sor = 1, .control = 0x1000};
    mock.aux = 0xd930 + 0x50 * port.aux;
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
    if (port.native_dp) {
        mock.unplugged = true;
        assert(!setGm206Output(&out, &mode, &surface, viewport, false));
        assert(!mock.request && !mock.enables && !mock.submissions);
        mock.unplugged = false;
        mock.bad_link = true;
        assert(!setGm206Output(&out, &mode, &surface, viewport, false));
        assert(!out.powered && !mock.lanes && !mock.pattern && !mock.request && !mock.submissions);
        mock.bad_link = false;
        mock.disables = mock.enables = 0;
    }
    assert(setGm206Output(&out, &mode, &surface, viewport, false));
    assert(!mock.armed && mock.pending && out.attached && !out.visible && !out.cold_init);
    assert(mock.method[0x474 / 4] == 0 && mock.method[0x45c / 4] == 0 && !mock.seen[0x460 / 4]);
    assert(mock.method[0x220 / 4] == (port.native_dp ? 0x801 : 0x101) && mock.enables == 1);
    if (port.native_dp) {
        assert(mock.lanes == 15 && !mock.pattern && !mock.request);
    }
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
    uint32_t memory[GM206_HEAD_BYTES / 4] = {0};
    uint8_t rgb[256 * 3] = {255, 0, 0};
    rgb[3 * 255 + 2] = 255;
    ch.write_vram = writePalette;
    ch.bar1.context = memory;
    ch.bar1.size = 0x20000 + GM206_HEAD_BYTES;
    assert(!setGm206Palette(&out, rgb));
    ch.pixels = ch.bar1.size;
    surface.address = GM206_HEAD_BYTES;
    surface.format = GM206_I8;
    assert(!setGm206Output(&out, &mode, &surface, viewport, true));
    assert(setGm206Palette(&out, rgb));
    unsigned first = out.palette_offset;
    assert(mock.submissions == 3 && first && !(first & 511));
    assert(memory[first / 4] == 0x60009fff && memory[first / 4 + 1] == 0x6000);
    assert(memory[first / 4 + 511] == 0x9fff && memory[first / 4 + 513] == 0x9fff);
    assert(setGm206Output(&out, &mode, &surface, viewport, true));
    assert(mock.method[0x440 / 4] == 0x87000000 && mock.method[0x444 / 4] == first >> 8);
    assert(!mock.seen[0x448 / 4] && !mock.seen[0x220 / 4]);

    rgb[1] = 255;
    assert(setGm206Palette(&out, rgb));
    assert(out.palette_offset != first && memory[out.palette_offset / 4] == 0x9fff9fff);
    assert(memory[first / 4] == 0x60009fff && mock.method[0x444 / 4] == out.palette_offset >> 8);
    assert(!mock.seen[0x474 / 4] && !mock.seen[0x220 / 4]);
    surface.format = GM206_R5G6B5;
    assert(setGm206Output(&out, &mode, &surface, viewport, true));
    assert(mock.seen[0x440 / 4] && !mock.method[0x440 / 4]);

    assert(displayGm206Output(&out, false));
    assert(out.attached && !out.visible && !mock.disables && !mock.seen[0x220 / 4]);
    assert(blankGm206Output(&out));
    assert(!mock.lanes);
    assert(mock.armed && !mock.pending && !out.attached && !out.powered && mock.method[0x220 / 4] == 0);
    assert(mock.submissions == 8 && mock.disables == 1 && out.binding.links == port.links);
    assert(!out.audio.present && !out.audio.enabled && mock.withdrawals == hdmi);
    assert(mock.publications == hdmi);
    assert(blankGm206Output(&out) && mock.submissions == 8);

    mock.timeout = true;
    assert(!setGm206Output(&out, &mode, &surface, viewport, true));
    assert(!out.attached && ch.failed && mock.submissions == 9);
    assert(!setGm206Output(&out, &mode, &surface, viewport, true) && mock.submissions == 9);
}

int main(int argc, char** argv)
{
    lutTest();
    uint8_t synthetic[512] = {0};
    syntheticRom(synthetic);
    exercise(synthetic, sizeof(synthetic), (struct Gm206Hdmi){.heads = 1, .pads = 1, .links = 1}, false);
    exercise(synthetic, sizeof(synthetic), (struct Gm206Hdmi){.heads = 1, .pads = 1, .links = 1}, true);
    // Give the same synthetic output a native DP route, link scripts and
    // a ten-entry drive table. No board firmware is required for CI.
    synthetic[0x6a] = 3;
    --synthetic[0x6b];
    const uint8_t bit_dp[] = {'d', 1, 2, 0, 0xb0, 0};
    memcpy(synthetic + 0x78, bit_dp, sizeof(bit_dp));
    put32(synthetic + 0xb0, 0x140);
    synthetic[0xd0] = 6;
    synthetic[0xdc] = 8;
    const uint8_t dp[] = {0x41, 9, 2, 1, 19, 1, 4, 10, 0, 0x80, 1};
    memcpy(synthetic + 0x140, dp, sizeof(dp));
    put32(synthetic + 0x180, 0x01410006);
    exercise(synthetic, sizeof(synthetic), (struct Gm206Hdmi){.heads = 1, .pads = 1, .links = 1,
        .aux = 3, .native_dp = true, .lanes = 4, .rate = 20}, false);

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
        for (unsigned i = 0; findGm206Port(image, size, i, &port); ++i) {
            exercise(image, size, port, false);
        }
        free(image);
    }
    return 0;
}
