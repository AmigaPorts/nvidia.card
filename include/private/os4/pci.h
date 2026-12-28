/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <exec/exec.h>
#include <interfaces/expansion.h>
#include <interfaces/pcie.h>
#include <stdbool.h>
#include <stdint.h>

struct NvidiaBar {
    UBYTE* address;
    ULONG size;
};

// Check the CPU mappings in BAR order before enabling memory decoding.
// A framebuffer write must never reach the register aperture.
static inline bool setNvidiaBar(struct NvidiaBar bars[2], unsigned index, ULONG address, ULONG size)
{
    if (index >= 2 || !address || (address & 3) || size < 4 || size - 1 > UINT32_MAX - address) {
        return false;
    }

    if (index == 1) {
        ULONG registers = (ULONG)bars[0].address;
        if (address < registers ? registers - address < size : address - registers < bars[0].size) {
            return false;
        }
    }

    bars[index] = (struct NvidiaBar){(UBYTE*)address, size};
    return true;
}

struct NvidiaBus {
    struct ExecIFace* exec;
    struct Library* library;
    struct PCIIFace* pci;
    struct PCIDevice* device;
    struct PCIEIFace* pcie;
    struct pci_dev* board;
    struct Node owner;
    struct NvidiaBar bars[2];
    bool claimed, enabled;
};

bool acquireNvidiaBus(struct NvidiaBus* bus, struct ExecIFace* exec);
bool releaseNvidiaBus(struct NvidiaBus* bus);
uint32_t readNvidiaMmio(void* context, uint32_t offset);
void writeNvidiaMmio(void* context, uint32_t offset, uint32_t value);
uint8_t readNvidiaMmioByte(void* context, uint32_t offset);
void writeNvidiaMmioByte(void* context, uint32_t offset, uint8_t value);
uint32_t readNvidiaVram(void* context, uint32_t offset);
void writeNvidiaVram(void* context, uint32_t offset, uint32_t value);
