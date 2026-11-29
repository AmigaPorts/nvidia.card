/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <exec/nodes.h>
#include <libraries/openpci.h>

#include "gm206.h"

struct Library;

struct NvidiaPci {
    struct Library* library;
    struct pci_dev* board;
    struct Node owner;
    APTR registers;
    ULONG register_size;
    BOOL enabled_decode;
};

enum NvidiaPciResult {
    NVIDIA_PCI_OK,
    NVIDIA_PCI_INVALID,
    NVIDIA_PCI_BUSY,
    NVIDIA_PCI_DISABLED,
    NVIDIA_PCI_UNMAPPED
};

// A zero-initialized, immovable state and an open library are required. No PCI
// configuration is written unless enable_decode is requested. On release, the
// command register retains its original memory-decode state.
enum NvidiaPciResult claimNvidiaRegisters(struct Library* library, struct pci_dev* board,
    struct NvidiaPci* state, BOOL enable_decode);
BOOL releaseNvidiaRegisters(struct NvidiaPci* state);
struct NvidiaRegisters nvidiaRegisterAccess(struct NvidiaPci* state);
void writeNvidiaRegister(void* context, uint32_t offset, uint32_t value);
