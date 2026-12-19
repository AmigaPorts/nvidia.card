/* SPDX-License-Identifier: MPL-2.0 */
#include "pci.h"

#include <stdint.h>
#include <libraries/pcitags.h>
#define __NOLIBBASE__
#include <proto/exec.h>
#include <proto/pcie.h>

struct Library* openNvidiaPci(struct ExecBase* SysBase)
{
    struct Library* library = OpenLibrary("pcie.library", 2);

    if (!library) {
        library = OpenLibrary("bcmpcie.library", 2);
    }

    return library;
}

struct NvidiaLink readNvidiaLink(struct Library* PCIEBase, struct pci_dev* device)
{
    struct NvidiaLink link = {0};
    ULONG cap = FindCapability(device, 0x10);
    if (cap < 0x40 || cap > 0xec || (cap & 3)) {
        return link;
    }

    ULONG status = ReadExtConfigWord(cap + 18, device);
    ULONG speed = status & 15;
    ULONG width = (status >> 4) & 63;
    if (status == 0xffff) {
        return link;
    }
    if (status & 0x800) {
        link.training = TRUE;
    } else if (speed && speed <= 7 && width && width <= 32) {
        link.speed = speed;
        link.width = width;
    }

    ULONG maximum = ReadExtConfigLong(cap + 12, device) & 15;
    ULONG flags = ReadExtConfigWord(cap + 2, device);
    if (cap <= 0xcc && flags != 0xffff && (flags & 15) >= 2) {
        // The supported speeds vector supersedes the legacy maximum.
        uint32_t vector = ReadExtConfigLong(cap + 44, device);
        if (vector != UINT32_MAX && (vector & 0xfe)) {
            maximum = 31 - __builtin_clz(vector & 0xfe);
        }

        ULONG target = ReadExtConfigWord(cap + 48, device) & 15;
        if (target <= 7) {
            link.target = target;
        }
    }
    if (maximum >= link.speed && maximum <= 7) {
        link.maximum = maximum;
    }
    return link;
}

BOOL getNvidiaAperture(struct Library* PCIEBase, struct pci_dev* board, struct NvidiaAperture* aperture)
{
    ULONG address = 0, size = 0, flags = 0;
    struct TagItem tags[] = {
        {PRM_MemoryAddr1, (ULONG)(uintptr_t)&address},
        {PRM_MemorySize1, (ULONG)(uintptr_t)&size},
        {PRM_MemoryFlags1, (ULONG)(uintptr_t)&flags},
        {TAG_DONE, 0}
    };

    if (!PCIEBase || !board || !aperture || GetBoardAttrsA(board, tags) != 3 ||
        !address || !size || (address & 3) || (flags & 1) || size - 1 > UINT32_MAX - address) {
        return FALSE;
    }

    *aperture = (struct NvidiaAperture){address, size};
    return TRUE;
}

enum NvidiaPciResult claimNvidiaRegisters(
    struct Library* PCIEBase, struct pci_dev* board, struct NvidiaPci* state, BOOL enable_decode)
{
    if (!PCIEBase || !board || !state || state->board || state->library || state->registers) {
        return NVIDIA_PCI_INVALID;
    }
    ULONG vendor = 0, devclass = 0, address = 0, size = 0, flags = 0;
    struct TagItem attributes[] = {{PRM_Vendor, (ULONG)(uintptr_t)&vendor}, {PRM_Class, (ULONG)(uintptr_t)&devclass},
        {PRM_MemoryAddr0, (ULONG)(uintptr_t)&address}, {PRM_MemorySize0, (ULONG)(uintptr_t)&size},
        {PRM_MemoryFlags0, (ULONG)(uintptr_t)&flags}, {TAG_DONE, 0}};
    if (GetBoardAttrsA(board, attributes) != 5 || vendor != 0x10de || devclass != 3) {
        return NVIDIA_PCI_INVALID;
    }
    if (!address || (address & 3) || !size || (flags & 1) || size - 1 > UINT32_MAX - address) {
        return NVIDIA_PCI_UNMAPPED;
    }
    UWORD command = pci_read_config_word(4, board);
    if (command == 0xffff || (!(command & 2) && !enable_decode)) {
        return NVIDIA_PCI_DISABLED;
    }
    state->owner.ln_Name = (APTR) "nvidia.card";
    struct TagItem ownership[] = {{PRM_BoardOwner, (ULONG)(uintptr_t)&state->owner}, {TAG_DONE, 0}};
    if (!SetBoardAttrsA(board, ownership)) {
        return NVIDIA_PCI_BUSY;
    }
    state->library = PCIEBase;
    state->board = board;

    // PRM_MemoryAddr0 returns the CPU mapping. A PCI bus address may be
    // wider than a 68k pointer even when the entire BAR is accessible.
    state->registers = (APTR)(uintptr_t)address;

    if (!(command & 2)) {
        state->enabled_decode = TRUE;
        pci_write_config_word(4, command | 2, board);
        UWORD actual = pci_read_config_word(4, board);
        if (actual == 0xffff || !(actual & 2)) {
            releaseNvidiaRegisters(state);
            return NVIDIA_PCI_DISABLED;
        }
    }
    state->register_size = size;
    return NVIDIA_PCI_OK;
}

BOOL releaseNvidiaRegisters(struct NvidiaPci* state)
{
    if (!state || !state->library || !state->board) {
        return FALSE;
    }
    struct Library* PCIEBase = state->library;
    ULONG owner = 0;
    struct TagItem ownership[] = {{PRM_BoardOwner, (ULONG)(uintptr_t)&owner}, {TAG_DONE, 0}};
    if (GetBoardAttrsA(state->board, ownership) != 1 || owner != (ULONG)(uintptr_t)&state->owner) {
        return FALSE;
    }
    if (state->enabled_decode) {
        UWORD command = pci_read_config_word(4, state->board);
        if (command == 0xffff) {
            return FALSE;
        }
        pci_write_config_word(4, command & ~2, state->board);
        if (pci_read_config_word(4, state->board) & 2) {
            return FALSE;
        }
        state->enabled_decode = FALSE;
    }

    state->registers = NULL;
    ownership[0].ti_Data = 0;
    if (!SetBoardAttrsA(state->board, ownership)) {
        return FALSE;
    }
    *state = (struct NvidiaPci){0};
    return TRUE;
}

static uint32_t readRegister(void* context, uint32_t offset)
{
    struct NvidiaPci* state = context;
    if (!state || !state->library || !state->registers || (offset & 3) || offset > state->register_size ||
        state->register_size - offset < 4) {
        return UINT32_MAX;
    }
    struct Library* PCIEBase = state->library;
    return pci_inl((UBYTE*)state->registers + offset);
}

struct NvidiaRegisters nvidiaRegisterAccess(struct NvidiaPci* state)
{
    return (struct NvidiaRegisters){state, state ? state->register_size : 0, readRegister};
}

void writeNvidiaRegister(void* context, uint32_t offset, uint32_t value)
{
    struct NvidiaPci* state = context;
    if (!state || !state->library || !state->registers || (offset & 3) || offset > state->register_size ||
        state->register_size - offset < 4) {
        return;
    }

    struct Library* PCIEBase = state->library;
    pci_outl(value, (UBYTE*)state->registers + offset);
}

uint8_t readNvidiaByte(void* context, uint32_t offset)
{
    struct NvidiaPci* state = context;
    if (!state || !state->library || !state->registers || offset >= state->register_size) {
        return UINT8_MAX;
    }
    struct Library* PCIEBase = state->library;
    return pci_inb((UBYTE*)state->registers + offset);
}

void writeNvidiaByte(void* context, uint32_t offset, uint8_t value)
{
    struct NvidiaPci* state = context;
    if (!state || !state->library || !state->registers || offset >= state->register_size) {
        return;
    }
    struct Library* PCIEBase = state->library;
    pci_outb(value, (UBYTE*)state->registers + offset);
}
