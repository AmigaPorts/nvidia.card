/* SPDX-License-Identifier: MPL-2.0 */
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "gm206.h"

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

int main(void)
{
    testPostState();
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
