/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <exec/nodes.h>
#include <libraries/openpci.h>

#include "gm206.h"

struct ExecBase;
struct Library;

struct Library* openNvidiaPci(struct ExecBase* SysBase);

struct NvidiaLink {
    UBYTE speed, width, maximum, target;
    BOOL training;
};

struct NvidiaLink readNvidiaLink(struct Library* library, struct pci_dev* device);

struct NvidiaAperture {
    ULONG address;
    ULONG size;
};

BOOL getNvidiaAperture(struct Library* library, struct pci_dev* board, struct NvidiaAperture* aperture);

struct NvidiaPci {
    struct Library* library;
    struct pci_dev* board;
    struct Node owner;
    APTR registers;
    ULONG register_size;
    BOOL enabled_decode;
};

enum NvidiaPciResult { NVIDIA_PCI_OK, NVIDIA_PCI_INVALID, NVIDIA_PCI_BUSY, NVIDIA_PCI_DISABLED, NVIDIA_PCI_UNMAPPED };

// A zero-initialized, immovable state and an open library are required. No PCI
// configuration is written unless enable_decode is requested. On release, the
// command register retains its original memory-decode state.
enum NvidiaPciResult claimNvidiaRegisters(
    struct Library* library, struct pci_dev* board, struct NvidiaPci* state, BOOL enable_decode);
BOOL releaseNvidiaRegisters(struct NvidiaPci* state);
struct NvidiaRegisters nvidiaRegisterAccess(struct NvidiaPci* state);
void writeNvidiaRegister(void* context, uint32_t offset, uint32_t value);
uint8_t readNvidiaByte(void* context, uint32_t offset);
void writeNvidiaByte(void* context, uint32_t offset, uint8_t value);

enum G84ColdResult { G84_COLD_UNAVAILABLE, G84_COLD_ALREADY, G84_COLD_INVALID, G84_COLD_NO_MEMORY, G84_COLD_READY };
enum G84ColdResult coldStartG84(struct NvidiaPci* pci, struct ExecBase* exec, unsigned* failure);
