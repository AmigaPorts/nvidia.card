/* SPDX-License-Identifier: MPL-2.0 */
#include "pci.h"
#include "post.h"
#include <devices/timer.h>
#include <exec/memory.h>
#define __NOLIBBASE__
#include <proto/exec.h>
#include <proto/pcie.h>
#include <proto/timer.h>

struct BootTimer {
    struct timerequest request;
    ULONG frequency;
};

static void delayUs(void* context, unsigned us)
{
    struct BootTimer* timer = context;
    struct Device* TimerBase = timer->request.tr_node.io_Device;
    struct EClockVal start, now;
    ULONG ticks = ((uint64_t)us * timer->frequency + 999999) / 1000000;

    ReadEClock(&start);
    do {
        ReadEClock(&now);
    } while (now.ev_lo - start.ev_lo < ticks);
}

enum G84ColdResult coldStartG84(struct NvidiaPci* pci, struct ExecBase* SysBase, unsigned* failure)
{
    struct NvidiaRegisters registers = nvidiaRegisterAccess(pci);
    if (registers.size < 0x1000000 || ((registers.read32(pci, 0) >> 20) & 0x1ff) != 0x84) {
        return G84_COLD_UNAVAILABLE;
    }
    struct BootTimer timer = {0};
    struct G84PostIo io = {.context = pci,
        .read = registers.read32,
        .write = writeNvidiaRegister,
        .read_byte = readNvidiaByte,
        .write_byte = writeNvidiaByte,
        .delay = delayUs,
        .timer = &timer};
    uint8_t horizontal, repaint;
    uint32_t vram = registers.read32(pci, 0x10020c);
    if (vram == UINT32_MAX || !readG84BootCrtc(&io, &horizontal, &repaint)) {
        return G84_COLD_UNAVAILABLE;
    }
    if (horizontal || repaint || vram) {
        return G84_COLD_ALREADY;
    }
    uint32_t strap = registers.read32(pci, 0x101000);
    if (strap == UINT32_MAX) {
        return G84_COLD_UNAVAILABLE;
    }

    uint8_t* image = AllocMem(G84_PROM_SIZE, MEMF_PUBLIC);
    if (!image) {
        return G84_COLD_UNAVAILABLE;
    }
    enum G84ColdResult result = G84_COLD_UNAVAILABLE;
    unsigned size = copyG84Prom(&registers, writeNvidiaRegister, image, G84_PROM_SIZE);
    // copyG84Prom has validated the legacy image checksum, PCIR and its extent.
    if (size) {
        unsigned pcir = image[0x18] | (unsigned)image[0x19] << 8;
        struct Library* PCIEBase = pci->library;
        if (pci_read_config_word(2, pci->board) != (image[pcir + 6] | (unsigned)image[pcir + 7] << 8)) {
            size = 0;
        }
    }
    timer.request.tr_node.io_Message.mn_Length = sizeof(timer.request);
    if (size && !OpenDevice(TIMERNAME, UNIT_MICROHZ, &timer.request.tr_node, 0)) {
        struct Device* TimerBase = timer.request.tr_node.io_Device;
        struct EClockVal now;
        timer.frequency = ReadEClock(&now);
        if (timer.frequency) {
            if (runG84Post(image, size, (strap >> 2) & 15, &io, failure)) {
                vram = registers.read32(pci, 0x10020c);
                result = vram && vram != UINT32_MAX ? G84_COLD_READY : G84_COLD_NO_MEMORY;
            } else {
                result = G84_COLD_INVALID;
            }
        }
        CloseDevice(&timer.request.tr_node);
    }
    FreeMem(image, G84_PROM_SIZE);
    return result;
}
