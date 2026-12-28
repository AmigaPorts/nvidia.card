/* SPDX-License-Identifier: MPL-2.0 */
#include "os4/board.h"
#include "gm206_post.h"

#include <devices/timer.h>
#include <interfaces/exec.h>
#include <interfaces/timer.h>

static void delayUs(void* context, unsigned us)
{
    struct NvidiaBoard* card = context;
    struct EClockVal start, now;
    ULONG ticks = ((uint64_t)us * card->frequency + 999999) / 1000000;

    card->timer->ReadEClock(&start);
    do {
        card->timer->ReadEClock(&now);
    } while (now.ev_lo - start.ev_lo < ticks);
}

static bool openClock(struct NvidiaBoard* card)
{
    struct ExecIFace* exec = card->bus.exec;
    card->reply = exec->AllocSysObject(ASOT_PORT, NULL);
    if (!card->reply) {
        return false;
    }

    const struct TagItem tags[] = {
        {ASOIOR_Size, sizeof(struct TimeRequest)}, {ASOIOR_ReplyPort, (ULONG)card->reply}, {TAG_DONE, 0}
    };
    card->request = exec->AllocSysObject(ASOT_IOREQUEST, tags);
    if (!card->request) {
        return false;
    }
    struct IORequest* request = &card->request->Request;
    if (exec->OpenDevice(TIMERNAME, UNIT_MICROHZ, request, 0)) {
        request->io_Device = NULL;
        return false;
    }

    card->timer = (APTR)exec->GetInterface((struct Library*)request->io_Device, "main", 1, NULL);
    struct EClockVal start;
    card->frequency = card->timer ? card->timer->ReadEClock(&start) : 0;
    return card->frequency != 0;
}

static bool prepareFirmware(struct NvidiaBoard* card)
{
    struct NvidiaBus* bus = &card->bus;
    struct Gm206Output* out = &card->output;
    struct NvidiaRegisters regs = {bus, bus->bars[0].size, readNvidiaMmio};
    out->display = (struct Gm206HdmiIo){regs, writeNvidiaMmio, card, delayUs};
    out->firmware_io = (struct NvidiaPostIo){bus, readNvidiaMmio, writeNvidiaMmio,
        readNvidiaMmioByte, writeNvidiaMmioByte, delayUs, card};

    card->bios = bus->exec->AllocVecTags(GM206_PROM_SIZE, AVT_Type, MEMF_SHARED, TAG_DONE);
    if (!card->bios) {
        return false;
    }
    unsigned size = copyGm206FirmwareRom(&out->display, card->bios, GM206_PROM_SIZE);
    struct Gm206DisplayDirectory directory;
    if (size < 0x1a || !readGm206DisplayDirectory(card->bios, size, &directory)) {
        return false;
    }

    unsigned pcir = card->bios[0x18] | (unsigned)card->bios[0x19] << 8;
    if (pcir > size || size - pcir < 8 || card->bios[pcir + 4] != 0xde || card->bios[pcir + 5] != 0x10 ||
        card->bios[pcir + 6] != 0x01 || card->bios[pcir + 7] != 0x14) {
        return false;
    }
    enum Gm206ColdResult result = postGm206(&out->display, readNvidiaMmioByte, writeNvidiaMmioByte, card->bios, size);
    if (result != GM206_COLD_READY && result != GM206_COLD_ALREADY) {
        return false;
    }

    out->cold_init = result == GM206_COLD_READY;
    out->rom = card->bios;
    out->rom_size = directory.legacy_size;
    return true;
}

static bool findMonitor(struct NvidiaBoard* card)
{
    struct Gm206Output* out = &card->output;
    struct NvidiaDisplay state;
    if (readGm206Display(&out->display.registers, &state) != NVIDIA_DISPLAY_OK || !state.sor_mask) {
        return false;
    }

    // Only take an idle engine. Do not steal a firmware or another driver's scanout.
    for (unsigned i = 0; i < state.head_count; ++i) {
        if (state.heads[i].pixel_clock_hz) {
            return false;
        }
    }
    for (unsigned i = 0; i < GM206_MAX_SORS; ++i) {
        if (state.sors[i].heads) {
            return false;
        }
    }

    struct Gm206Hdmi port;
    for (unsigned i = 0; findGm206Port(out->rom, out->rom_size, i, &port); ++i) {
        unsigned heads = port.heads & state.head_mask;
        bool (*readEdid)(const struct Gm206HdmiIo*, const struct Gm206Hdmi*, unsigned, uint8_t*) =
            port.native_dp ? readGm206DpEdid : readGm206HdmiEdid;
        UBYTE base[128];
        if (!heads || !readEdid(&out->display, &port, 0, base)) {
            continue;
        }

        if (!bindGm206Hdmi(&out->display, &port, &out->binding)) {
            if (out->binding.links) {
                return false;
            }
            continue;
        }
        out->port = port;
        out->head = __builtin_ctz(heads);
        if (!initGm206OutputCaps(&out->display, out->head, out->binding.sor)) {
            return false;
        }

        unsigned blocks = 1u + base[126];
        struct ExecIFace* exec = card->bus.exec;
        card->edid = exec->AllocVecTags(blocks * 128, AVT_Type, MEMF_SHARED, TAG_DONE);
        if (!card->edid) {
            return false;
        }

        exec->CopyMem(base, card->edid, sizeof(base));
        card->edid_size = sizeof(base);
        for (unsigned block = 1; block < blocks; ++block) {
            if (!readEdid(&out->display, &port, block, card->edid + card->edid_size)) {
                break;
            }
            card->edid_size += 128;
        }
        if (!port.native_dp) {
            readGm206AudioEdid(card->edid, card->edid_size, &out->audio);
        }
        return true;
    }

    return false;
}

static bool openChannel(struct NvidiaBoard* card)
{
    struct NvidiaBus* bus = &card->bus;
    struct Gm206Output* out = &card->output;
    struct Gm206Vram vram;
    struct Gm206VramRange range;
    struct NvidiaRegisters aperture = {bus, bus->bars[1].size, readNvidiaVram};

    if (readNvidiaMmio(bus, 0x1704) != 0 || !readGm206Vram(&out->display.registers, &vram) ||
        !findGm206VramRange(&out->display, vram.normal, aperture.size, &range)) {
        return false;
    }

    UBYTE* instance = bus->exec->AllocVecTags(GM206_DISPLAY_INSTANCE_BYTES, AVT_Type, MEMF_SHARED, TAG_DONE);
    if (!instance) {
        return false;
    }

    bool ready = openGm206Channel(&card->channel, &out->display, &aperture, writeNvidiaVram, range,
        instance, GM206_DISPLAY_INSTANCE_BYTES);
    bus->exec->FreeVec(instance);
    if (!ready) {
        return false;
    }

    out->ch = &card->channel;
    out->lut_offset = 512;
    return writeGm206LinearLut(bus->bars[1].address + card->channel.dma_base + out->lut_offset,
        GM206_LINEAR_LUT_BYTES);
}

bool closeNvidiaDisplay(struct NvidiaBoard* card)
{
    struct ExecIFace* exec = card->bus.exec;
    struct Gm206Output* out = &card->output;
    // Keep ownership, mappings and the clock on timeout. A live channel may
    // still reference its instance memory until it acknowledges shutdown.
    if (card->initialized || (out->attached && !blankGm206Output(out)) ||
        (card->channel.owned && !closeGm206Channel(&card->channel)) ||
        (out->binding.links && !unbindGm206Hdmi(&out->display, &out->binding))) {
        return false;
    }

    if (!releaseNvidiaBus(&card->bus)) {
        return false;
    }
    if (card->timer) {
        exec->DropInterface((struct Interface*)card->timer);
    }
    if (card->request) {
        if (card->request->Request.io_Device) {
            exec->CloseDevice(&card->request->Request);
        }
        exec->FreeSysObject(ASOT_IOREQUEST, card->request);
    }
    if (card->reply) {
        exec->FreeSysObject(ASOT_PORT, card->reply);
    }
    if (card->bios) {
        exec->FreeVec(card->bios);
    }
    if (card->edid) {
        exec->FreeVec(card->edid);
    }
    if (card->modes) {
        exec->FreeVec(card->modes);
    }
    *card = (struct NvidiaBoard){0};
    return true;
}

bool openNvidiaDisplay(struct NvidiaBoard* card, struct ExecIFace* exec)
{
    if (!acquireNvidiaBus(&card->bus, exec)) {
        return false;
    }

    if (!openClock(card) || !prepareFirmware(card) || !findMonitor(card) || !openChannel(card)) {
        closeNvidiaDisplay(card);
        return false;
    }

    exec->InitSemaphore(&card->lock);
    return true;
}
