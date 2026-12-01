/* SPDX-License-Identifier: MIT
 * Copyright (c) 2007,2010 NVIDIA Corporation
 * Copyright 2017 Red Hat Inc. (G84 head readback, see COPYING.MIT)
 * Digital transmitter supervisor: Nouveau disp/nv50.c at fe6ff8d5d675c017,
 * Copyright 2012 Red Hat Inc. (MIT, see COPYING.MIT).
 * G84 PIO modesetting and DDC wiring from xf86-video-nv 2.1.24. See COPYING.NVIDIA.
 */
#include "scanout.h"
#include <boardinfo.h>
#include <exec/memory.h>
#include <libraries/pcitags.h>
#define __NOLIBBASE__
#include <proto/exec.h>
#include <proto/pcie.h>
#include <proto/timer.h>

static ULONG read32(struct G84Card* card, ULONG reg)
{
    struct Library* PCIEBase = card->pci.library;
    return pci_inl((UBYTE*)card->pci.registers + reg);
}

static void write32(struct G84Card* card, ULONG reg, ULONG data)
{
    struct Library* PCIEBase = card->pci.library;
    pci_outl(data, (UBYTE*)card->pci.registers + reg);
}

static ULONG ticks(struct G84Card* card)
{
    struct Device* TimerBase = card->timer.tr_node.io_Device;
    struct EClockVal now;

    ReadEClock(&now);
    return now.ev_lo;
}

static BOOL waitBits(struct G84Card* card, ULONG reg, ULONG mask, ULONG value)
{
    ULONG start = ticks(card);
    do {
        if ((read32(card, reg) & mask) == value) {
            return TRUE;
        }
    } while (ticks(card) - start < card->frequency / 4);
    return FALSE;
}

static void ddcDelay(struct G84Card* card)
{
    ULONG start = ticks(card);
    ULONG interval = (card->frequency + 199999) / 200000;
    while (ticks(card) - start < interval) {
    }
}

static BOOL ddcLines(struct G84Card* card, ULONG bus, unsigned lines)
{
    write32(card, bus, 4 | lines);
    ddcDelay(card);

    if (lines & 1) {
        ULONG start = ticks(card);
        while (!(read32(card, bus) & 1)) {
            if (ticks(card) - start > card->frequency / 100) {
                return FALSE;
            }
        }
    }
    return TRUE;
}

static int transferByte(struct G84Card* card, ULONG bus, unsigned data, BOOL receive, BOOL last)
{
    unsigned result = 0;

    for (unsigned bit = 0; bit < 9; ++bit) {
        BOOL release = bit == 8 ? (!receive || last) : (receive || (data & 128));
        unsigned line = release ? 2 : 0;

        ddcLines(card, bus, line);
        if (!ddcLines(card, bus, line | 1)) {
            return -1;
        }
        unsigned sample = (read32(card, bus) >> 1) & 1;
        ddcLines(card, bus, line);
        if (bit < 8) {
            result = result * 2 + sample;
        } else if (!receive && sample) {
            return -1;
        }
        data <<= 1;
    }
    return result;
}

static BOOL ddcStart(struct G84Card* card, ULONG bus)
{
    ddcLines(card, bus, 2);
    if (!ddcLines(card, bus, 3) || !(read32(card, bus) & 2)) {
        return FALSE;
    }
    ddcLines(card, bus, 1);
    return ddcLines(card, bus, 0);
}

BOOL readG84Edid(struct G84Card* card, unsigned port, unsigned block, UBYTE* bytes)
{
    static const ULONG ports[] = {0xe138, 0xe150, 0xe168, 0xe180, 0xe254, 0xe274, 0xe764, 0xe780, 0xe79c, 0xe7b8};
    if (port >= sizeof(ports) / sizeof(ports[0]) || block > 255) {
        return FALSE;
    }
    ULONG bus = ports[port];
    if (!ddcLines(card, bus, 3) || !(read32(card, bus) & 2)) {
        return FALSE;
    }

    BOOL ok = TRUE;
    if (block >= 2) {
        ok = ddcStart(card, bus) && transferByte(card, bus, 0x60, FALSE, FALSE) >= 0 &&
            transferByte(card, bus, block / 2, FALSE, FALSE) >= 0;
    }
    ok = ok && ddcStart(card, bus) && transferByte(card, bus, 0xa0, FALSE, FALSE) >= 0 &&
        transferByte(card, bus, (block & 1) * 128, FALSE, FALSE) >= 0 && ddcStart(card, bus) &&
        transferByte(card, bus, 0xa1, FALSE, FALSE) >= 0;
    UBYTE sum = 0;
    for (unsigned i = 0; ok && i < 128; ++i) {
        int value = transferByte(card, bus, 255, TRUE, i == 127);
        ok = value >= 0;
        bytes[i] = value;
        sum += bytes[i];
    }
    ddcLines(card, bus, 0);
    ddcLines(card, bus, 1);
    ddcLines(card, bus, 3);
    return ok && !sum;
}

static BOOL digitalMonitor(struct G84Card* card, unsigned port)
{
    UBYTE bytes[128];
    return readG84Edid(card, port, 0, bytes) && !bytes[0] && bytes[1] == 255 && bytes[2] == 255 &&
        bytes[3] == 255 && bytes[4] == 255 && bytes[5] == 255 && bytes[6] == 255 && !bytes[7] &&
        (bytes[20] & 128);
}

static BOOL prepareDisplay(struct G84Card* card, const struct G84Firmware* firmware)
{
    struct ExecBase* SysBase = card->exec;
    struct NvidiaRegisters registers = nvidiaRegisterAccess(&card->pci);
    unsigned capacity = firmware->shadow_offset ? 0x10000 : G84_PROM_SIZE;
    uint8_t* image = AllocMem(capacity, MEMF_PUBLIC);
    if (!image) {
        return FALSE;
    }
    unsigned size = capacity;
    if (firmware->shadow_offset) {
        for (unsigned i = 0; i < size; i += 4) {
            uint32_t value = registers.read32(registers.context, firmware->shadow_offset + i);
            for (unsigned j = 0; j < 4; ++j) {
                image[i + j] = value >> (8 * j);
            }
        }
    } else {
        size = copyG84Prom(&registers, writeNvidiaRegister, image, capacity);
    }

    // BIT script pointers are 16-bit. Validate against the same bytes retained for modesetting.
    if (size > 0x10000) {
        size = 0x10000;
    }
    struct G84Init init;
    uint32_t strap = registers.read32(registers.context, 0x101000);
    if (strap != UINT32_MAX && describeG84Init(image, size, (strap >> 2) & 15, &init)) {
        unsigned count = calculateG84PixelClocks(image, size, init.pll_table, card->head, card->clocks);
        for (unsigned i = 0; i < count; ++i) {
            if (findG84TmdsScripts(image, size, init.display_table, &card->output, card->head, card->clocks[i].hz,
                    &card->scripts[card->clock_count])) {
                card->clocks[card->clock_count++] = card->clocks[i];
            }
        }
        if (card->clock_count) {
            card->bios_size = size;
            card->bios = AllocMem(card->bios_size, MEMF_PUBLIC);
            if (card->bios) {
                CopyMem(image, card->bios, card->bios_size);
            }
        }
    }
    FreeMem(image, capacity);
    return card->bios != NULL;
}

BOOL acquireG84(struct G84Card* card)
{
    struct ExecBase* SysBase = card->exec;
    struct Library* PCIEBase = card->pci.library;
    struct NvidiaRegisters registers = nvidiaRegisterAccess(&card->pci);
    struct G84Firmware firmware;

    if (!readG84Firmware(&registers, &firmware, writeNvidiaRegister) || !firmware.count) {
        return FALSE;
    }
    if (!firmware.vram) {
        if (coldStartG84(&card->pci, SysBase, NULL) != G84_COLD_READY ||
            !readG84Firmware(&registers, &firmware, writeNvidiaRegister)) {
            return FALSE;
        }
    }
    if (firmware.vram <= 0x100000) {
        return FALSE;
    }
    ULONG address = 0, aperture = 0, flags = 0;
    struct TagItem attrs[] = {{PRM_MemoryAddr1, (ULONG)&address}, {PRM_MemorySize1, (ULONG)&aperture},
        {PRM_MemoryFlags1, (ULONG)&flags}, {TAG_DONE, 0}};
    if (GetBoardAttrsA(card->pci.board, attrs) != 3 || flags & 1 || !address || aperture < 0x200000 ||
        aperture - 1 > ~address) {
        return FALSE;
    }
    card->size = firmware.vram - 0x100000 < aperture ? (ULONG)(firmware.vram - 0x100000) : aperture;
    card->size &= ~4095UL;
    if (card->size < 0x200000) {
        return FALSE;
    }
    APTR bus = pci_logic_to_physic_addr((APTR)address, card->pci.board);
    if (!bus) {
        return FALSE;
    }
    card->memory = ObtainPCIRegion(card->pci.board, (ULONG)bus, aperture);
    if (card->memory != (UBYTE*)address) {
        return FALSE;
    }
    card->lut = card->size - 4096;
    card->timer.tr_node.io_Message.mn_Length = sizeof(card->timer);
    if (OpenDevice(TIMERNAME, UNIT_MICROHZ, &card->timer.tr_node, 0)) {
        card->timer.tr_node.io_Device = NULL;
        return FALSE;
    }
    struct Device* TimerBase = card->timer.tr_node.io_Device;
    struct EClockVal now;
    card->frequency = ReadEClock(&now);
    if (!card->frequency) {
        return FALSE;
    }
    for (unsigned i = 0; i < firmware.count; ++i) {
        if (digitalMonitor(card, firmware.outputs[i].ddc)) {
            card->output = firmware.outputs[i];
            card->head = (card->output.heads & 1) ? 0 : 1;
            return prepareDisplay(card, &firmware);
        }
    }
    return FALSE;
}

BOOL releaseG84(struct G84Card* card)
{
    struct Library* PCIEBase = card->pci.library;
    struct ExecBase* SysBase = card->exec;

    if (card->bios) {
        FreeMem(card->bios, card->bios_size);
        card->bios = NULL;
    }
    if (card->timer.tr_node.io_Device) {
        CloseDevice(&card->timer.tr_node);
        card->timer.tr_node.io_Device = NULL;
    }
    if (card->memory) {
        ReleasePCIRegion(card->pci.board, card->memory);
        card->memory = NULL;
    }
    return !card->pci.board || releaseNvidiaRegisters(&card->pci);
}

static void setPixelClock(struct G84Card* card)
{
    const struct G84Clock* clock = card->clock;
    ULONG h = 0x800 * card->head;

    write32(card, 0x614100 + h, 0x10000610);
    write32(card, 0x614104 + h, (read32(card, 0x614104 + h) & 0xff00ff00) | (ULONG)clock->ma << 16 | clock->na);
    write32(card, 0x614108 + h,
        (read32(card, 0x614108 + h) & 0x8000ff00) | (ULONG)clock->p << 28 | (ULONG)clock->mb << 16 | clock->nb);
}

static BOOL transmitterScript(struct G84Card* card, unsigned script)
{
    struct NvidiaRegisters regs = nvidiaRegisterAccess(&card->pci);
    struct NvidiaPostIo io = {.context = regs.context, .read = regs.read32, .write = writeNvidiaRegister};
    return runG84TmdsScript(card->bios, card->bios_size, script, card->output.sor, &io);
}

static BOOL method(struct G84Card* card, ULONG address, ULONG value)
{
    if (card->failed) {
        return FALSE;
    }
    write32(card, 0x610304, value);
    write32(card, 0x610300, address | 0x80010001);
    ULONG start = ticks(card);

    while (read32(card, 0x610300) & 0x80000000) {
        ULONG events = read32(card, 0x610024) & 0x70;
        ULONG event = events & -events;

        if (event) {
            ULONG supervisor = read32(card, 0x610030);
            BOOL ok = TRUE;
            if (card->clock) {
                const struct NvidiaTmdsScripts* scripts = &card->scripts[card->clock - card->clocks];
                if (event == 0x20 && (supervisor & (0x200UL << card->head))) {
                    setPixelClock(card);
                }
                if ((supervisor & (0x80UL << card->head)) &&
                    (read32(card, 0x610b70 + 8 * card->output.sor) & (1UL << card->head))) {
                    if (event == 0x20) {
                        ok = transmitterScript(card, scripts->on[0]);
                        ULONG head_clock = 0x614200 + card->head * 0x800;
                        ULONG sor_clock = 0x614300 + card->output.sor * 0x800;
                        write32(card, head_clock, read32(card, head_clock) & ~0xfUL);
                        write32(card, sor_clock, read32(card, sor_clock) & ~0x707UL);
                    } else if (event == 0x40) {
                        ok = transmitterScript(card, scripts->on[1]);
                    }
                }
            }
            write32(card, 0x610024, event);
            write32(card, 0x610030, 0x80000000);
            if (!ok) {
                card->failed = TRUE;
                return FALSE;
            }
        }
        if (ticks(card) - start > card->frequency / 4) {
            card->failed = TRUE;
            return FALSE;
        }
    }
    return TRUE;
}

static BOOL headMethod(struct G84Card* card, ULONG addr, ULONG value)
{
    return method(card, addr + 0x400 * card->head, value);
}

BOOL switchG84Output(struct G84Card* card, BOOL enabled)
{
    ULONG sor = 0x61c000 + 0x800 * card->output.sor;

    if (!waitBits(card, sor + 4, 0x80000000, 0)) {
        return FALSE;
    }
    ULONG power = read32(card, sor + 4);
    if ((power & 1) != (ULONG)!!enabled) {
        write32(card, sor + 4, (power & ~1UL) | 0x80000000 | !!enabled);
    }
    return waitBits(card, sor + 0x30, 0x10000000, 0);
}

BOOL startG84(struct G84Card* card)
{
    struct Library* PCIEBase = card->pci.library;
    if (card->channel || card->failed) {
        return card->channel && !card->failed;
    }
    write32(card, 0x610184, read32(card, 0x614004));
    for (unsigned head = 0; head < 2; ++head) {
        for (unsigned i = 0; i < 16; i += 4) {
            write32(card, 0x610190 + head * 16 + i, read32(card, 0x616100 + head * 0x800 + i));
        }
    }
    for (unsigned i = 0; i < 3; ++i) {
        write32(card, 0x6101d0 + 4 * i, read32(card, 0x61a000 + 0x800 * i));
    }
    for (unsigned i = 0; i < 4; ++i) {
        write32(card, 0x6101e0 + 4 * i, read32(card, 0x61c000 + 0x800 * i));
    }
    if (read32(card, 0x610024) & 0x100) {
        write32(card, 0x610024, 0x100);
        write32(card, 0x6194e8, read32(card, 0x6194e8) & ~1UL);
        if (!waitBits(card, 0x6194e8, 2, 0)) {
            goto failed;
        }
    }
    write32(card, 0x610200, 0x2b00);
    ULONG start = ticks(card);
    ULONG state;
    while (((state = read32(card, 0x610200)) & 0x1e0000) != 0) {
        if ((state & 0x9f0000) == 0x20000) {
            write32(card, 0x610200, state | 0x800000);
        }
        if ((state & 0x3f0000) == 0x30000) {
            write32(card, 0x610200, state | 0x200000);
        }
        if (ticks(card) - start > card->frequency / 4) {
            goto failed;
        }
    }
    write32(card, 0x610300, 1);
    write32(card, 0x610200, 0x1000b03);
    if (!waitBits(card, 0x610200, 0x40000000, 0x40000000)) {
        goto failed;
    }
    if (!(read32(card, 0x610b74 + 8 * card->output.sor) & 3) && !transmitterScript(card, card->scripts[0].init)) {
        goto failed;
    }

    if (!switchG84Output(card, !(card->board->Flags & BIF_INDISPLAYCHAIN) || card->board->MoniSwitch)) {
        goto failed;
    }
    for (unsigned i = 0; i <= 256; ++i) {
        ULONG level = (i < 256 ? i : 255) * 0x101 >> 2;
        UBYTE* entry = card->memory + card->lut + 8 * i;
        pci_outl(level | (level << 16), entry);
        pci_outl(level, entry + 4);
    }
    write32(card, 0x610380, 0);
    write32(card, 0x610384, card->size - 1);
    write32(card, 0x610388, 0x150000);
    write32(card, 0x61038c, 0);
    card->channel = method(card, 0x84, 0) && method(card, 0x88, 0) && headMethod(card, 0x874, 0) &&
        headMethod(card, 0x800, 0) && headMethod(card, 0x810, 0) && headMethod(card, 0x82c, 0);
    return card->channel;

failed:
    card->failed = TRUE;
    return FALSE;
}

static ULONG pair(ULONG x, ULONG y)
{
    return x | (y << 16);
}

BOOL programG84(struct G84Card* card, struct ModeInfo* mode)
{
    if (!mode || (mode->Flags & ~(GMF_HPOLARITY | GMF_VPOLARITY | GMF_ALWAYSBORDER)) ||
        (mode->Depth != 16 && mode->Depth != 32) ||
        !mode->Width || !mode->Height || !mode->HorSyncSize || !mode->VerSyncSize) {
        return FALSE;
    }
    ULONG x = mode->Width, y = mode->Height;
    ULONG sx = x + mode->HorSyncStart, sy = y + mode->VerSyncStart;
    ULONG ht = mode->HorTotal, vt = mode->VerTotal;
    ULONG pitch = (x * (mode->Depth / 8) + 255) & ~255UL;
    if (sx + mode->HorSyncSize >= ht || sy + mode->VerSyncSize >= vt || y * pitch > card->lut) {
        return FALSE;
    }
    const struct G84Clock* clock = NULL;
    for (unsigned i = 0; i < card->clock_count; ++i) {
        if (mode->PixelClock == card->clocks[i].hz) {
            clock = &card->clocks[i];
            break;
        }
    }
    if (!clock || !startG84(card)) {
        return FALSE;
    }
    card->clock = clock;
    ULONG link = card->output.link == 2 ? 0x200 : 0x100;
    ULONG route = (1UL << card->head) | link | ((mode->Flags & GMF_HPOLARITY) ? 0x1000 : 0) |
        ((mode->Flags & GMF_VPOLARITY) ? 0x2000 : 0);

    return headMethod(card, 0x804, 0x800000 | (clock->hz + 500) / 1000) && headMethod(card, 0x808, 0) &&
        headMethod(card, 0x814, pair(ht, vt)) &&
        headMethod(card, 0x818, pair(mode->HorSyncSize - 1, mode->VerSyncSize - 1)) &&
        headMethod(card, 0x81c, pair(ht - sx - 1, vt - sy - 1)) &&
        headMethod(card, 0x820, pair(ht - sx + x - 1, vt - sy + y - 1)) && headMethod(card, 0x868, pair(x, y)) &&
        headMethod(card, 0x86c, pitch | 0x100000) && headMethod(card, 0x870, mode->Depth == 16 ? 0xe800 : 0xcf00) &&
        headMethod(card, 0x8a0, 0) && headMethod(card, 0x8a4, 0) && headMethod(card, 0x8a8, 0x40000) &&
        headMethod(card, 0x8c0, 0) && headMethod(card, 0x8c8, pair(x, y)) && headMethod(card, 0x8d4, 0) &&
        headMethod(card, 0x8d8, pair(x, y)) && headMethod(card, 0x8dc, pair(x, y)) &&
        headMethod(card, 0x880, 0x05000000) && headMethod(card, 0x860, 0) && headMethod(card, 0x864, 0) &&
        method(card, 0x600 + 0x40 * card->output.sor, route) && (!card->visible || displayG84(card, TRUE));
}

BOOL displayG84(struct G84Card* card, BOOL enabled)
{
    if (card->clock) {
        // Commit the scanout surface and its color lookup table together.
        // A blank head has neither DMA context bound.
        if (!headMethod(card, 0x840, enabled ? 0xc0000000 : 0) ||
            !headMethod(card, 0x844, enabled ? card->lut >> 8 : 0) || !headMethod(card, 0x85c, enabled ? 1 : 0) ||
            !headMethod(card, 0x874, enabled ? 1 : 0) || !method(card, 0x80, 0)) {
            return FALSE;
        }
    }
    card->visible = enabled;
    return TRUE;
}

BOOL panG84(struct G84Card* card, ULONG offset, ULONG pitch, UWORD width, UWORD height, UWORD x, UWORD y)
{
    return card->clock && !(offset & 255) && headMethod(card, 0x860, offset >> 8) &&
        headMethod(card, 0x868, pair(width, height)) && headMethod(card, 0x86c, pitch | 0x100000) &&
        headMethod(card, 0x8c0, pair(x, y)) && (!card->visible || method(card, 0x80, 0));
}

BOOL blankG84(struct G84Card* card)
{
    ULONG line = read32(card, 0x616340 + card->head * 0x800) & 0xffff;
    ULONG h = 0x540 * card->head;
    ULONG end = read32(card, 0x610aec + h) >> 16;
    ULONG start = read32(card, 0x610af4 + h) >> 16;
    return line <= end || line > start;
}

void waitG84(struct G84Card* card, BOOL end)
{
    ULONG start = ticks(card);

    while (card->clock && blankG84(card) == !!end && ticks(card) - start < card->frequency / 10) {
    }
}
