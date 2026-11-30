/* SPDX-License-Identifier: MIT
 * Copyright (c) 2007 NVIDIA Corporation. See COPYING.NVIDIA.
 * G84 PFIFO setup and NV502D packets follow xf86-video-nv 2.1.24,
 * src/g80_driver.c and src/g80_xaa.c.
 */
#include "scanout.h"
#include <boardinfo.h>
#define __NOLIBBASE__
#include <proto/exec.h>
#include <proto/pcie.h>
#include <proto/timer.h>

enum {
    PMC_ENABLE = 0x200,
    FIFO_ENABLE = 0x100,
    GRAPH_ENABLE = 0x1000,
    GRAPH_CONTEXT_SWITCH = 0x200000,
    CHANNEL = 0x2604,
    PUSH = 0x3200,
    DMA_PUSH = 0x3220,
    PULL = 0x3250,
    PUT = 0xc02040,
    GET = 0xc02044,
    HASH_TABLE = 0x10000,
    NOTIFIER = 0x11000,
    RING = 0x80000,
    RING_SIZE = 0x10000,
    FIRST_PACKET = 32
};

static ULONG readReg(struct G84Card* card, ULONG offset)
{
    struct Library* PCIEBase = card->pci.library;

    return pci_inl((UBYTE*)card->pci.registers + offset);
}

static void writeReg(struct G84Card* card, ULONG offset, ULONG value)
{
    struct Library* PCIEBase = card->pci.library;

    pci_outl(value, (UBYTE*)card->pci.registers + offset);
}

static volatile ULONG* instance(struct G84Card* card, ULONG offset)
{
    return (volatile ULONG*)(card->memory + card->render_base + offset);
}

static void store(struct G84Card* card, ULONG offset, ULONG value)
{
    *instance(card, offset) = __builtin_bswap32(value);
}

static void dmaObject(struct G84Card* card, ULONG at, ULONG class, ULONG first, ULONG last)
{
    store(card, at, class);
    store(card, at + 4, last);
    store(card, at + 8, first);
    store(card, at + 20, 0x10000);
}

static void bindHandle(struct G84Card* card, unsigned slot, ULONG object)
{
    store(card, HASH_TABLE + slot * 8, 0x80000010 + slot);
    store(card, HASH_TABLE + slot * 8 + 4, object);
}

void stopG84Drawing(struct G84Card* card)
{
    if (!card->drawing) {
        return;
    }
    writeReg(card, PUSH, 0);
    writeReg(card, DMA_PUSH, 0);
    writeReg(card, PULL, 0);
    writeReg(card, CHANNEL, 0);
    writeReg(card, PMC_ENABLE, card->old_engines & ~(FIFO_ENABLE | GRAPH_ENABLE | GRAPH_CONTEXT_SWITCH));
    (void)readReg(card, PMC_ENABLE);
    writeReg(card, PMC_ENABLE, card->old_engines);
    writeReg(card, 0x2140, card->old_fifo_irq);
    writeReg(card, 0x40013c, card->old_graph_irq);
    card->drawing = FALSE;
}

static void word(struct G84Card* card, ULONG value)
{
    store(card, RING + card->put, value);
    card->put += 4;
}

static void method(struct G84Card* card, ULONG addr, unsigned count)
{
    word(card, addr | (count << 18));
}

static void set(struct G84Card* card, ULONG addr, ULONG value)
{
    method(card, addr, 1);
    word(card, value);
}

static ULONG ticks(struct G84Card* card)
{
    struct Device* TimerBase = card->timer.tr_node.io_Device;
    struct EClockVal clock;

    ReadEClock(&clock);
    return clock.ev_lo;
}

static BOOL submit(struct G84Card* card)
{
    // The completion record is written after the drawing methods. CPU access
    // to P96 bitmaps is safe as soon as the synchronous callback returns.
    store(card, NOTIFIER + 8, 0x80000000);
    set(card, 0x104, 0);
    set(card, 0x100, 0);
    (void)*instance(card, RING + card->put - 4);
    writeReg(card, PUT, card->put);

    ULONG start = ticks(card);
    while (*instance(card, NOTIFIER + 8)) {
        if (ticks(card) - start > card->frequency / 4) {
            stopG84Drawing(card);
            return FALSE;
        }
    }
    return TRUE;
}

static BOOL begin(struct G84Card* card)
{
    if (!card->drawing) {
        return FALSE;
    }
    // Leave room for the longest callback packet (under 64 words) and a jump.
    if (card->put >= RING_SIZE - 256) {
        word(card, 0x20000000);
        (void)*instance(card, RING + card->put - 4);
        card->put = FIRST_PACKET;
        writeReg(card, PUT, card->put);

        ULONG start = ticks(card);
        while (readReg(card, GET) != FIRST_PACKET) {
            if (ticks(card) - start > card->frequency / 4) {
                stopG84Drawing(card);
                return FALSE;
            }
        }
    }
    return TRUE;
}

static BOOL surface(struct G84Card* card, struct RenderInfo* ri, RGBFTYPE format, WORD x, WORD y, WORD w, WORD h)
{
    unsigned bytes = format == RGBFB_R5G6B5PC ? 2 : 4;
    if ((format != RGBFB_R5G6B5PC && format != RGBFB_B8G8R8A8) || !ri || ri->BytesPerRow <= 0 || x < 0 || y < 0 ||
        w <= 0 || h <= 0) {
        return FALSE;
    }

    ULONG offset = (ULONG)ri->Memory - (ULONG)card->memory;
    ULONG pitch = ri->BytesPerRow;
    ULONG limit = card->board->MemorySize;

    return offset < limit && !(offset & 255) && !(pitch & 63) && ((ULONG)x + w) * bytes <= pitch &&
        ((ULONG)y + h) <= (limit - offset) / pitch;
}

static void bindSurface(struct G84Card* card, ULONG addr, struct RenderInfo* ri, RGBFTYPE format, ULONG height)
{
    ULONG pitch = ri->BytesPerRow;
    BOOL narrow = format == RGBFB_R5G6B5PC;

    method(card, addr, 2);
    word(card, narrow ? 0xe8 : 0xcf);
    word(card, 1);
    method(card, addr + 0x14, 5);
    word(card, pitch);
    word(card, pitch / (narrow ? 2 : 4));
    word(card, height);
    word(card, 0);
    word(card, (ULONG)ri->Memory - (ULONG)card->memory);
}

static void fillRect(struct BoardInfo* board asm("a0"), struct RenderInfo* ri asm("a1"), WORD x asm("d0"),
    WORD y asm("d1"), WORD width asm("d2"), WORD height asm("d3"), ULONG pen asm("d4"), UBYTE mask asm("d5"),
    RGBFTYPE format asm("d7"))
{
    struct G84Card* card = (APTR)board->CardData[0];
    struct ExecBase* SysBase = card->exec;

    if (surface(card, ri, format, x, y, width, height)) {
        Forbid();
        if (begin(card)) {
            bindSurface(card, 0x200, ri, format, y + height);
            method(card, 0x580, 3);
            word(card, 4);
            word(card, format == RGBFB_R5G6B5PC ? 0xe8 : 0xcf);
            word(card, format == RGBFB_R5G6B5PC ? __builtin_bswap16((UWORD)pen) : __builtin_bswap32(pen));
            method(card, 0x600, 4);
            word(card, x);
            word(card, y);
            word(card, x + width);
            word(card, y + height);
            if (submit(card)) {
                Permit();
                return;
            }
        }
        Permit();
    }
    board->FillRectDefault(board, ri, x, y, width, height, pen, mask, format);
}

static BOOL copyRect(struct G84Card* card, struct RenderInfo* src, struct RenderInfo* dst, WORD sx, WORD sy,
    WORD dx, WORD dy, WORD width, WORD height, RGBFTYPE format)
{
    if (!surface(card, src, format, sx, sy, width, height) || !surface(card, dst, format, dx, dy, width, height)) {
        return FALSE;
    }

    ULONG src_rows = (ULONG)sy + height;
    ULONG dst_rows = (ULONG)dy + height;
    BOOL same_surface = src->Memory == dst->Memory && src->BytesPerRow == dst->BytesPerRow;

    // NV502D can handle overlap within one surface. Differing views of the
    // same memory may require a copy direction the engine cannot infer.
    if (same_surface) {
        src_rows = src_rows > dst_rows ? src_rows : dst_rows;
        dst_rows = src_rows;
    } else {
        ULONG src_base = (ULONG)src->Memory - (ULONG)card->memory;
        ULONG dst_base = (ULONG)dst->Memory - (ULONG)card->memory;

        if (src_base + (ULONG)sy * src->BytesPerRow < dst_base + dst_rows * dst->BytesPerRow &&
            dst_base + (ULONG)dy * dst->BytesPerRow < src_base + src_rows * src->BytesPerRow) {
            return FALSE;
        }
    }

    struct ExecBase* SysBase = card->exec;

    Forbid();
    if (!begin(card)) {
        Permit();
        return FALSE;
    }

    bindSurface(card, 0x200, dst, format, dst_rows);
    bindSurface(card, 0x230, src, format, src_rows);
    method(card, 0x8b0, 12);
    word(card, dx);
    word(card, dy);
    word(card, width);
    word(card, height);
    word(card, 0);
    word(card, 1);
    word(card, 0);
    word(card, 1);
    word(card, 0);
    word(card, sx);
    word(card, 0);
    word(card, sy);

    // Only an overlapping copy can lose its source on a partial submission.
    BOOL completed = submit(card);
    Permit();
    return completed || same_surface;
}

static void blitRect(struct BoardInfo* board asm("a0"), struct RenderInfo* ri asm("a1"), WORD sx asm("d0"),
    WORD sy asm("d1"), WORD dx asm("d2"), WORD dy asm("d3"), WORD width asm("d4"), WORD height asm("d5"),
    UBYTE mask asm("d6"), RGBFTYPE format asm("d7"))
{
    if (!copyRect((APTR)board->CardData[0], ri, ri, sx, sy, dx, dy, width, height, format)) {
        board->BlitRectDefault(board, ri, sx, sy, dx, dy, width, height, mask, format);
    }
}

static void blitComplete(struct BoardInfo* board asm("a0"), struct RenderInfo* src asm("a1"),
    struct RenderInfo* dst asm("a2"), WORD sx asm("d0"), WORD sy asm("d1"), WORD dx asm("d2"), WORD dy asm("d3"),
    WORD width asm("d4"), WORD height asm("d5"), UBYTE op asm("d6"), RGBFTYPE format asm("d7"))
{
    if (op != 12 || !copyRect((APTR)board->CardData[0], src, dst, sx, sy, dx, dy, width, height, format)) {
        board->BlitRectNoMaskCompleteDefault(board, src, dst, sx, sy, dx, dy, width, height, op, format);
    }
}

BOOL startG84Drawing(struct G84Card* card)
{
    ULONG base = card->render_base;
    if (!base || card->pci.register_size < GET + 4 || (readReg(card, PUSH) & 1) || (readReg(card, DMA_PUSH) & 1) ||
        (readReg(card, CHANNEL) & 0x80000000)) {
        return FALSE;
    }

    for (unsigned i = 0; i < RING + FIRST_PACKET; i += 4) {
        store(card, i, 0);
    }
    store(card, 0, 1);
    store(card, 4, base + 0x200);
    dmaObject(card, 0x20, 0x190002, base + 0x20000, base + RING - 1);
    bindHandle(card, 1, 0x644);
    bindHandle(card, 2, 0x100646);
    bindHandle(card, 3, 0x100648);
    bindHandle(card, 4, 0x64a);
    dmaObject(card, 0x6440, 0x19003d, base + RING, base + RING + RING_SIZE - 1);
    store(card, 0x6460, 0x502d);
    store(card, 0x6474, 0x10000);
    dmaObject(card, 0x6480, 0x19003d, 0, card->board->MemorySize - 1);
    dmaObject(card, 0x64a0, 0x19003d, base + NOTIFIER, base + NOTIFIER + 15);
    (void)*instance(card, 0x64a0);

    card->old_engines = readReg(card, PMC_ENABLE);
    card->old_fifo_irq = readReg(card, 0x2140);
    card->old_graph_irq = readReg(card, 0x40013c);
    writeReg(card, PMC_ENABLE, card->old_engines & ~(FIFO_ENABLE | GRAPH_ENABLE));
    (void)readReg(card, PMC_ENABLE);
    writeReg(card, PMC_ENABLE, card->old_engines | FIFO_ENABLE | GRAPH_ENABLE | GRAPH_CONTEXT_SWITCH);
    (void)readReg(card, PMC_ENABLE);
    writeReg(card, 0x2140, 0);
    writeReg(card, 0x40013c, 0);
    writeReg(card, 0x2100, ~0UL);
    writeReg(card, 0x250c, 0x6f3cfc34);

    static const ULONG traps[] = {0x400804, 0x406800, 0x400c04, 0x401800, 0x405018, 0x402000};
    for (unsigned i = 0; i < sizeof(traps) / sizeof(traps[0]); ++i) {
        writeReg(card, traps[i], 0xc0000000);
    }
    writeReg(card, 0x400108, ~0UL);
    writeReg(card, 0x400100, ~0UL);
    writeReg(card, CHANNEL, 0x80000002 | (base >> 8));
    writeReg(card, 0x3224, 0x000f0078);
    writeReg(card, 0x322c, 0x644);
    writeReg(card, 0x3234, RING_SIZE - 1);
    writeReg(card, 0x3254, 1);
    writeReg(card, 0x2210, 0x1c001000);
    writeReg(card, 0x340c, (base + 0x1000) >> 10);
    writeReg(card, 0x3410, base >> 12);
    writeReg(card, 0x400824, 0x4000);
    writeReg(card, 0x400784, 0x80000000 | (base >> 12));
    writeReg(card, 0x400320, 4);
    writeReg(card, 0x40032c, 0x80000000 | (base >> 12));
    writeReg(card, 0x400500, 0x10001);
    writeReg(card, PULL, 1);
    writeReg(card, PUSH, 1);
    writeReg(card, DMA_PUSH, 0x1001);
    writeReg(card, 0x3204, 0x10001);

    card->drawing = TRUE;
    card->put = FIRST_PACKET;
    set(card, 0, 0x80000012);
    method(card, 0x180, 3);
    word(card, 0x80000014);
    word(card, 0x80000013);
    word(card, 0x80000013);
    set(card, 0x290, 0);
    set(card, 0x2ac, 3);
    set(card, 0x888, 1);
    if (!submit(card)) {
        return FALSE;
    }
    card->board->FillRect = fillRect;
    card->board->BlitRect = blitRect;
    card->board->BlitRectNoMaskComplete = blitComplete;
    return TRUE;
}
