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

#include "pci.h"
#include "g84.h"

static LONG probe(struct ExecBase* SysBase);

LONG __attribute__((used, no_reorder)) _start(void)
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
            return "BAR0 is not accessible through pcie.library";
        default:
            return "invalid PCI attributes";
    }
}

static LONG probe(struct ExecBase* SysBase)
{
    struct DosLibrary* DOSBase = (APTR)OpenLibrary("dos.library", 37);
    if (!DOSBase) {
        return RETURN_FAIL;
    }
    const char* args = (const char*)GetArgStr();
    while (args && *args == ' ') {
        ++args;
    }
    const char* option = "ENABLE";
    while (args && *option && *args == *option) {
        ++args;
        ++option;
    }
    BOOL enable_decode = !*option && (*args == 0 || *args == '\n' || *args == ' ');
    Printf((CONST_STRPTR) "%s\nNVIDIA register diagnostic.\n", (ULONG)(uintptr_t)version);
    struct Library* PCIEBase = OpenLibrary("pcie.library", 2);
    if (!PCIEBase) {
        PutStr("Cannot open pcie.library version 2.\n");
        CloseLibrary((struct Library*)DOSBase);
        return RETURN_FAIL;
    }
    struct TagItem filter[] = {{PRM_Vendor, 0x10de}, {PRM_Class, 3}, {TAG_DONE, 0}};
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
        struct NvidiaPci* state = AllocMem(sizeof(*state), MEMF_PUBLIC | MEMF_CLEAR);
        if (!state) {
            result = RETURN_FAIL;
            break;
        }
        enum NvidiaPciResult claim = claimNvidiaRegisters(PCIEBase, board, state, enable_decode && device == 0x0402);
        if (claim == NVIDIA_PCI_OK) {
            struct NvidiaRegisters registers = nvidiaRegisterAccess(state);
            Printf((CONST_STRPTR) "  BAR0 logical %08lx size %08lx BOOT0 %08lx\n", (ULONG)(uintptr_t)state->registers,
                state->register_size, registers.read32(registers.context, 0));
            if (device == 0x0402) {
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
        PutStr("No NVIDIA display controller found.\n");
        result = RETURN_WARN;
    }
    if (!retained) {
        CloseLibrary(PCIEBase);
    }
    CloseLibrary((struct Library*)DOSBase);
    return result;
}
