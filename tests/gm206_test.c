/* SPDX-License-Identifier: MPL-2.0 */
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "gm206.h"
#include "gm206_link.h"
#include "temperature.h"

struct Fixture {
    uint32_t boot0;
    uint32_t count;
    uint32_t mask;
    uint32_t offsets[64];
    unsigned reads;
};

static uint32_t read32(void* context, uint32_t offset)
{
    struct Fixture* fixture = context;
    assert(fixture->reads < sizeof(fixture->offsets) / sizeof(*fixture->offsets));
    fixture->offsets[fixture->reads++] = offset;
    switch (offset) {
        case 0:
            return fixture->boot0;
        case 0x022448:
            return fixture->count;
        case 0x612004:
            return fixture->mask;
        case 0x640220:
            assert(fixture->mask & (1U << 9));
            return 0x501;
        case 0x6402e0:
            assert(fixture->mask & (1U << 15));
            return 0x908;
    }
    // Independent 1920x1080@60 timing: 148.5 MHz, 2200x1125 total,
    // 88/44/148 horizontal and 4/5/36 vertical front/sync/back intervals.
    for (unsigned head = 0; head < 4; ++head) {
        assert(fixture->mask & (1U << head) || offset < 0x640400 + head * 0x300 || offset > 0x640450 + head * 0x300);
        switch (offset - head * 0x300) {
            case 0x640404:
                return 0x141;
            case 0x640408:
                return 0x31ec6000;
            case 0x640414:
                return (1125U << 16) | 2200;
            case 0x640418:
                return (4U << 16) | 43;
            case 0x64041c:
                return (40U << 16) | 191;
            case 0x640420:
                return (1120U << 16) | 2111;
            case 0x640450:
                return 148500000;
        }
        if (offset == 0x616340 + head * 0x800) {
            return 0xffff0000 | (100 + head);
        }
        if (offset == 0x616344 + head * 0x800) {
            assert(fixture->offsets[fixture->reads - 2] == offset - 4);
            return 0xffff0000 | (200 + head);
        }
    }
    assert(!"unexpected MMIO read");
    return 0;
}

struct PostFixture {
    uint32_t chip, scratch, disabled;
    uint8_t selector, cr00, cr1a;
    bool latch;
    unsigned reads, writes;
};

static uint32_t postRead32(void* context, uint32_t reg)
{
    struct PostFixture* board = context;
    ++board->reads;
    switch (reg) {
        case 0:
            return board->chip;
        case 0x02240c:
            return board->scratch;
        case 0x021c04:
            return board->disabled;
        default:
            assert(0);
            return 0;
    }
}

static uint8_t postRead8(void* context, uint32_t reg)
{
    struct PostFixture* board = context;
    if (reg == 0x6013d4) {
        return board->selector;
    }
    assert(reg == 0x6013d5);
    return board->selector == 0x1a ? board->cr1a : board->cr00;
}

static void postWrite8(void* context, uint32_t reg, uint8_t value)
{
    struct PostFixture* board = context;
    ++board->writes;
    assert(reg == 0x6013d4);
    if (board->latch) {
        board->selector = value;
    }
}

static void testPostState(void)
{
    struct PostFixture board = {.chip = 0x126010a1, .scratch = 2, .selector = 0x19, .latch = true};
    struct NvidiaRegisters regs = {&board, 0x1000000, postRead32};
    struct Gm206PostInfo info;
    assert(readGm206PostState(&regs, postRead8, postWrite8, &info) == GM206_POST_COMPLETE);
    assert(board.reads == 2 && !board.writes && !info.crtc_read && info.scratch == 2);

    board.scratch = 1;
    assert(readGm206PostState(&regs, postRead8, postWrite8, &info) == GM206_POST_REQUIRED);
    assert(board.writes == 3 && board.selector == 0x19 && info.crtc_read && !info.cr00 && !info.cr1a);

    board.cr00 = 99;
    assert(readGm206PostState(&regs, postRead8, postWrite8, &info) == GM206_POST_COMPLETE);
    assert(info.crtc_read && info.cr00 == 99 && board.selector == 0x19);
    board.cr00 = 0;
    board.cr1a = 3;
    assert(readGm206PostState(&regs, postRead8, postWrite8, &info) == GM206_POST_COMPLETE);
    assert(info.cr1a == 3 && board.selector == 0x19);

    board.latch = false;
    assert(readGm206PostState(&regs, postRead8, postWrite8, &info) == GM206_POST_UNKNOWN);
    assert(!info.crtc_read && board.selector == 0x19);
    board.writes = 0;
    regs.size = 0x6013d5;
    assert(readGm206PostState(&regs, postRead8, postWrite8, &info) == GM206_POST_UNKNOWN);
    board.disabled = 1;
    assert(readGm206PostState(&regs, NULL, NULL, &info) == GM206_POST_REQUIRED);
    board.disabled = UINT32_MAX;
    assert(readGm206PostState(&regs, postRead8, postWrite8, &info) == GM206_POST_UNKNOWN);
    board.scratch = UINT32_MAX;
    assert(readGm206PostState(&regs, postRead8, postWrite8, &info) == GM206_POST_UNKNOWN);
    assert(info.scratch == UINT32_MAX && !info.crtc_read);
    board.chip = 0x8400000;
    board.reads = 0;
    assert(readGm206PostState(&regs, postRead8, postWrite8, &info) == GM206_POST_UNKNOWN);
    assert(board.reads == 1 && !board.writes);
}

struct Crossbar {
    uint32_t pad[8], armed[8], pending[8], resources;
    unsigned ignore_write;
};

static uint32_t crossbarRead(void* context, uint32_t reg)
{
    struct Crossbar* hw = context;
    switch (reg) {
        case 0:
            return 0x126010a1;
        case 0x612004:
            return hw->resources;
    }
    if (reg >= 0x660200 && reg <= 0x6602e0) {
        return hw->pending[(reg - 0x660200) / 0x20];
    }
    if (reg >= 0x640200 && reg <= 0x6402e0) {
        return hw->armed[(reg - 0x640200) / 0x20];
    }

    assert(reg >= 0x612308 && reg <= 0x612688 && (reg - 0x612308) % 0x80 == 0);
    return hw->pad[(reg - 0x612308) / 0x80];
}

static void crossbarWrite(void* context, uint32_t reg, uint32_t value)
{
    struct Crossbar* hw = context;
    assert(reg >= 0x612308 && reg <= 0x612688 && (reg - 0x612308) % 0x80 == 0);
    if (reg != hw->ignore_write) {
        hw->pad[(reg - 0x612308) / 0x80] = value;
    }
}

static void testHdmiRouting(void)
{
    struct Crossbar hw = {.pad = {1, 0, 0, 0, 0xcafe0010, 0xbeef0000},
        .armed = {[1] = 4}, .pending = {[2] = 1}, .resources = 0xff0f};
    struct Gm206HdmiIo io = {.registers = {&hw, 0x1000000, crossbarRead}, .write32 = crossbarWrite};
    struct Gm206Hdmi output = {.pads = 4};
    struct Gm206PadBinding binding = {0};
    struct Gm206SorRoute route;

    for (unsigned links = 1; links <= 3; ++links) {
        output.links = links;
        assert(readGm206SorRoute(&io.registers, &output, &route) == GM206_ROUTE_OFF);
        assert(bindGm206Hdmi(&io, &output, &binding) && binding.sor == 3);
        assert(hw.pad[4] == ((links & 1) ? 0xcafe0004 : 0xcafe0010));
        assert(hw.pad[5] == (links == 1 ? 0xbeef0000 : links == 2 ? 0xbeef0004 : 0xbeef0014));
        assert(readGm206SorRoute(&io.registers, &output, &route) == GM206_ROUTE_ASSIGNED);
        assert(route.sor == 3 && route.links == (links == 3 ? 3 : 1));
        assert(unbindGm206Hdmi(&io, &binding) && !binding.links);
        assert(hw.pad[4] == 0xcafe0010 && hw.pad[5] == 0xbeef0000);
    }

    hw.ignore_write = 0x612588;
    assert(!bindGm206Hdmi(&io, &output, &binding) && !binding.links);
    assert(hw.pad[4] == 0xcafe0010 && hw.pad[5] == 0xbeef0000);
    hw.resources = 0x70f;
    assert(!bindGm206Hdmi(&io, &output, &binding));
    hw.pad[4] = 2;
    assert(readGm206SorRoute(&io.registers, &output, &route) == GM206_ROUTE_INVALID);
    assert(!bindGm206Hdmi(&io, &output, &binding));
    output.links = 1;
    hw.pad[4] = 0xffffffff;
    assert(readGm206SorRoute(&io.registers, &output, &route) == GM206_ROUTE_INVALID);
    output.pads = 0;
    assert(!bindGm206Hdmi(&io, &output, &binding));
}

static uint32_t sensorRead(void* context, uint32_t offset)
{
    const uint32_t* values = context;

    switch (offset) {
        case 0x0212a8:
            return values[0];
        case 0x020008:
            return values[1];
        case 0x02000c:
            return values[2];
        case 0x020400:
            return values[3];
        case 0x0200f8:
            return values[4];
        default:
            assert(0);
            return UINT32_MAX;
    }
}

static void testTemperature(void)
{
    uint32_t values[] = {1, 0x80000000, 0, 49, 0};
    struct NvidiaRegisters registers = {values, 0x1000000, sensorRead};

    assert(gm206Temperature(&registers) == 49);
    values[0] = 0;
    assert(!gm206Temperature(&registers));
    values[0] = 1;
    values[1] |= 0x8000;
    assert(!gm206Temperature(&registers));
    values[1] = 0x80000000;
    values[2] = 3;
    assert(!gm206Temperature(&registers));
    values[2] = 0;
    values[3] = UINT32_MAX;
    assert(!gm206Temperature(&registers));

    // Firmware-initialized GM206, raw ADC enable clear.
    values[1] = 0x356e;
    values[2] = 0x2260;
    values[4] = 0x20001c20;
    assert(gm206Temperature(&registers) == 28);
    assert(gm206TemperatureFixed(&registers) == 0x1c20);
    values[4] = 0x40001c47;
    assert(gm206TemperatureFixed(&registers) == 0x1c40);
    assert(gm206Temperature(&registers) == 28);
    values[4] = 0x1c20;
    assert(!gm206Temperature(&registers));
    values[4] = 0x2001fff8;
    assert(!gm206Temperature(&registers));
    values[4] = 0xbadf1201;
    assert(!gm206Temperature(&registers));
    values[4] = 0x20001c20;
    registers.size = 0x0212ab;
    assert(!gm206Temperature(&registers));
}

static void testLinkSelection(void)
{
    unsigned limit = gm206LinkLimit(0x00030036, 0x81);
    assert(limit == 3);
    assert(gm206LinkLimit(0x00130036, 0x81) == 2);
    assert(gm206LinkLimit(0x00020036, 0x81) == 2);
    assert(gm206LinkLimit(0x00030036, 0x80) == 1);
    assert(gm206LinkLimit(UINT32_MAX, 0x81) == 1);
    assert(gm206LinkLimit(0x00030036, UINT32_MAX) == 1);

    // Both ends can advertise Gen3 even when the legacy maximum says Gen1.
    unsigned gpu = gm206LinkSpeeds(0x0e, 3, 3);
    unsigned port = gm206LinkSpeeds(0x0e, 1, 3);
    assert(gm206FasterLink(gpu & port, 1, limit) == 3);
    assert(gm206FasterLink(gpu & port, 2, limit) == 3);
    assert(gm206FasterLink(gpu & port, 3, limit) == 0);

    // Retry below a failed Gen3 attempt without downgrading an existing Gen2 link.
    assert(gm206FasterLink(gpu & port, 1, 2) == 2);
    assert(gm206FasterLink(gpu & port, 2, 2) == 0);
    assert(gm206FasterLink(gpu & 0x0a, 1, 2) == 0);
    assert(gm206LinkSpeeds(0x0e, 3, 2) == 6);
    assert(gm206LinkSpeeds(0, 2, 3) == 6);
    assert(gm206LinkSpeeds(0, 0, 3) == 0);
    assert(gm206LinkSpeeds(UINT32_MAX, 3, 3) == 0);
    assert(gm206LinkSpeeds(0x0e, 3, 15) == 0);
    assert(gm206LinkRequest(3) == 0);
    assert(gm206LinkRequest(2) == 0x40000);
    assert(gm206LinkRequest(1) == 0x80000);
}

int main(void)
{
    testLinkSelection();
    testTemperature();
    testPostState();
    testHdmiRouting();
    struct Fixture fixture = {.boot0 = 0x126000a1, .count = 4, .mask = 15};
    struct NvidiaRegisters registers = {&fixture, 0x1000000, read32};
    struct NvidiaDisplay display;
    memset(&display, 0xcc, sizeof(display));
    struct NvidiaDisplay before = display;

    assert(readGm206Display(NULL, &display) == NVIDIA_DISPLAY_BAD_MAPPING);
    assert(readGm206Display(&registers, NULL) == NVIDIA_DISPLAY_BAD_MAPPING);
    registers.size = 0x640d53;
    assert(readGm206Display(&registers, &display) == NVIDIA_DISPLAY_BAD_MAPPING);
    assert(fixture.reads == 0);
    assert(!memcmp(&display, &before, sizeof(display)));
    registers.size = 0x1000000;
    fixture.boot0 = 0x124000a1;
    assert(readGm206Display(&registers, &display) == NVIDIA_DISPLAY_UNSUPPORTED_CHIP);
    assert(fixture.reads == 1);
    assert(!memcmp(&display, &before, sizeof(display)));
    fixture.boot0 = UINT32_MAX;
    assert(readGm206Display(&registers, &display) == NVIDIA_DISPLAY_UNSUPPORTED_CHIP);
    fixture.boot0 = 0x126000a1;
    fixture.count = 5;
    assert(readGm206Display(&registers, &display) == NVIDIA_DISPLAY_BAD_HEADS);
    fixture.count = 2;
    fixture.mask = 4;
    assert(readGm206Display(&registers, &display) == NVIDIA_DISPLAY_BAD_HEADS);
    assert(!memcmp(&display, &before, sizeof(display)));

    fixture = (struct Fixture){.boot0 = 0x126000a1, .count = 4, .mask = 15};
    assert(readGm206Display(&registers, &display) == NVIDIA_DISPLAY_OK);
    assert(fixture.reads == 39);
    assert(display.boot0 == fixture.boot0 && display.head_count == 4 && display.head_mask == 15);
    for (unsigned i = 0; i < 4; ++i) {
        const struct NvidiaHead* head = &display.heads[i];
        assert(validNvidiaTiming(head));
        assert(head->pixel_clock_hz == 148500000);
        assert(head->htotal == 2200 && head->vtotal == 1125);
        assert(head->hblank_start - head->hblank_end == 1920);
        assert(head->vblank_start - head->vblank_end == 1080);
        assert(head->vline == 100 + i && head->hline == 200 + i);
    }
    fixture = (struct Fixture){.boot0 = 0x126000a1, .count = 4, .mask = 8};
    assert(readGm206Display(&registers, &display) == NVIDIA_DISPLAY_OK);
    assert(fixture.reads == 12);
    assert(!validNvidiaTiming(&display.heads[0]));
    assert(validNvidiaTiming(&display.heads[3]));

    fixture.reads = 0;
    fixture.mask = 0x8209;
    assert(readGm206Display(&registers, &display) == NVIDIA_DISPLAY_OK);
    assert(display.sor_mask == 0x82);
    assert(display.sors[1].protocol == 5 && display.sors[1].heads == 1);
    assert(display.sors[7].protocol == 9 && display.sors[7].heads == 8);

    fixture.reads = 0;
    fixture.mask = 0;
    assert(readGm206Display(&registers, &display) == NVIDIA_DISPLAY_OK);
    assert(fixture.reads == 3);
    assert(!validNvidiaTiming(NULL));
    struct NvidiaHead head = {0};
    assert(!validNvidiaTiming(&head));
    head = before.heads[0];
    assert(!validNvidiaTiming(&head));
    puts("GM206 readback: bounds, chip gating, sparse heads, native timings and latch order passed");
    return 0;
}
