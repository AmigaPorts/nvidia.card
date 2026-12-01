/* SPDX-License-Identifier: MIT
 * Copyright (c) 2007 NVIDIA Corporation. See COPYING.NVIDIA.
 * G84 PFIFO setup and NV502D packets follow xf86-video-nv 2.1.24,
 * src/g80_driver.c and src/g80_xaa.c.
 */
#include "render.h"
#include <exec/memory.h>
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
    card->triangles = FALSE;
}

void g84Word(struct G84Card* card, ULONG value)
{
    store(card, RING + card->put, value);
    card->put += 4;
}

void g84Method(struct G84Card* card, ULONG addr, unsigned count)
{
    g84Word(card, addr | (count << 18));
}

static void set(struct G84Card* card, ULONG addr, ULONG value)
{
    g84Method(card, addr, 1);
    g84Word(card, value);
}

static ULONG ticks(struct G84Card* card)
{
    struct Device* TimerBase = card->timer.tr_node.io_Device;
    struct EClockVal clock;

    ReadEClock(&clock);
    return clock.ev_lo;
}

BOOL submitG84Packet(struct G84Card* card, unsigned subchannel)
{
    // The completion record is written after the drawing methods. CPU access
    // to P96 bitmaps is safe as soon as the synchronous callback returns.
    store(card, NOTIFIER + 8, 0x80000000);
    set(card, (subchannel << 13) | 0x104, 0);
    set(card, (subchannel << 13) | 0x100, 0);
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

BOOL beginG84Packet(struct G84Card* card, ULONG bytes)
{
    if (!card->drawing) {
        return FALSE;
    }
    // Reserve a contiguous packet and leave space for a jump to the ring head.
    if (card->put >= RING_SIZE - bytes) {
        g84Word(card, 0x20000000);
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

BOOL validG84Surface(struct G84Card* card, const struct RenderInfo* ri, RGBFTYPE format, WORD x, WORD y, WORD w, WORD h)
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

    g84Method(card, addr, 2);
    g84Word(card, narrow ? 0xe8 : 0xcf);
    g84Word(card, 1);
    g84Method(card, addr + 0x14, 5);
    g84Word(card, pitch);
    g84Word(card, pitch / (narrow ? 2 : 4));
    g84Word(card, height);
    g84Word(card, 0);
    g84Word(card, (ULONG)ri->Memory - (ULONG)card->memory);
}

static void fillRect(struct BoardInfo* board asm("a0"), struct RenderInfo* ri asm("a1"), WORD x asm("d0"),
    WORD y asm("d1"), WORD width asm("d2"), WORD height asm("d3"), ULONG pen asm("d4"), UBYTE mask asm("d5"),
    RGBFTYPE format asm("d7"))
{
    struct G84Card* card = (APTR)board->CardData[0];
    struct ExecBase* SysBase = card->exec;

    if (validG84Surface(card, ri, format, x, y, width, height)) {
        Forbid();
        if (beginG84Packet(card, 256)) {
            bindSurface(card, 0x200, ri, format, y + height);
            g84Method(card, 0x580, 3);
            g84Word(card, 4);
            g84Word(card, format == RGBFB_R5G6B5PC ? 0xe8 : 0xcf);
            g84Word(card, format == RGBFB_R5G6B5PC ? __builtin_bswap16((UWORD)pen) : __builtin_bswap32(pen));
            g84Method(card, 0x600, 4);
            g84Word(card, x);
            g84Word(card, y);
            g84Word(card, x + width);
            g84Word(card, y + height);
            if (submitG84Packet(card, 0)) {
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
    if (!validG84Surface(card, src, format, sx, sy, width, height) || !validG84Surface(card, dst, format, dx, dy, width, height)) {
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
    if (!beginG84Packet(card, 256)) {
        Permit();
        return FALSE;
    }

    bindSurface(card, 0x200, dst, format, dst_rows);
    bindSurface(card, 0x230, src, format, src_rows);
    g84Method(card, 0x8b0, 12);
    g84Word(card, dx);
    g84Word(card, dy);
    g84Word(card, width);
    g84Word(card, height);
    g84Word(card, 0);
    g84Word(card, 1);
    g84Word(card, 0);
    g84Word(card, 1);
    g84Word(card, 0);
    g84Word(card, sx);
    g84Word(card, 0);
    g84Word(card, sy);

    // Only an overlapping copy can lose its source on a partial submission.
    BOOL completed = submitG84Packet(card, 0);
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
    bindHandle(card, 5, 0x10064c);
    bindHandle(card, 6, 0x64e);
    store(card, 0x64c0, 0x8297);
    store(card, 0x64d4, 0x10000);
    dmaObject(card, 0x64e0, 0x19003d, base + 0x12000, base + 0x12fff);

    bindHandle(card, 7, 0x650);
    dmaObject(card, 0x6500, 0x19003d, base + 0x13000, base + 0x14fff);
    /* The ROP and 2D engine both require the blocklinear storage type for
     * tiled targets. These uncompressed types reorder only within a 4 KiB page. */
    bindHandle(card, 8, 0x652);
    dmaObject(card, 0x6520, 0x19003d | (0x70UL << 22), 0, card->board->MemorySize - 1);
    bindHandle(card, 9, 0x654);
    dmaObject(card, 0x6540, 0x19003d | (0x40UL << 22), 0, card->board->MemorySize - 1);

    volatile ULONG* shaders = instance(card, 0x12000);
    installG84Shaders(shaders);

    struct ExecBase* SysBase = card->exec;
    ULONG* program = AllocMem(G84_CONTEXT_WORDS * sizeof(*program), MEMF_PUBLIC);
    unsigned length = program ? generateG84Context(readReg(card, 0x1540), instance(card, 0x20000), program) : 0;
    card->triangles = length != 0;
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
    if (card->triangles) {
        writeReg(card, 0x400324, 0);
        for (unsigned i = 0; i < length; ++i) {
            writeReg(card, 0x400328, program[i]);
        }

        writeReg(card, 0x40008c, 4);
        for (unsigned i = 0; i < 4; ++i) {
            writeReg(card, 0x400824 + i * 4, 0);
        }
        writeReg(card, 0x40032c, 0);
        writeReg(card, 0x400330, 0);
        writeReg(card, 0x402ca8, 0x800);
        for (unsigned i = 0; i < 32; ++i) {
            writeReg(card, 0x402c20 + i * 4, 0);
        }
    } else {
        writeReg(card, 0x400824, 0x4000);
        writeReg(card, 0x400784, 0x80000000 | (base >> 12));
        writeReg(card, 0x400320, 4);
        writeReg(card, 0x40032c, 0x80000000 | (base >> 12));
    }
    if (program) {
        FreeMem(program, G84_CONTEXT_WORDS * sizeof(*program));
    }
    writeReg(card, 0x400500, 0x10001);
    writeReg(card, PULL, 1);
    writeReg(card, PUSH, 1);
    writeReg(card, DMA_PUSH, 0x1001);
    writeReg(card, 0x3204, 0x10001);

    card->drawing = TRUE;
    card->render_program = 0;
    card->put = FIRST_PACKET;
    set(card, 0, 0x80000012);
    g84Method(card, 0x180, 3);
    g84Word(card, 0x80000014);
    g84Word(card, 0x80000013);
    g84Word(card, 0x80000013);
    set(card, 0x290, 0);
    set(card, 0x2ac, 3);
    set(card, 0x888, 1);
    if (card->triangles) {
        /* The 2D and 3D objects each have their own PFIFO subchannel. */
        set(card, G84_3D_SUBCHANNEL << 13, 0x80000015);
        set(card, (G84_3D_SUBCHANNEL << 13) | 0x180, 0x80000014);
    }

    if (!submitG84Packet(card, 0)) {
        return FALSE;
    }
    card->board->FillRect = fillRect;
    card->board->BlitRect = blitRect;
    card->board->BlitRectNoMaskComplete = blitComplete;
    return TRUE;
}
