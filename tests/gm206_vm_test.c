/* SPDX-License-Identifier: MPL-2.0 */
#include "gm206_vm.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static uint32_t words[1024 * 1024 / 4];
static unsigned writes;

static void put(void* memory, uint32_t off, uint32_t value)
{
    assert(!(off & 3) && off < sizeof(words));
    ((uint32_t*)memory)[off / 4] = value;
    ++writes;
}

static uint32_t get(void* memory, uint32_t off)
{
    assert(!(off & 3) && off < sizeof(words));
    return ((uint32_t*)memory)[off / 4];
}

static uint32_t policy(void* v, uint32_t addr)
{
    assert(addr == 0x100c80);
    return *(uint32_t*)v;
}

int main(void)
{
    uint32_t cfg = 0;
    struct NvidiaRegisters r = {&cfg, 0x100c84, policy};
    for (unsigned bits = 0; bits < 8; ++bits) {
        cfg = (bits & 1) | ((bits & 6) << 10);
        assert(gm206VmBigPageShift(&r) == ((bits & 2) ? 17u : (bits & 1) ? 16u : 17u));
    }
    cfg = 0x00208001; // R230 GTX 960 firmware default: 64 MiB per PDE.
    assert(gm206VmBigPageShift(&r) == 16);
    struct Gm206Memory mem = {{words, sizeof(words), get}, put};
    const uint64_t va = UINT64_C(0xe001000000);
    const uint64_t physical = UINT64_C(0xaf10000000);
    struct Gm206VmMapping maps[] = {{va, physical, 4096, false, GM206_PITCH}, {va + 8192, physical + 0x17000, 8192, true, GM206_BLOCK}};
    for (unsigned shift = 16; shift < 18; ++shift) {
        struct Gm206Vm vm = {0};
        unsigned directory_bytes = (shift == 17) ? 65536 : 131072;
        unsigned capacity = (shift == 17) ? 327680 : 262144;
        unsigned directory = 0x2000;
        unsigned table = directory + directory_bytes;
        unsigned pde = directory + (va >> (shift + 10)) * 8;
        unsigned pte = table + ((va >> 12) & ((1u << (shift - 2)) - 1)) * 8;
        memset(words, 0xab, sizeof(words));
        writes = 0;
        assert(!buildGm206Vm(&mem, directory, capacity - 1, shift, maps, 2, &vm));
        assert(writes == 0);
        assert(buildGm206Vm(&mem, directory, capacity, shift, maps, 2, &vm));
        assert(vm.limit == va + 4 * 4096 && vm.table_bytes == capacity);
        assert(words[pde / 4] == 0 && words[pde / 4 + 1] == (table >> 8 | 1));
        assert(words[pte / 4] == (physical >> 8 | 1));
        assert(words[pte / 4 + 2] == 0); // Unmapped gap.
        assert(words[pte / 4 + 4] == ((physical + 0x17000) >> 8 | 3));
        assert(words[pte / 4 + 1] == 0 && words[pte / 4 + 5] == 0xfe0 && words[pte / 4 + 7] == 0xfe0);
        assert(words[pte / 4 + 6] == ((physical + 0x18000) >> 8 | 3));
        assert(!joinGm206Vm(&mem, directory, &vm));
        assert(joinGm206Vm(&mem, 0, &vm));
        assert(words[0x200 / 4] == (directory | (shift == 16 ? 0x800 : 0)));
        assert(words[0x208 / 4] == (uint32_t)(vm.limit - 1));
        assert(words[0x20c / 4] == (vm.limit - 1) >> 32);
        struct Gm206VmMapping bad = {0, directory, 4096, false, GM206_PITCH};
        writes = 0;
        assert(!buildGm206Vm(&mem, directory, capacity, shift, &bad, 1, &vm));
        assert(!writes);

        // A hole or privileged mapping must reject the entire replacement
        // before any valid preceding PTE can be changed.
        assert(!mapGm206SystemMemory(&mem, &vm, va, 0x12345000, 8192));
        assert(!mapGm206SystemMemory(&mem, &vm, va + 8192, 0x12345000, 4096));
        assert(!writes);

        // A corrupt PDE cannot redirect writes outside this VM's tables.
        uint32_t saved = words[pde / 4 + 1];
        words[pde / 4 + 1] = (directory >> 8) | 1;
        assert(!mapGm206SystemMemory(&mem, &vm, va, 0x12345000, 4096));
        words[pde / 4 + 1] = ((directory + capacity) >> 8) | 1;
        assert(!mapGm206SystemMemory(&mem, &vm, va, 0x12345000, 4096));
        words[pde / 4 + 1] = saved;
        assert(!writes);

        assert(mapGm206SystemMemory(&mem, &vm, va, 0x12345000, 4096));
        assert(words[pte / 4] == 0x00123455 && words[pte / 4 + 1] == 5);
        assert(writes == 2);
        assert(!mapGm206SystemMemory(&mem, &vm, va, 0x12345000, 4096));
        assert(writes == 2);

        // A per-packet DMA mapping must fill only empty PTEs and reject a
        // partially occupied range before publishing any translations.
        uint64_t hole = va + 4096;
        writes = 0;
        assert(!mapGm206EmptySystemMemory(&mem, &vm, hole, 0xabc000, 8192));
        assert(!writes && !words[pte / 4 + 2]);
        assert(mapGm206EmptySystemMemory(&mem, &vm, hole, 0xabc000, 4096));
        assert(words[pte / 4 + 2] == 0xabc5 && words[pte / 4 + 3] == 5);
        assert(!mapGm206EmptySystemMemory(&mem, &vm, hole, 0xdef000, 4096));
        assert(writes == 2);

        struct Gm206VmMapping depth = {va, physical, 4096, false, GM206_Z24S8};
        assert(buildGm206Vm(&mem, directory, capacity, shift, &depth, 1, &vm));
        assert(words[pte / 4] == (physical >> 8 | 1));
        assert(words[pte / 4 + 1] == 0x460); // Maxwell uncompressed Z24S8.

        // Cross a PDE boundary, with bus addresses beyond 32 bits. The VM
        // helper must retain them; public PCI callers separately validate
        // whatever address width their own DMA API can represent.
        uint64_t boundary = UINT64_C(1) << (shift + 10);
        struct Gm206VmMapping span = {boundary - 4096, 0x500000, 8192, false, GM206_PITCH};
        assert(buildGm206Vm(&mem, directory, sizeof(words) - directory, shift, &span, 1, &vm));
        uint32_t first_pte = table + (8u << (shift - 2)) - 8;
        uint32_t second_pte = table + (8u << (shift - 2));
        writes = 0;
        assert(!mapGm206SystemMemory(&mem, &vm, span.va, UINT64_C(0xfffffff000), 8192));
        assert(!mapGm206SystemMemory(&mem, &vm, span.va + 1, 0x12345000, 4096));
        assert(!writes);
        assert(mapGm206SystemMemory(&mem, &vm, span.va, UINT64_C(0x8123450000), 8192));
        assert(words[first_pte / 4] == 0x81234505 && words[first_pte / 4 + 1] == 5);
        assert(words[second_pte / 4] == 0x81234515 && words[second_pte / 4 + 1] == 5);
        assert(writes == 4);
    }
    // Captured R230 failure. PBDMA requested the first ring entry from
    // VA 0x0fe5c000 while firmware selected 64 MiB per PDE. A directory
    // built for 128 MiB spans incorrectly places this translation in PDE1.
    const struct Gm206VmMapping ring = {0x0fe5c000, 0x0fe5c000, 4096, false, GM206_PITCH};
    struct Gm206Vm fifo;
    assert(buildGm206Vm(&mem, 0, sizeof(words), gm206VmBigPageShift(&r), &ring, 1, &fifo));
    assert(words[1 * 2 + 1] == 0 && words[3 * 2] == 0 && words[3 * 2 + 1] == 0x201);
    unsigned slot = (0x0fe5c000u >> 12) & 16383;
    assert(words[(128 * 1024) / 4 + 2 * slot] == 0x000fe5c1);
    puts("GM206 40-bit GPU page tables, directory policy, unmapped gaps and RAMIN join passed.");
    return 0;
}
