/* SPDX-License-Identifier: MPL-2.0 */
// Exercise the PPC driver against both PCI interfaces without touching hardware.
#include "os4/pci.h"

#include <interfaces/exec.h>
#include <libraries/pcitags.h>
#include <stdio.h>
#include <string.h>

enum Scenario {
    NATIVE,
    NATIVE_BUSY,
    NO_VRAM,
    IO_RESOURCE,
    WRONG_GPU,
    OVERLAPPING_RANGES,
    WRAPPING_RANGE,
    NO_NATIVE_DEVICE,
    NO_NATIVE_INTERFACE,
    BCM_ALIAS,
    PCIE_BUSY,
    OWNER_CHANGED,
    CONFIG_FAILED,
    NO_PCIE_INTERFACE,
    NO_PCIE_DEVICE,
    INVALID_BAR,
    OVERLAPPING_BARS,
    WRAPPING_BAR,
    SCENARIOS
};

static struct Library expansion, library;
static struct PCIIFace pci;
static struct PCIDevice gpu;
static struct PCIEIFace pcie;
static struct PCIResourceRange ranges[2];
static ULONG memory[2][8];
static UWORD command;
static ULONG owner;
static unsigned checks, failures, fallback, libraries, interfaces, devices, resources;
static BOOL locked;
static enum Scenario scenario;

static void check(bool passed, int line)
{
    ++checks;
    if (!passed) {
        printf("Failed at line %d in scenario %d\n", line, scenario);
        ++failures;
    }
}

#define CHECK(expression) check(!!(expression), __LINE__)

static struct Library* openLibrary(struct ExecIFace* self, CONST_STRPTR name, ULONG version)
{
    (void)self;
    if (!strcmp((const char*)name, "expansion.library")) {
        CHECK(version == 50);
        ++libraries;
        return &expansion;
    }

    CHECK(!devices && !interfaces && !libraries);
    CHECK(version == 2);
    CHECK(!strcmp((const char*)name, fallback ? "bcmpcie.library" : "pcie.library"));
    if (++fallback == 1 && scenario == BCM_ALIAS) {
        return NULL;
    }

    ++libraries;
    return &library;
}

static APTR closeLibrary(struct ExecIFace* self, struct Library* lib)
{
    (void)self;
    CHECK((lib == &library || lib == &expansion) && libraries && !interfaces);
    --libraries;
    return NULL;
}

static struct Interface* getInterface(struct ExecIFace* self, struct Library* lib, CONST_STRPTR name, ULONG version,
    const struct TagItem* tags)
{
    (void)self;
    CHECK(version == 1 && !tags && libraries);
    CHECK(!strcmp((const char*)name, lib == &expansion ? "pci" : "main"));
    if ((lib == &expansion && scenario == NO_NATIVE_INTERFACE) ||
        (lib == &library && scenario == NO_PCIE_INTERFACE)) {
        return NULL;
    }

    ++interfaces;
    return lib == &expansion ? (APTR)&pci : (APTR)&pcie;
}

static void dropInterface(struct ExecIFace* self, struct Interface* iface)
{
    (void)self;
    CHECK((iface == (APTR)&pci || iface == (APTR)&pcie) && interfaces && !devices && !owner);
    --interfaces;
}

static struct PCIDevice* findDevice(struct PCIIFace* self, const struct TagItem* tags)
{
    CHECK(self == &pci && tags[0].ti_Tag == FDT_VendorID && tags[0].ti_Data == 0x10de);
    CHECK(tags[1].ti_Tag == FDT_DeviceID && tags[1].ti_Data == 0x1401);
    if (scenario >= NO_NATIVE_DEVICE) {
        return NULL;
    }

    ++devices;
    return &gpu;
}

static void freeDevice(struct PCIIFace* self, struct PCIDevice* device)
{
    CHECK(self == &pci && device == &gpu && devices && !locked && !resources);
    --devices;
}

static BOOL lockDevice(struct PCIDevice* self, UBYTE mode)
{
    CHECK(self == &gpu && mode == PCI_LOCK_EXCLUSIVE);
    locked = scenario != NATIVE_BUSY;
    return locked;
}

static void unlockDevice(struct PCIDevice* self)
{
    CHECK(self == &gpu && locked);
    locked = FALSE;
}

static UWORD readConfig(struct PCIDevice* self, ULONG reg)
{
    CHECK(self == &gpu && locked && reg == PCI_COMMAND);
    return command;
}

static void writeConfig(struct PCIDevice* self, ULONG reg, UWORD value)
{
    CHECK(self == &gpu && locked && reg == PCI_COMMAND);
    command = value;
}

static struct PCIResourceRange* getRange(struct PCIDevice* self, UBYTE index)
{
    CHECK(self == &gpu && locked && index < 2);
    if (index >= 2 || (scenario == NO_VRAM && index == 1)) {
        return NULL;
    }

    ++resources;
    return &ranges[index];
}

static void freeRange(struct PCIDevice* self, struct PCIResourceRange* range)
{
    CHECK(self == &gpu && resources && (range == &ranges[0] || range == &ranges[1]));
    --resources;
}

static struct pci_dev* findBoard(struct PCIEIFace* self, struct pci_dev* previous, struct TagItem* tags)
{
    CHECK(self == &pcie && !previous && tags[0].ti_Data == 0x10de && tags[1].ti_Data == 0x1401);
    return scenario == NO_PCIE_DEVICE ? NULL : (APTR)&gpu;
}

static ULONG getAttrs(struct PCIEIFace* self, struct pci_dev* board, struct TagItem* tags)
{
    CHECK(self == &pcie && board == (APTR)&gpu);
    if (tags[0].ti_Tag == PRM_BoardOwner) {
        *(ULONG*)tags[0].ti_Data = owner;
        return 1;
    }

    unsigned bar = tags[0].ti_Tag - PRM_MemoryAddr0;
    CHECK(owner && bar < 2);
    if (bar >= 2) {
        return 0;
    }

    ULONG address = (ULONG)memory[bar];
    if (bar == 1 && scenario == OVERLAPPING_BARS) {
        address = (ULONG)memory[0] - 4;
    } else if (bar == 1 && scenario == WRAPPING_BAR) {
        address = 0xfffffff0;
    }

    *(ULONG*)tags[0].ti_Data = address;
    *(ULONG*)tags[1].ti_Data = sizeof(memory[bar]);
    *(ULONG*)tags[2].ti_Data = scenario == INVALID_BAR ? 1 : 0;
    return 3;
}

static BOOL setAttrs(struct PCIEIFace* self, struct pci_dev* board, struct TagItem* tags)
{
    CHECK(self == &pcie && board == (APTR)&gpu && tags[0].ti_Tag == PRM_BoardOwner);
    if (scenario == PCIE_BUSY) {
        return FALSE;
    }

    owner = tags[0].ti_Data;
    return TRUE;
}

static UWORD readPcie(struct PCIEIFace* self, UBYTE reg, struct pci_dev* board)
{
    CHECK(self == &pcie && board == (APTR)&gpu && owner && reg == PCI_COMMAND);
    return command;
}

static void writePcie(struct PCIEIFace* self, UBYTE reg, UWORD value, struct pci_dev* board)
{
    CHECK(self == &pcie && board == (APTR)&gpu && owner && reg == PCI_COMMAND);
    command = value;
}

static ULONG readLong(struct PCIEIFace* self, APTR address)
{
    CHECK(self == &pcie && owner && address == memory[0]);
    return __builtin_bswap32(*(ULONG*)address);
}

int main(void)
{
    static struct ExecIFace exec = {
        .OpenLibrary = openLibrary, .CloseLibrary = closeLibrary, .GetInterface = getInterface,
        .DropInterface = dropInterface
    };
    pci.FindDevice = findDevice;
    pci.FreeDevice = freeDevice;
    gpu.ReadConfigWord = readConfig;
    gpu.WriteConfigWord = writeConfig;
    gpu.Lock = lockDevice;
    gpu.Unlock = unlockDevice;
    gpu.GetResourceRange = getRange;
    gpu.FreeResourceRange = freeRange;
    pcie.FindBoardA = findBoard;
    pcie.GetBoardAttrsA = getAttrs;
    pcie.SetBoardAttrsA = setAttrs;
    pcie.pci_read_config_word = readPcie;
    pcie.pci_write_config_word = writePcie;
    pcie.pci_inl = readLong;

    for (unsigned i = 0; i < 2; ++i) {
        ranges[i].Size = sizeof(memory[i]);
        ranges[i].Physical = 0x100000;
        ranges[i].BaseAddress = (ULONG)memory[i];
        ranges[i].Flags = PCI_RANGE_MEMORY;
    }

    for (scenario = NATIVE; scenario < SCENARIOS; ++scenario) {
        struct NvidiaBus bus = {0};
        const UWORD original = scenario == NO_NATIVE_INTERFACE ? 7 : 1;
        command = original;
        fallback = 0;
        ranges[1].BaseAddress = (ULONG)memory[1];
        if (scenario == OVERLAPPING_RANGES) {
            ranges[1].BaseAddress = (ULONG)memory[0] + 4;
        } else if (scenario == WRAPPING_RANGE) {
            ranges[1].BaseAddress = 0xfffffff0;
        }

        ranges[1].Flags = scenario == IO_RESOURCE ? PCI_RANGE_IO : PCI_RANGE_MEMORY;
        memory[0][0] = __builtin_bswap32(scenario == WRONG_GPU ? 0 : 0x126010a1);

        bool acquired = acquireNvidiaBus(&bus, &exec);
        CHECK(acquired == (scenario == NATIVE || scenario == NO_NATIVE_DEVICE || scenario == NO_NATIVE_INTERFACE ||
            scenario == BCM_ALIAS || scenario == OWNER_CHANGED || scenario == CONFIG_FAILED));
        CHECK(fallback == (scenario < NO_NATIVE_DEVICE ? 0 : scenario == BCM_ALIAS ? 2 : 1));

        if (acquired) {
            CHECK(bus.claimed && bus.bars[1].address == (UBYTE*)memory[1] && command == (original | PCI_COMMAND_MEMORY));
            CHECK(readNvidiaMmio(&bus, 1) == UINT32_MAX && readNvidiaMmio(&bus, sizeof(memory[0])) == UINT32_MAX);
            if (scenario == OWNER_CHANGED) {
                owner = 42;
                CHECK(!releaseNvidiaBus(&bus) && owner == 42 && command == 3);
                owner = (ULONG)&bus.owner;
            }
            if (scenario == CONFIG_FAILED) {
                command = 0xffff;
                CHECK(!releaseNvidiaBus(&bus) && owner == (ULONG)&bus.owner);
                command = 3;
            }
            CHECK(releaseNvidiaBus(&bus));
        }

        CHECK(!owner && !locked && !bus.library && command == original);
        CHECK(!libraries && !interfaces && !devices && !resources);
    }

    printf("%u scenarios, %u checks, %u failures\n", (unsigned)SCENARIOS, checks, failures);
    return failures != 0;
}
