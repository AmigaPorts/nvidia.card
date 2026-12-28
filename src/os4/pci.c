/* SPDX-License-Identifier: MPL-2.0 */
#include "os4/pci.h"

#include <interfaces/exec.h>
#include <libraries/pcitags.h>

static bool mapBar(struct NvidiaBus* bus, unsigned index)
{
    ULONG address = 0, size = 0;
    if (bus->device) {
        struct PCIResourceRange* range = bus->device->GetResourceRange(index);
        if (!range) {
            return false;
        }

        if ((range->Flags & (PCI_RANGE_IO | PCI_RANGE_MEMORY)) == PCI_RANGE_MEMORY) {
            address = range->BaseAddress;
            size = range->Size;
        }
        bus->device->FreeResourceRange(range);
    } else {
        ULONG flags = 0;
        struct TagItem attributes[] = {
            {PRM_MemoryAddr0 + index, (ULONG)&address},
            {PRM_MemorySize0 + index, (ULONG)&size},
            {PRM_MemoryFlags0 + index, (ULONG)&flags},
            {TAG_DONE, 0}
        };

        if (bus->pcie->GetBoardAttrsA(bus->board, attributes) != 3 || (flags & 1)) {
            return false;
        }
    }

    return setNvidiaBar(bus->bars, index, address, size);
}

static UWORD command(struct NvidiaBus* bus)
{
    if (bus->device) {
        return bus->device->ReadConfigWord(PCI_COMMAND);
    }
    return bus->pcie->pci_read_config_word(PCI_COMMAND, bus->board);
}

static void setCommand(struct NvidiaBus* bus, UWORD value)
{
    if (bus->device) {
        bus->device->WriteConfigWord(PCI_COMMAND, value);
    } else {
        bus->pcie->pci_write_config_word(PCI_COMMAND, value, bus->board);
    }
}

bool releaseNvidiaBus(struct NvidiaBus* bus)
{
    if (bus->pcie && bus->claimed) {
        struct Node* owner = NULL;
        struct TagItem get[] = {{PRM_BoardOwner, (ULONG)&owner}, {TAG_DONE, 0}};
        if (bus->pcie->GetBoardAttrsA(bus->board, get) != 1 || owner != &bus->owner) {
            return false;
        }
    }

    if (bus->enabled) {
        UWORD current = command(bus);
        if (current == 0xffff) {
            return false;
        }
        setCommand(bus, current & ~PCI_COMMAND_MEMORY);
        if (command(bus) & PCI_COMMAND_MEMORY) {
            return false;
        }
        bus->enabled = false;
    }

    if (bus->device) {
        if (bus->claimed) {
            bus->device->Unlock();
        }
        bus->pci->FreeDevice(bus->device);
    }
    if (bus->pcie) {
        if (bus->claimed) {
            struct TagItem release[] = {{PRM_BoardOwner, 0}, {TAG_DONE, 0}};
            if (!bus->pcie->SetBoardAttrsA(bus->board, release)) {
                return false;
            }
        }
        bus->exec->DropInterface((struct Interface*)bus->pcie);
    }
    if (bus->pci) {
        bus->exec->DropInterface((struct Interface*)bus->pci);
    }
    if (bus->library) {
        bus->exec->CloseLibrary(bus->library);
    }

    *bus = (struct NvidiaBus){0};
    return true;
}

static bool claim(struct NvidiaBus* bus, struct ExecIFace* exec)
{
    bus->exec = exec;
    bus->library = exec->OpenLibrary("expansion.library", 50);
    if (!bus->library) {
        return false;
    }

    bus->pci = (APTR)exec->GetInterface(bus->library, "pci", 1, NULL);
    if (bus->pci) {
        const struct TagItem filter[] = {{FDT_VendorID, 0x10de}, {FDT_DeviceID, 0x1401}, {TAG_DONE, 0}};
        bus->device = bus->pci->FindDevice(filter);
        if (bus->device) {
            return bus->device->Lock(PCI_LOCK_EXCLUSIVE);
        }

        exec->DropInterface((struct Interface*)bus->pci);
        bus->pci = NULL;
    }

    // Only try the PC catalog if Classic did not enumerate this device.
    exec->CloseLibrary(bus->library);
    bus->library = exec->OpenLibrary("pcie.library", 2);
    if (!bus->library) {
        bus->library = exec->OpenLibrary("bcmpcie.library", 2);
    }
    if (!bus->library) {
        return false;
    }

    bus->pcie = (APTR)exec->GetInterface(bus->library, "main", 1, NULL);
    if (!bus->pcie) {
        return false;
    }
    struct TagItem tags[] = {{PRM_Vendor, 0x10de}, {PRM_Device, 0x1401}, {PRM_Class, 3}, {TAG_DONE, 0}};
    bus->board = bus->pcie->FindBoardA(NULL, tags);
    bus->owner.ln_Name = (STRPTR)"nvidia.card";
    struct TagItem ownership[] = {{PRM_BoardOwner, (ULONG)&bus->owner}, {TAG_DONE, 0}};
    return bus->board && bus->pcie->SetBoardAttrsA(bus->board, ownership);
}

bool acquireNvidiaBus(struct NvidiaBus* bus, struct ExecIFace* exec)
{
    if (bus->library) {
        return false;
    }

    bus->claimed = claim(bus, exec);
    if (!bus->claimed || !mapBar(bus, 0) || !mapBar(bus, 1)) {
        releaseNvidiaBus(bus);
        return false;
    }

    UWORD current = command(bus);
    if (current != 0xffff && !(current & PCI_COMMAND_MEMORY)) {
        bus->enabled = true;
        setCommand(bus, current | PCI_COMMAND_MEMORY);
        current = command(bus);
    }

    if (current == 0xffff || !(current & PCI_COMMAND_MEMORY) ||
        ((readNvidiaMmio(bus, 0) >> 20) & 0x1ff) != 0x126) {
        releaseNvidiaBus(bus);
        return false;
    }

    return true;
}

static uint32_t readWord(struct NvidiaBus* bus, unsigned bar, uint32_t offset)
{
    const struct NvidiaBar* mapping = &bus->bars[bar];
    if ((offset & 3) || offset > mapping->size || mapping->size - offset < 4) {
        return UINT32_MAX;
    }

    UBYTE* address = mapping->address + offset;
    if (bus->pcie) {
        return bus->pcie->pci_inl(address);
    }

    __sync_synchronize();
    uint32_t value = *(volatile uint32_t*)address;
    __sync_synchronize();
    return __builtin_bswap32(value);
}

static void writeWord(struct NvidiaBus* bus, unsigned bar, uint32_t offset, uint32_t value)
{
    const struct NvidiaBar* mapping = &bus->bars[bar];
    if ((offset & 3) || offset > mapping->size || mapping->size - offset < 4) {
        return;
    }

    UBYTE* address = mapping->address + offset;
    if (bus->pcie) {
        bus->pcie->pci_outl(value, address);
    } else {
        __sync_synchronize();
        *(volatile uint32_t*)address = __builtin_bswap32(value);
        __sync_synchronize();
    }
}

uint32_t readNvidiaMmio(void* context, uint32_t offset)
{
    return readWord(context, 0, offset);
}

void writeNvidiaMmio(void* context, uint32_t offset, uint32_t value)
{
    writeWord(context, 0, offset, value);
}

uint32_t readNvidiaVram(void* context, uint32_t offset)
{
    return readWord(context, 1, offset);
}

void writeNvidiaVram(void* context, uint32_t offset, uint32_t value)
{
    writeWord(context, 1, offset, value);
}

uint8_t readNvidiaMmioByte(void* context, uint32_t offset)
{
    struct NvidiaBus* bus = context;
    if (offset >= bus->bars[0].size) {
        return UINT8_MAX;
    }

    UBYTE* address = bus->bars[0].address + offset;
    if (bus->pcie) {
        return bus->pcie->pci_inb(address);
    }

    __sync_synchronize();
    UBYTE value = *(volatile UBYTE*)address;
    __sync_synchronize();
    return value;
}

void writeNvidiaMmioByte(void* context, uint32_t offset, uint8_t value)
{
    struct NvidiaBus* bus = context;
    if (offset >= bus->bars[0].size) {
        return;
    }

    UBYTE* address = bus->bars[0].address + offset;
    if (bus->pcie) {
        bus->pcie->pci_outb(value, address);
    } else {
        __sync_synchronize();
        *(volatile UBYTE*)address = value;
        __sync_synchronize();
    }
}
