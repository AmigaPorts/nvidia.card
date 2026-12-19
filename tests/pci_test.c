/* SPDX-License-Identifier: MPL-2.0 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include <libraries/pcitags.h>
#include <proto/pcie.h>
#include "pci.h"

static struct Library library;
static struct Library bcm;
static struct Library* provider;
static struct ExecBase* const exec = (struct ExecBase*)&library;
static BOOL have_pcie, have_bcm;
static unsigned opens;

struct Library* mockOpen(struct ExecBase* base, const char* name, ULONG version)
{
    assert(base == exec && version == 2);
    if (++opens == 1) {
        assert(!strcmp(name, "pcie.library"));
        return have_pcie ? &library : NULL;
    }

    assert(opens == 2 && !strcmp(name, "bcmpcie.library"));
    return have_bcm ? &bcm : NULL;
}

static void checkProviders(void)
{
    for (unsigned providers = 0; providers < 4; ++providers) {
        have_pcie = providers & 1;
        have_bcm = providers & 2;
        opens = 0;
        struct Library* expected = have_pcie ? &library : (have_bcm ? &bcm : NULL);

        assert(openNvidiaPci(exec) == expected);
        assert(opens == (have_pcie ? 1u : 2u));
    }
}

static struct pci_dev board;
static unsigned link_cap, link_version, link_status, link_vector, link_target;

ULONG mockCapability(struct Library* base, struct pci_dev* device, UBYTE capability)
{
    assert(base == provider && device == &board && capability == 0x10);
    return link_cap;
}

ULONG mockLinkConfig(struct Library* base, ULONG offset, struct pci_dev* device)
{
    assert(base == provider && device == &board && link_cap == 0x60);
    switch (offset - link_cap) {
    case 2:
        return link_version;
    case 12:
        return 1;
    case 18:
        return link_status;
    case 44:
        assert(link_version == 2);
        return link_vector;
    case 48:
        assert(link_version == 2);
        return link_target;
    default:
        assert(0);
        return 0;
    }
}

static void checkLink(void)
{
    link_cap = 0x60;
    link_version = 2;
    link_status = 0x1012;
    link_vector = 0x0e;
    link_target = 3;
    struct NvidiaLink link = readNvidiaLink(provider, &board);
    assert(link.speed == 2 && link.width == 1 && link.maximum == 3 && link.target == 3);

    link_status = 0xd013;
    link = readNvidiaLink(provider, &board);
    assert(link.speed == 3 && link.width == 1 && link.maximum == 3 && !link.training);

    link_status = 0x0813;
    link = readNvidiaLink(provider, &board);
    assert(!link.speed && link.training);

    link_status = 0xffff;
    link = readNvidiaLink(provider, &board);
    assert(!link.speed && !link.training);

    link_status = 0x81;
    link_version = 1;
    link = readNvidiaLink(provider, &board);
    assert(link.speed == 1 && link.width == 8 && link.maximum == 1 && !link.target);

    link_cap = 0xff;
    assert(!readNvidiaLink(provider, &board).speed);
}

static struct NvidiaPci state;
static struct Node other_owner;
static struct {
    ULONG address, size, flags, vendor, devclass;
    ULONG vram, vram_size, vram_flags;
    UWORD command;
    struct Node* owner;
    unsigned claims, reads;
    BOOL fail_release;
} fixture;

ULONG mockGet(struct Library* base, struct pci_dev* device, struct TagItem* tags)
{
    assert(base == provider && device == &board);
    ULONG count = 0;
    for (; tags->ti_Tag != TAG_DONE; ++tags) {
        ULONG value = 0;
        switch (tags->ti_Tag) {
            case PRM_Vendor:
                value = fixture.vendor;
                break;
            case PRM_Class:
                value = fixture.devclass;
                break;
            case PRM_MemoryAddr0:
                value = fixture.address;
                break;
            case PRM_MemorySize0:
                value = fixture.size;
                break;
            case PRM_MemoryFlags0:
                value = fixture.flags;
                break;
            case PRM_MemoryAddr1:
                value = fixture.vram;
                break;
            case PRM_MemorySize1:
                value = fixture.vram_size;
                break;
            case PRM_MemoryFlags1:
                value = fixture.vram_flags;
                break;
            case PRM_BoardOwner:
                value = (ULONG)(uintptr_t)fixture.owner;
                break;
            default:
                assert(!"unexpected attribute");
        }
        *(ULONG*)(uintptr_t)tags->ti_Data = value;
        ++count;
    }
    return count;
}

BOOL mockSet(struct Library* base, struct pci_dev* device, struct TagItem* tags)
{
    assert(base == provider && device == &board && tags[0].ti_Tag == PRM_BoardOwner);
    assert(tags[1].ti_Tag == TAG_DONE);
    struct Node* owner = (APTR)(uintptr_t)tags[0].ti_Data;
    if (owner) {
        ++fixture.claims;
        if (fixture.owner) {
            return FALSE;
        }
    } else if (fixture.fail_release) {
        return FALSE;
    }
    fixture.owner = owner;
    return TRUE;
}

UWORD mockConfig(struct Library* base, UBYTE offset, struct pci_dev* device)
{
    assert(base == provider && device == &board && offset == 4);
    return fixture.command;
}

void mockWriteConfig(struct Library* base, UBYTE offset, UWORD value, struct pci_dev* device)
{
    assert(base == provider && offset == 4 && device == &board && fixture.owner == &state.owner);
    fixture.command = value;
}

ULONG mockRead(struct Library* base, APTR address)
{
    assert(base == provider && (uintptr_t)address == fixture.address);
    assert(fixture.owner == &state.owner);
    ++fixture.reads;
    return 0x126000a1;
}

void mockMmioWrite(struct Library* base, APTR address, ULONG value)
{
    assert(base == provider && (uintptr_t)address == fixture.address + 0x088050);
    assert(fixture.owner == &state.owner && value == 0x50);
}

UBYTE mockByteRead(struct Library* base, APTR address)
{
    assert(base == provider && fixture.owner == &state.owner);
    assert((uintptr_t)address == fixture.address + 0x6013d5);
    return 0x87;
}

void mockByteWrite(struct Library* base, APTR address, UBYTE value)
{
    assert(base == provider && fixture.owner == &state.owner);
    assert((uintptr_t)address == fixture.address + 0x6013d4 && value == 0x1a);
}

static void reset(void)
{
    memset(&fixture, 0, sizeof(fixture));
    memset(&state, 0, sizeof(state));
    fixture.address = 0x10000000;
    fixture.size = 0x1000000;
    fixture.vendor = 0x10de;
    fixture.devclass = 3;
    fixture.command = 2;
}

static void checkAperture(void)
{
    reset();
    struct NvidiaAperture aperture = {0};

    // BAR0 is readable on the Pi even when the framebuffer was not assigned.
    fixture.address = 0xfa000000;
    assert(!getNvidiaAperture(provider, &board, &aperture));
    fixture.vram_size = 0x10000000;
    fixture.vram_flags = 12;
    assert(!getNvidiaAperture(provider, &board, &aperture));
    fixture.vram = 0xfc000000;
    assert(!getNvidiaAperture(provider, &board, &aperture));
    fixture.vram = 0x90000000;
    fixture.vram_flags = 1;
    assert(!getNvidiaAperture(provider, &board, &aperture));
    assert(!aperture.address && !aperture.size);

    fixture.vram_flags = 12;
    assert(getNvidiaAperture(provider, &board, &aperture));
    assert(aperture.address == fixture.vram && aperture.size == fixture.vram_size);
    assert(!fixture.claims && !fixture.reads);
}

static void checkRegisters(void)
{
    reset();
    assert(claimNvidiaRegisters(NULL, &board, &state, FALSE) == NVIDIA_PCI_INVALID);
    fixture.owner = &other_owner;
    assert(claimNvidiaRegisters(provider, &board, &state, FALSE) == NVIDIA_PCI_BUSY);
    assert(!state.board && fixture.owner == &other_owner);
    reset();
    fixture.command = 0;
    assert(claimNvidiaRegisters(provider, &board, &state, FALSE) == NVIDIA_PCI_DISABLED);
    assert(!fixture.claims);
    reset();
    fixture.command = 0x104;
    assert(claimNvidiaRegisters(provider, &board, &state, TRUE) == NVIDIA_PCI_OK);
    assert(fixture.command == 0x106);
    assert(releaseNvidiaRegisters(&state) && fixture.command == 0x104);
    reset();
    fixture.address = 0xff800000;
    assert(claimNvidiaRegisters(provider, &board, &state, FALSE) == NVIDIA_PCI_UNMAPPED);
    assert(!fixture.claims);
    reset();
    fixture.flags = 1;
    assert(claimNvidiaRegisters(provider, &board, &state, FALSE) == NVIDIA_PCI_UNMAPPED);
    reset();
    fixture.vendor = 0x1234;
    assert(claimNvidiaRegisters(provider, &board, &state, FALSE) == NVIDIA_PCI_INVALID);
    assert(!fixture.claims);

    reset();
    fixture.address = 0;
    assert(claimNvidiaRegisters(provider, &board, &state, FALSE) == NVIDIA_PCI_UNMAPPED);
    assert(!fixture.claims);
    reset();
    fixture.size = 0;
    assert(claimNvidiaRegisters(provider, &board, &state, FALSE) == NVIDIA_PCI_UNMAPPED);
    assert(!fixture.claims);

    reset();
    fixture.address = 0xfa000000;
    assert(claimNvidiaRegisters(provider, &board, &state, FALSE) == NVIDIA_PCI_OK);
    assert(claimNvidiaRegisters(provider, &board, &state, FALSE) == NVIDIA_PCI_INVALID);
    struct NvidiaRegisters registers = nvidiaRegisterAccess(&state);
    writeNvidiaByte(&state, 0x6013d4, 0x1a);
    assert(readNvidiaByte(&state, 0x6013d5) == 0x87);
    assert(readNvidiaByte(&state, fixture.size) == UINT8_MAX);
    writeNvidiaByte(&state, fixture.size, 0x88);
    writeNvidiaRegister(&state, 0x088050, 0x50);
    writeNvidiaRegister(&state, UINT32_MAX - 3, 0);
    assert(registers.read32(registers.context, 0) == 0x126000a1);
    assert(registers.read32(registers.context, 1) == UINT32_MAX);
    assert(registers.read32(registers.context, fixture.size) == UINT32_MAX);
    assert(registers.read32(registers.context, UINT32_MAX - 3) == UINT32_MAX);
    assert(fixture.reads == 1);
    fixture.owner = &other_owner;
    assert(!releaseNvidiaRegisters(&state));
    assert(state.registers && fixture.owner == &other_owner);
    fixture.owner = &state.owner;
    fixture.fail_release = TRUE;
    assert(!releaseNvidiaRegisters(&state));
    assert(state.board && !state.registers);
    fixture.fail_release = FALSE;
    assert(releaseNvidiaRegisters(&state));
    assert(!fixture.owner && !state.board && !state.library);
    assert(registers.read32(registers.context, 0) == UINT32_MAX);
}

int main(void)
{
    checkProviders();
    provider = &library;
    checkLink();
    checkRegisters();
    provider = &bcm;
    checkLink();
    checkRegisters();
    checkAperture();
    puts("NVIDIA PCI: public API ownership, mapped BARs, rollback and MMIO bounds passed");
    return 0;
}
