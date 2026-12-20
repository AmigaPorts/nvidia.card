/* SPDX-License-Identifier: MPL-2.0 */
#include <exec/execbase.h>
#include <exec/memory.h>
#include <dos/dos.h>
#include <dos/dosextens.h>
#include <workbench/startup.h>
#include <libraries/pcitags.h>
#include <stdint.h>

#define __NOLIBBASE__
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/pcie.h>
#include <proto/timer.h>

#include "pci.h"
#include "g84.h"
#include "gm206_firmware.h"
#include "gm206_post.h"
#include "gm206_vram.h"
#include "nvidia_timer.h"
#include "post.h"

static LONG probe(struct ExecBase* SysBase);

LONG __attribute__((used, section(".text.entry"))) _start(void)
{
    struct ExecBase* SysBase = *(struct ExecBase**)4;
    struct Process* process = (APTR)SysBase->ThisTask;
    struct Message* message = NULL;
    if (!process->pr_CLI) {
        WaitPort(&process->pr_MsgPort);
        message = GetMsg(&process->pr_MsgPort);
    }
    // This is a Shell diagnostic; Workbench has no redirected output stream.
    LONG result = message ? RETURN_ERROR : probe(SysBase);
    if (message) {
        Forbid();
        ReplyMsg(message);
    }
    return result;
}

static const char version[] __attribute__((used)) = VERSION_STRING;

static void printDisplay(struct DosLibrary* DOSBase, const struct NvidiaDisplay* display)
{
    Printf((CONST_STRPTR) "GM206 revision %lu, %lu heads, availability mask %08lx\n", display->boot0 & 255,
        display->head_count, display->head_mask);
    for (unsigned i = 0; i < GM206_MAX_SORS; ++i) {
        if (display->sor_mask & (1U << i)) {
            Printf((CONST_STRPTR) "SOR %lu armed head mask %lx, protocol %lx\n", (ULONG)i,
                (ULONG)display->sors[i].heads, (ULONG)display->sors[i].protocol);
        }
    }

    for (unsigned i = 0; i < display->head_count; ++i) {
        if (!(display->head_mask & (1U << i))) {
            continue;
        }
        const struct NvidiaHead* head = &display->heads[i];
        Printf((CONST_STRPTR) "Head %lu output %08lx control %08lx pixel clock %lu Hz\n", (ULONG)i, head->output,
            head->control, head->pixel_clock_hz);
        Printf((CONST_STRPTR) "  H: total %lu sync-end %lu blank-end %lu blank-start %lu\n", (ULONG)head->htotal,
            (ULONG)head->hsync_end, (ULONG)head->hblank_end, (ULONG)head->hblank_start);
        Printf((CONST_STRPTR) "  V: total %lu sync-end %lu blank-end %lu blank-start %lu\n", (ULONG)head->vtotal,
            (ULONG)head->vsync_end, (ULONG)head->vblank_end, (ULONG)head->vblank_start);
        Printf((CONST_STRPTR) "  Position %lu,%lu; timing intervals %s\n", (ULONG)head->hline, (ULONG)head->vline,
            (ULONG)(uintptr_t)(validNvidiaTiming(head) ? "valid" : "inactive or invalid"));
    }
}

static const char* pciFailure(enum NvidiaPciResult result)
{
    switch (result) {
        case NVIDIA_PCI_BUSY:
            return "PCI device is already owned";
        case NVIDIA_PCI_DISABLED:
            return "PCI memory decoding is disabled";
        case NVIDIA_PCI_UNMAPPED:
            return "BAR0 is not accessible through the PCI library";
        default:
            return "invalid PCI attributes";
    }
}

static BOOL saveProm(struct ExecBase* SysBase, struct DosLibrary* DOSBase, const struct NvidiaRegisters* registers,
    BOOL enable_decode, CONST_STRPTR path)
{
    UBYTE* image = AllocMem(G84_PROM_SIZE, MEMF_PUBLIC);
    if (!image) {
        PutStr("Insufficient memory for the option ROM.\n");
        return FALSE;
    }

    unsigned size = copyG84Prom(registers, enable_decode ? writeNvidiaRegister : NULL, image, G84_PROM_SIZE);
    BOOL saved = FALSE;
    if (size) {
        uint32_t boot = registers->read32(registers->context, 0x101000);
        struct G84Init init;
        if (boot != UINT32_MAX) {
            unsigned strap = (boot >> 2) & 15;
            Printf((CONST_STRPTR) "G84 memory strap %lu (PEXTDEV_BOOT_0 %08lx).\n", (ULONG)strap, (ULONG)boot);
            if (describeG84Init(image, size, strap, &init)) {
                Printf((CONST_STRPTR) "Init table %04lx: %lu main scripts, RAM group %lu of %lu (zero-based).\n",
                    (ULONG)init.script_table, (ULONG)init.scripts, (ULONG)init.group, (ULONG)init.groups);
                unsigned failure;
                if (runG84Post(image, size, strap, NULL, &failure)) {
                    PutStr("Boot scripts and requested PLL settings validated.\n");
                } else {
                    Printf((CONST_STRPTR) "Cannot decode boot scripts at ROM offset %04lx.\n", (ULONG)failure);
                }
            }
        }

        BPTR output = Open(path, MODE_NEWFILE);
        if (output) {
            saved = Write(output, image, size) == (LONG)size;
            if (!Close(output)) {
                saved = FALSE;
            }
        }
        if (saved) {
            Printf((CONST_STRPTR) "Saved %lu bytes of G84 firmware to %s.\n", (ULONG)size, (ULONG)path);
        } else {
            PutStr("Could not write the complete ROM file.\n");
        }
    } else {
        PutStr("Cannot read a valid G84 PCI option ROM. ENABLE permits selecting the physical PROM.\n");
    }

    FreeMem(image, G84_PROM_SIZE);
    return saved;
}

// Publish a complete snapshot under a new name, as P96Modes does for profiles.
static BOOL saveSnapshot(struct ExecBase* SysBase, struct DosLibrary* DOSBase, CONST_STRPTR path, const uint8_t* data,
    ULONG size)
{
    static const char leaf[] = "NvidiaInfo-00000000.tmp";
    static const char digits[] = "0123456789abcdef";
    ULONG prefix = FilePart(path) - path;
    STRPTR temp = AllocVec(prefix + sizeof(leaf), MEMF_PUBLIC);
    if (!temp) {
        return FALSE;
    }

    CopyMem((APTR)path, temp, prefix);
    CopyMem((APTR)leaf, temp + prefix, sizeof(leaf));
    ULONG task = (ULONG)FindTask(NULL);
    for (unsigned i = 0; i < 8; ++i) {
        temp[prefix + sizeof("NvidiaInfo-") - 1 + i] = digits[(task >> (28 - i * 4)) & 15];
    }

    BOOL saved = FALSE;
    BPTR existing = Lock(temp, ACCESS_READ);
    if (existing) {
        UnLock(existing);
    } else if (IoErr() == ERROR_OBJECT_NOT_FOUND) {
        BPTR file = Open(temp, MODE_NEWFILE);
        if (file) {
            saved = Write(file, (APTR)data, size) == (LONG)size;
            if (!Close(file)) {
                saved = FALSE;
            }
            if (saved) {
                saved = Rename(temp, path);
            }
            if (!saved) {
                DeleteFile(temp);
            }
        }
    }

    FreeVec(temp);
    return saved;
}

static void reportTmdsScripts(struct DosLibrary* DOSBase, struct Gm206HdmiIo* io, const struct Gm206Hdmi* port,
    const uint8_t* image, unsigned image_size, uint32_t hz, unsigned tx_link)
{
    struct NvidiaDisplay display;
    if (readGm206Display(&io->registers, &display) != NVIDIA_DISPLAY_OK || !(display.head_mask & port->heads)) {
        return;
    }

    struct Gm206DisplayDirectory directory;
    if (!readGm206DisplayDirectory(image, image_size, &directory)) {
        return;
    }
    unsigned head = __builtin_ctz(display.head_mask & port->heads);
    for (unsigned sor = 0; sor < GM206_MAX_SORS; ++sor) {
        if (!(display.sor_mask & (1u << sor))) {
            continue;
        }
        struct Gm206TmdsMode mode;
        if (!prepareGm206TmdsMode(image, &directory, port, head, sor, tx_link, hz, &mode)) {
            Printf((CONST_STRPTR) "  No usable single-link TMDS configuration for head %lu SOR %lu.\n",
                (ULONG)head, (ULONG)sor);
            continue;
        }
        Printf((CONST_STRPTR) "  Head %lu SOR %lu VPLL resolves %lu Hz to %lu Hz (M %lu N %lu P %lu fraction %lu).\n",
            (ULONG)head, (ULONG)sor, (ULONG)hz, (ULONG)mode.clock.hz, (ULONG)mode.clock.m, (ULONG)mode.clock.n,
            (ULONG)mode.clock.p, (ULONG)mode.clock.fraction);
        Printf((CONST_STRPTR) "  TMDS firmware scripts: attach %04lx/%04lx, detach %04lx/%04lx.\n",
            (ULONG)mode.scripts.on[0], (ULONG)mode.scripts.on[1], (ULONG)mode.scripts.off[0], (ULONG)mode.scripts.off[1]);
    }
}

static LONG probeMonitor(struct ExecBase* SysBase, struct DosLibrary* DOSBase, struct Gm206HdmiIo* io,
    const struct Gm206Hdmi* port, const uint8_t* image, unsigned image_size, CONST_STRPTR* path)
{
    const char* type = port->native_dp ? "DisplayPort" :
        (port->type == 0x61 || port->type == 0x63) ? "HDMI" :
        gm206DviConnector(port->type) ? "DVI" : "DisplayPort (TMDS)";
    Printf((CONST_STRPTR) "  %s connector %lu heads %lx pads %lx links %lx DDC %lu AUX %lu\n",
        (ULONG)type, (ULONG)port->connector, (ULONG)port->heads, (ULONG)port->pads, (ULONG)port->links,
        (ULONG)port->drive, (ULONG)port->aux);

    struct Gm206SorRoute route;
    enum Gm206RouteState routing = readGm206SorRoute(&io->registers, port, &route);
    switch (routing) {
        case GM206_ROUTE_ASSIGNED:
            Printf((CONST_STRPTR) "  Output pad routed to SOR %lu, transmitter link mask %lx.\n",
                (ULONG)route.sor, (ULONG)route.links);
            break;
        case GM206_ROUTE_OFF:
            PutStr("  Output pad has no transmitter assigned.\n");
            break;
        case GM206_ROUTE_INVALID:
            PutStr("  Transmitter routing unavailable or inconsistent.\n");
            break;
    }

    uint8_t base[128];
    if (port->native_dp) {
        uint8_t caps[16];
        if (!gm206Aux(io, port->aux, 9, 0, caps, sizeof(caps))) {
            PutStr("  No DisplayPort receiver on AUX.\n");
            return RETURN_WARN;
        }
        Printf((CONST_STRPTR)"  DPCD %02lx, rate code %02lx, %lu lanes.\n",
            (ULONG)caps[0], (ULONG)caps[1], (ULONG)(caps[2] & 31));
    }
    bool (*readBlock)(const struct Gm206HdmiIo*, const struct Gm206Hdmi*, unsigned, uint8_t*) =
        port->native_dp ? readGm206DpEdid : readGm206HdmiEdid;
    if (!readBlock(io, port, 0, base)) {
        PutStr("  No valid digital monitor EDID on this connector.\n");
        return RETURN_WARN;
    }

    Printf((CONST_STRPTR) "  EDID %lu.%lu manufacturer %04lx product %04lx extensions %lu\n",
        (ULONG)base[18], (ULONG)base[19], ((ULONG)base[8] << 8) | base[9], base[10] | ((ULONG)base[11] << 8),
        (ULONG)base[126]);
    if (base[54] || base[55]) {
        ULONG clock_khz = (base[54] | (ULONG)base[55] << 8) * 10;
        Printf((CONST_STRPTR) "  First detailed timing %lux%lu at %lu kHz.\n",
            base[56] | ((ULONG)(base[58] & 0xf0) << 4), base[59] | ((ULONG)(base[61] & 0xf0) << 4), clock_khz);

        if (!port->native_dp && routing != GM206_ROUTE_INVALID) {
            // An unassigned pad uses transmitter A for a single-link mode.
            unsigned tx_link = routing == GM206_ROUTE_ASSIGNED && route.links == 2 ? 2 : 1;
            reportTmdsScripts(DOSBase, io, port, image, image_size, clock_khz * 1000, tx_link);
        }
    }

    ULONG size = (base[126] + 1u) * sizeof(base);
    uint8_t* edid = AllocVec(size, MEMF_PUBLIC);
    if (!edid) {
        PutStr("  Cannot allocate monitor EDID buffer.\n");
        return RETURN_FAIL;
    }

    CopyMem(base, edid, sizeof(base));
    LONG result = RETURN_OK;
    for (unsigned i = 1; i <= base[126]; ++i) {
        uint8_t* block = edid + i * sizeof(base);
        if (readBlock(io, port, i, block)) {
            Printf((CONST_STRPTR) "  EDID block %lu tag %02lx checksum valid.\n", (ULONG)i, (ULONG)block[0]);
        } else {
            Printf((CONST_STRPTR) "  Cannot read a checksum-valid EDID block %lu.\n", (ULONG)i);
            result = RETURN_ERROR;
        }
    }

    if (result == RETURN_OK && *path) {
        if (saveSnapshot(SysBase, DOSBase, *path, edid, size)) {
            Printf((CONST_STRPTR) "  Saved %lu bytes to %s.\n", size, (ULONG)*path);
        } else {
            PutStr("  Cannot save EDID. Specify a new file in a writable directory.\n");
            result = RETURN_ERROR;
        }
        *path = NULL;
    }

    FreeVec(edid);
    return result;
}

static LONG probeHdmi(struct ExecBase* SysBase, struct DosLibrary* DOSBase, struct NvidiaRegisters registers,
    ULONG device, CONST_STRPTR* path, CONST_STRPTR rom_path, BOOL post, BOOL all_ports)
{
    unsigned capacity = (rom_path || post) ? GM206_PROM_SIZE : GM206_LEGACY_ROM_MAX;
    uint8_t* image = AllocMem(capacity, MEMF_PUBLIC);
    if (!image) {
        PutStr("  Insufficient memory for the board firmware.\n");
        return RETURN_FAIL;
    }

    struct NvidiaTimer timer = {0};
    struct Gm206HdmiIo io = {registers, writeNvidiaRegister, &timer, delayNvidiaUs};
    unsigned size = (rom_path || post) ? copyGm206FirmwareRom(&io, image, capacity) : copyGm206LegacyRom(&io, image, capacity);
    LONG result = RETURN_ERROR;
    if (!size) {
        PutStr("  Cannot read the requested board firmware images from the GTX 960.\n");
        goto free_image;
    }

    unsigned pcir = image[0x18] | (unsigned)image[0x19] << 8;
    if ((image[pcir + 6] | (ULONG)image[pcir + 7] << 8) != device) {
        PutStr("  VBIOS PCI device ID does not match this board.\n");
        goto free_image;
    }

    if (rom_path) {
        if (!saveSnapshot(SysBase, DOSBase, rom_path, image, size)) {
            PutStr("  Cannot save firmware. Specify a new file in a writable directory.\n");
            goto free_image;
        }
        Printf((CONST_STRPTR) "  Saved %lu bytes of board firmware to %s.\n", (ULONG)size, (ULONG)rom_path);

        struct Gm206PerformanceLimits limits;
        if (readGm206PerformanceLimits(image, size, &limits)) {
            Printf((CONST_STRPTR) "  VBIOS rated row ID %02lx, core %lu MHz, performance script offset %08lx.\n",
                (ULONG)limits.rated_pstate, (limits.rated_gpc_limit + 1UL) / 2, (ULONG)limits.settings_script);
            if (limits.boost_gpc_limit) {
                Printf((CONST_STRPTR) "  VBIOS boost core %lu MHz.\n", (limits.boost_gpc_limit + 1UL) / 2);
            }
            if (limits.rated_memory_mhz) {
                Printf((CONST_STRPTR) "  VBIOS rated MCLK %lu MHz.\n", (ULONG)limits.rated_memory_mhz);
            }
        }
    }

    timer.request.tr_node.io_Message.mn_Length = sizeof(timer.request);
    if (OpenDevice(TIMERNAME, UNIT_MICROHZ, &timer.request.tr_node, 0)) {
        PutStr("  Cannot open timer.device for DDC.\n");
        goto free_image;
    }

    struct Device* TimerBase = timer.request.tr_node.io_Device;
    struct EClockVal now;
    timer.frequency = ReadEClock(&now);
    struct Gm206Hdmi port;
    if (!timer.frequency) {
        PutStr("  Cannot read E-clock frequency.\n");
        goto close_timer;
    }
    if (post) {
        enum Gm206ColdResult cold = postGm206(&io, readNvidiaByte, writeNvidiaByte, image, size);
        Printf((CONST_STRPTR) "  PMU startup %s, mailbox %08lx, firmware scratch %08lx.\n",
            (ULONG)gm206ColdMessage(cold), registers.read32(registers.context, 0x10a040), registers.read32(registers.context, 0x02240c));
        if (cold != GM206_COLD_READY && cold != GM206_COLD_ALREADY) {
            goto close_timer;
        }
    }

    struct Gm206Vram vram;
    struct Gm206PostInfo info;
    if (readGm206PostState(&registers, readNvidiaByte, writeNvidiaByte, &info) == GM206_POST_COMPLETE) {
        if (!readGm206Vram(&registers, &vram)) {
            PutStr("  Cannot read initialized VRAM topology.\n");
            goto close_timer;
        }
        Printf((CONST_STRPTR) "  VRAM %lu MiB across %lu framebuffer partitions.\n",
            (ULONG)(vram.total >> 20), (ULONG)vram.partition_count);
        for (unsigned i = 0; i < vram.partition_count; ++i) {
            Printf((CONST_STRPTR) "    FBP %lu: %lu MiB, %lu active LTCs.\n", (ULONG)i,
                (ULONG)vram.partitions[i].size_mib, (ULONG)vram.partitions[i].ltc_count);
        }
    }

    bool (*findPort)(const uint8_t*, unsigned, unsigned, struct Gm206Hdmi*) =
        all_ports ? findGm206Port : findGm206Hdmi;
    if (!findPort(image, size, 0, &port)) {
        PutStr("  No matching digital connector in the VBIOS.\n");
    } else {
        unsigned index = 0;
        BOOL connected = FALSE;
        result = RETURN_OK;
        do {
            LONG status = probeMonitor(SysBase, DOSBase, &io, &port, image, size, path);
            if (status == RETURN_OK) {
                connected = TRUE;
            } else if (status >= RETURN_ERROR && status > result) {
                result = status;
            }
        } while (findPort(image, size, ++index, &port));

        if (!connected && result == RETURN_OK) {
            result = RETURN_WARN;
        }
    }

close_timer:
    CloseDevice(&timer.request.tr_node);
free_image:
    FreeMem(image, capacity);
    return result;
}

static void printLinkEnd(struct Library* PCIEBase, struct DosLibrary* DOSBase, struct pci_dev* device,
    const char* name)
{
    struct NvidiaLink link = readNvidiaLink(PCIEBase, device);
    if (!link.speed) {
        Printf((CONST_STRPTR)"  %s link %s\n", (ULONG)name, (ULONG)(link.training ? "training" : "unavailable"));
        return;
    }

    Printf((CONST_STRPTR)"  %s Gen%lu x%lu", (ULONG)name, (ULONG)link.speed, (ULONG)link.width);
    if (link.maximum) {
        Printf((CONST_STRPTR)"  max Gen%lu", (ULONG)link.maximum);
    }
    if (link.target) {
        Printf((CONST_STRPTR)"  target Gen%lu", (ULONG)link.target);
    }
    PutStr("\n");

    // AER status bits are latched. Preserve them for subsequent inspections.
    ULONG aer = FindExtCapability(device, 1);
    if (aer >= 0x100 && aer <= 0xfec && !(aer & 3) && (ReadExtConfigLong(aer, device) & 0xffff) == 1) {
        ULONG corrected = ReadExtConfigLong(aer + 16, device);
        ULONG uncorrectable = ReadExtConfigLong(aer + 4, device);
        if (corrected != ~0UL && uncorrectable != ~0UL) {
            Printf((CONST_STRPTR)"    AER flags  corrected %08lx  uncorrectable %08lx\n", corrected, uncorrectable);
        }
    }
}

static void printLink(struct Library* PCIEBase, struct DosLibrary* DOSBase, struct pci_dev* board, ULONG bus)
{
    printLinkEnd(PCIEBase, DOSBase, board, "GPU");
    if (!bus || bus > 255) {
        return;
    }

    struct pci_dev* bridge = NULL;
    struct pci_dev* device = NULL;
    while ((device = pci_find_device(0xffff, 0xffff, device))) {
        if ((device->devclass >> 8) != 0x0604) {
            continue;
        }
        ULONG buses = pci_read_config_long(0x18, device);
        if (buses != ~0UL && ((buses >> 8) & 255) == bus) {
            if (bridge) {
                PutStr("  Multiple bridges match this bus\n");
                return;
            }
            bridge = device;
        }
    }
    if (bridge) {
        printLinkEnd(PCIEBase, DOSBase, bridge, "Bridge");
    } else {
        PutStr("  Upstream bridge unavailable\n");
    }
}

static LONG probe(struct ExecBase* SysBase)
{
    struct DosLibrary* DOSBase = (APTR)OpenLibrary("dos.library", 37);
    if (!DOSBase) {
        return RETURN_FAIL;
    }
    LONG options[7] = {0};
    struct RDArgs* args = ReadArgs("ENABLE/S,ROM/K,POST/S,HDMI/S,EDID/K,PCI/S,PORTS/S", options, NULL);
    if (!args) {
        PrintFault(IoErr(), "NvidiaInfo");
        CloseLibrary((struct Library*)DOSBase);
        return RETURN_ERROR;
    }

    BOOL post = options[2] != 0;
    BOOL enable_decode = options[0] || post;
    CONST_STRPTR output_path = (CONST_STRPTR)options[1];
    BOOL requested_rom = output_path != NULL;
    BOOL all_ports = options[6] != 0;
    BOOL hdmi = options[3] || all_ports;
    CONST_STRPTR edid = (CONST_STRPTR)options[4];
    BOOL pci_only = options[5] != 0;

    if (pci_only && (enable_decode || requested_rom || hdmi || edid)) {
        PutStr("Use PCI alone to inspect the PCI assignments.\n");
        FreeArgs(args);
        CloseLibrary((struct Library*)DOSBase);
        return RETURN_ERROR;
    }

    if (edid && !hdmi) {
        PutStr("EDID requires HDMI or PORTS.\n");
        FreeArgs(args);
        CloseLibrary((struct Library*)DOSBase);
        return RETURN_ERROR;
    }
    BOOL saved_rom = FALSE;
    Printf((CONST_STRPTR) "%s\nNVIDIA register diagnostic.\n", (ULONG)(uintptr_t)version);
    struct Library* PCIEBase = openNvidiaPci(SysBase);
    if (!PCIEBase) {
        PutStr("Cannot open pcie.library or bcmpcie.library version 2.\n");
        FreeArgs(args);
        CloseLibrary((struct Library*)DOSBase);
        return RETURN_FAIL;
    }
    Printf((CONST_STRPTR) "Using %s %lu.%lu\n", (ULONG)PCIEBase->lib_Node.ln_Name,
        (ULONG)PCIEBase->lib_Version, (ULONG)PCIEBase->lib_Revision);

    struct TagItem filter[] = {{PRM_Vendor, 0x10de}, {PRM_Class, 3},
        {hdmi ? PRM_Device : TAG_IGNORE, 0x1401}, {TAG_DONE, 0}};
    struct pci_dev* board = NULL;
    LONG result = RETURN_OK;
    BOOL found = FALSE, retained = FALSE;
    while ((board = FindBoardA(board, filter))) {
        found = TRUE;
        ULONG device = 0, bus = 0, slot = 0, function = 0;
        struct TagItem attributes[] = {{PRM_Device, (ULONG)(uintptr_t)&device}, {PRM_BusNumber, (ULONG)(uintptr_t)&bus},
            {PRM_SlotNumber, (ULONG)(uintptr_t)&slot}, {PRM_FunctionNumber, (ULONG)(uintptr_t)&function},
            {TAG_DONE, 0}};
        if (GetBoardAttrsA(board, attributes) != 4) {
            result = RETURN_ERROR;
            continue;
        }
        Printf((CONST_STRPTR) "PCI %lu:%lu.%lu NVIDIA %04lx\n", bus, slot, function, device);
        if (pci_only) {
            printLink(PCIEBase, DOSBase, board, bus);
            ULONG low = 0, high = 0;
            struct TagItem window[] = {
                {PRM_PCIMemWindowLow, (ULONG)&low},
                {PRM_PCIMemWindowHigh, (ULONG)&high},
                {TAG_DONE, 0}
            };

            if (GetBoardAttrsA(board, window) == 2 && low != high) {
                Printf((CONST_STRPTR)"  PCI memory window base %08lx size %08lx\n", low, high - low);
            }

            // Print the original slot numbers, including high words of 64-bit
            // BARs. Never size a live BAR by writing to PCI configuration space.
            for (ULONG index = 0; index < 6; ++index) {
                ULONG address = 0, bytes = 0, flags = 0;
                struct TagItem bar[] = {{PRM_MemoryAddr0 + index, (ULONG)&address},
                    {PRM_MemorySize0 + index, (ULONG)&bytes}, {PRM_MemoryFlags0 + index, (ULONG)&flags}, {TAG_DONE, 0}};

                ULONG raw = pci_read_config_long(0x10 + index * 4, board);
                if (GetBoardAttrsA(board, bar) != 3) {
                    Printf((CONST_STRPTR)"  BAR%lu config %08lx attributes unavailable\n", index, raw);
                    result = RETURN_WARN;
                } else {
                    Printf((CONST_STRPTR)"  BAR%lu config %08lx logical %08lx size %08lx flags %lx\n",
                        index, raw, address, bytes, flags);
                }
            }

            struct NvidiaAperture framebuffer;
            if (device == 0x1401 && !getNvidiaAperture(PCIEBase, board, &framebuffer)) {
                PutStr("  GTX 960 framebuffer BAR1 unavailable. Check PCI memory allocation before loading the monitor.\n");
                if (result == RETURN_OK) {
                    result = RETURN_WARN;
                }
            }
            continue;
        }

        struct NvidiaPci* state = AllocMem(sizeof(*state), MEMF_PUBLIC | MEMF_CLEAR);
        if (!state) {
            result = RETURN_FAIL;
            break;
        }
        BOOL decode = (device == 0x0402 && enable_decode) || (device == 0x1401 && (hdmi || options[0]));
        enum NvidiaPciResult claim = claimNvidiaRegisters(PCIEBase, board, state, decode);
        if (claim == NVIDIA_PCI_OK) {
            struct NvidiaRegisters registers = nvidiaRegisterAccess(state);
            Printf((CONST_STRPTR) "  BAR0 logical %08lx size %08lx BOOT0 %08lx\n", (ULONG)(uintptr_t)state->registers,
                state->register_size, registers.read32(registers.context, 0));
            if (device == 0x0402) {
                if (enable_decode && registers.size >= 0x6013d6 &&
                    ((registers.read32(registers.context, 0) >> 20) & 0x1ff) == 0x84) {
                    struct NvidiaPostIo io = {
                        .context = state, .read_byte = readNvidiaByte, .write_byte = writeNvidiaByte};
                    uint8_t horizontal, repaint;
                    if (readG84BootCrtc(&io, &horizontal, &repaint)) {
                        Printf((CONST_STRPTR) "  G84 VGA CR00 %02lx CR1A %02lx.\n", (ULONG)horizontal, (ULONG)repaint);
                    } else {
                        PutStr("  G84 VGA index latch unavailable.\n");
                    }
                }
                if (output_path) {
                    saved_rom = saveProm(SysBase, DOSBase, &registers, enable_decode, output_path);
                    output_path = NULL;
                }

                if (post) {
                    unsigned offset = 0;
                    enum G84ColdResult cold = coldStartG84(state, SysBase, &offset);
                    if (cold == G84_COLD_READY) {
                        PutStr("  Cold initialization completed; VRAM is available.\n");
                    } else if (cold == G84_COLD_ALREADY) {
                        PutStr("  Card already has CRTC or memory configuration; skipped POST.\n");
                    } else {
                        if (cold == G84_COLD_INVALID) {
                            Printf((CONST_STRPTR) "  Firmware script rejected at %04lx.\n", (ULONG)offset);
                        } else if (cold == G84_COLD_NO_MEMORY) {
                            PutStr("  Firmware scripts completed; VRAM size unavailable.\n");
                        } else {
                            PutStr("  Cannot start the board firmware.\n");
                        }
                        result = RETURN_ERROR;
                    }
                }
                struct G84Firmware firmware;
                if (readG84Firmware(&registers, &firmware, enable_decode ? writeNvidiaRegister : NULL)) {
                    Printf((CONST_STRPTR) "  G84 VRAM %lu MiB, %lu onboard TMDS outputs.\n",
                        (ULONG)(firmware.vram >> 20), (ULONG)firmware.count);
                    for (unsigned i = 0; i < firmware.count; ++i) {
                        const struct G84Output* output = &firmware.outputs[i];
                        Printf((CONST_STRPTR) "  SOR %lu head mask %lx link %lu DDC %lu\n", (ULONG)output->sor,
                            (ULONG)output->heads, (ULONG)output->link, (ULONG)output->ddc);
                    }
                } else {
                    Printf((CONST_STRPTR) "  G84 firmware unavailable. VRAM register %08lx, ROM shadow %08lx.\n",
                        registers.read32(registers.context, 0x10020c), registers.read32(registers.context, 0x619f04));
                    result = RETURN_ERROR;
                }
            } else {
                struct NvidiaDisplay display;
                enum NvidiaDisplayResult status = readGm206Display(&registers, &display);
                if (status == NVIDIA_DISPLAY_OK) {
                    printDisplay(DOSBase, &display);
                    if (hdmi) {
                        struct Gm206PostInfo info;
                        enum Gm206PostState post_state = readGm206PostState(&registers, readNvidiaByte, writeNvidiaByte, &info);
                        const char* text = post_state == GM206_POST_COMPLETE ? "complete" :
                            post_state == GM206_POST_REQUIRED ? "required" : "unknown";
                        Printf((CONST_STRPTR) "  GM206 DEVINIT %s, scratch %08lx.\n", (ULONG)text, info.scratch);
                        if (info.crtc_read) {
                            Printf((CONST_STRPTR) "  VGA CR00 %02lx CR1A %02lx.\n", (ULONG)info.cr00, (ULONG)info.cr1a);
                        }
                        LONG status = probeHdmi(SysBase, DOSBase, registers, device, &edid, output_path, post, all_ports);
                        if (output_path && status == RETURN_OK) {
                            saved_rom = TRUE;
                        }
                        if (status > result) {
                            result = status;
                        }
                    }
                } else {
                    Printf((CONST_STRPTR) "  Display readback rejected (status %lu).\n", (ULONG)status);
                    result = RETURN_ERROR;
                }
            }
        } else {
            Printf((CONST_STRPTR) "  %s.\n", (ULONG)(uintptr_t)pciFailure(claim));
            result = RETURN_ERROR;
        }
        if (state->board && !releaseNvidiaRegisters(state)) {
            // Retain the stable owner and library reference if release fails.
            // Never leave the PCI catalog pointing into a freed allocation.
            PutStr("  Cannot release PCI ownership; retaining owner and library reference.\n");
            retained = TRUE;
            result = RETURN_FAIL;
            break;
        }
        FreeMem(state, sizeof(*state));
    }
    if (!found) {
        PutStr(hdmi ? "No GTX 960 display controller found.\n" : "No NVIDIA display controller found.\n");
        result = RETURN_WARN;
    }
    if (requested_rom && !saved_rom && result < RETURN_ERROR) {
        result = RETURN_ERROR;
    }
    FreeArgs(args);

    if (!retained) {
        CloseLibrary(PCIEBase);
    }
    CloseLibrary((struct Library*)DOSBase);
    return result;
}
