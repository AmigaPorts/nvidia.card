/* SPDX-License-Identifier: MPL-2.0 */
#include "os4/pci.h"

#include <dos/dos.h>
#include <expansion/pci.h>
#include <libraries/pcitags.h>
#include <proto/exec.h>
#include <stdio.h>
#include <strings.h>

static int inspectDevice(struct PCIDevice* device)
{
    if (!device->Lock(PCI_LOCK_SHARED)) {
        puts("GTX 960 already locked.");
        return RETURN_WARN;
    }

    UBYTE bus, slot, function;
    device->GetAddress(&bus, &slot, &function);
    printf("PCI %u:%u.%u NVIDIA 1401, command %04x\n", bus, slot, function, device->ReadConfigWord(PCI_COMMAND));

    struct NvidiaBar bars[2] = {0};
    int result = RETURN_OK;
    for (unsigned index = 0; index < PCI_NUM_RESOURCE_RANGES; ++index) {
        struct PCIResourceRange* range = device->GetResourceRange(index);
        if (!range) {
            if (index < 2) {
                printf("BAR%u unavailable\n", index);
                result = RETURN_WARN;
            }
            continue;
        }

        // OS4 supplies the CPU mapping independently of the PCI bus address.
        if (range->Size) {
            printf("BAR%u CPU %08lx physical %08lx size %08lx flags %lx\n", index,
                (unsigned long)range->BaseAddress, (unsigned long)range->Physical,
                (unsigned long)range->Size, (unsigned long)range->Flags);
        }
        if (index < 2 && ((range->Flags & (PCI_RANGE_IO | PCI_RANGE_MEMORY)) != PCI_RANGE_MEMORY ||
                !setNvidiaBar(bars, index, range->BaseAddress, range->Size))) {
            printf("BAR%u has no usable memory mapping\n", index);
            result = RETURN_WARN;
        }

        device->FreeResourceRange(range);
    }

    device->Unlock();
    return result;
}

static int inspectBus(struct PCIIFace* pci, BOOL* found)
{
    int result = RETURN_OK;
    for (ULONG index = 0;; ++index) {
        const struct TagItem filter[] = {
            {FDT_VendorID, 0x10de},
            {FDT_DeviceID, 0x1401},
            {FDT_Index, index},
            {TAG_DONE, 0}
        };
        struct PCIDevice* device = pci->FindDevice(filter);
        if (!device) {
            if (index == 0) {
                puts("No GTX 960 visible through expansion.library.");
                return RETURN_WARN;
            }
            return result;
        }

        *found = TRUE;
        int status = inspectDevice(device);
        pci->FreeDevice(device);
        if (status > result) {
            result = status;
        }
    }
}

// Classic's PCI interface may only expose devices behind its supported
// Zorro bridges. Read the PC catalog without claiming the card or sizing BARs.
static int inspectPcie(struct PCIEIFace* pci)
{
    struct TagItem filter[] = {{PRM_Vendor, 0x10de}, {PRM_Device, 0x1401}, {PRM_Class, 3}, {TAG_DONE, 0}};
    struct pci_dev* device = NULL;
    int result = RETURN_OK;
    BOOL found = FALSE;

    while ((device = pci->FindBoardA(device, filter))) {
        found = TRUE;
        ULONG bus = 0, slot = 0, function = 0;
        struct TagItem location[] = {
            {PRM_BusNumber, (ULONG)&bus},
            {PRM_SlotNumber, (ULONG)&slot},
            {PRM_FunctionNumber, (ULONG)&function},
            {TAG_DONE, 0}
        };

        if (pci->GetBoardAttrsA(device, location) != 3) {
            puts("GTX 960 location unavailable.");
            result = RETURN_WARN;
            continue;
        }

        printf("PCI %lu:%lu.%lu NVIDIA 1401\n", (unsigned long)bus, (unsigned long)slot, (unsigned long)function);
        struct NvidiaBar bars[2] = {0};
        for (unsigned index = 0; index < PCI_NUM_RESOURCE_RANGES; ++index) {
            ULONG address = 0, size = 0, flags = 0;
            struct TagItem attributes[] = {
                {PRM_MemoryAddr0 + index, (ULONG)&address},
                {PRM_MemorySize0 + index, (ULONG)&size},
                {PRM_MemoryFlags0 + index, (ULONG)&flags},
                {TAG_DONE, 0}
            };

            if (pci->GetBoardAttrsA(device, attributes) != 3) {
                printf("BAR%u attributes unavailable\n", index);
                result = RETURN_WARN;
                continue;
            }

            if (size) {
                printf("BAR%u CPU %08lx size %08lx flags %lx\n", index,
                    (unsigned long)address, (unsigned long)size, (unsigned long)flags);
            }
            if (index < 2 && ((flags & 1) || !setNvidiaBar(bars, index, address, size))) {
                printf("BAR%u has no usable memory mapping\n", index);
                result = RETURN_WARN;
            }
        }
    }

    if (!found) {
        puts("No GTX 960 in the PCI catalog.");
        return RETURN_WARN;
    }
    return result;
}

static int inspectProviders(void)
{
    struct Library* base = IExec->OpenLibrary("expansion.library", 50);
    if (!base) {
        puts("Cannot open expansion.library.");
        return RETURN_FAIL;
    }

    BOOL found = FALSE;
    int result = RETURN_WARN;
    struct PCIIFace* pci = (struct PCIIFace*)IExec->GetInterface(base, "pci", 1, NULL);
    if (pci) {
        puts("Using expansion.library PCI interface.");
        result = inspectBus(pci, &found);
        IExec->DropInterface((struct Interface*)pci);
    } else {
        puts("The expansion.library PCI interface is unavailable.");
    }

    IExec->CloseLibrary(base);
    if (found) {
        return result;
    }

    base = IExec->OpenLibrary("pcie.library", 2);
    if (!base) {
        base = IExec->OpenLibrary("bcmpcie.library", 2);
    }
    if (!base) {
        puts("No additional PCI provider installed.");
        return RETURN_WARN;
    }

    struct PCIEIFace* pcie = (struct PCIEIFace*)IExec->GetInterface(base, "main", 1, NULL);
    if (pcie) {
        printf("Using %s.\n", base->lib_Node.ln_Name);
        result = inspectPcie(pcie);
        IExec->DropInterface((struct Interface*)pcie);
    } else {
        puts("Provider has no native PCIe interface.");
        result = RETURN_ERROR;
    }

    IExec->CloseLibrary(base);
    return result;
}

int main(int argc, char** argv)
{
    puts(VERSION_STRING);
    if (argc > 2 || (argc == 2 && strcasecmp(argv[1], "PCI"))) {
        puts("Usage: NvidiaInfo [PCI]");
        return RETURN_ERROR;
    }

    return inspectProviders();
}
