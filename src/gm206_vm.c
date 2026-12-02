/* SPDX-License-Identifier: MIT
 * Copyright 2012, 2017 Red Hat Inc. See COPYING.MIT.
 * Copyright (c) 2014-2019 NVIDIA Corporation. See COPYING.NVIDIA.
 * GM206 4 KiB VRAM mapping, PDB joining and invalidation follow Nouveau
 * nvkm/subdev/mmu/vmm{gf100,gm200}.c in AROS 3793aef. MMU page policy
 * follows Nouveau gf100_fb_init_page and NVIDIA hw_fb_gm20b.h (21d9288).
 */
#include "gm206_vm.h"

unsigned gm206VmBigPageShift(const struct NvidiaRegisters* r)
{
    if (!r || !r->read32 || r->size < 0x100c84) {
        return 0;
    }
    uint32_t value = r->read32(r->context, 0x100c80);
    if (value == UINT32_MAX) {
        return 0;
    }
    // With PDB_BIG_PAGE_SIZE enabled, select 128 KiB in RAMIN. In
    // global mode bit 0 selects 64 KiB. Bit 12 controls compression tags
    // independently and does not select the page geometry.
    return !(value & 0x800) && (value & 1) ? 16 : 17;
}

static void store64(const struct Gm206Memory* memory, uint32_t offset, uint64_t value)
{
    memory->write32(memory->bar1.context, offset, (uint32_t)value);
    memory->write32(memory->bar1.context, offset + 4, (uint32_t)(value >> 32));
}

bool buildGm206Vm(const struct Gm206Memory* memory, uint32_t backing, uint32_t capacity,
    unsigned big_page_shift, const struct Gm206VmMapping* mappings, unsigned count, struct Gm206Vm* vm)
{
    if (!memory || !memory->write32 || !vm || !mappings || !count || (backing & 4095) ||
        backing > memory->bar1.size || capacity > memory->bar1.size - backing ||
        (big_page_shift != 16 && big_page_shift != 17)) {
        return false;
    }

    // Each directory entry covers 1024 large pages, or one small-page table.
    unsigned pde_shift = big_page_shift + 10;
    uint32_t dir_bytes = 8u << (40 - pde_shift);
    uint32_t table_bytes = 8u << (pde_shift - 12);
    uint64_t used = dir_bytes;
    const uint64_t limit = UINT64_C(1) << 40;
    uint64_t end = 0;
    for (unsigned i = 0; i < count; ++i) {
        const struct Gm206VmMapping* m = &mappings[i];
        if (m->kind != GM206_PITCH && m->kind != GM206_BLOCK && m->kind != GM206_Z16 &&
            m->kind != GM206_ZF32 && m->kind != GM206_Z24S8) {
            return false;
        }
        if (!m->size || ((m->physical | m->va | m->size) & 4095) || m->va < end ||
            m->va >= limit || m->physical >= limit || m->size > limit - m->va || m->size > limit - m->physical) {
            return false;
        }
        uint32_t first = m->va >> pde_shift;
        uint32_t last = (m->va + m->size - 1) >> pde_shift;
        unsigned new_tables = last - first + 1;
        if (i && first == ((end - 1) >> pde_shift)) {
            new_tables--;
        }
        used += (uint64_t)new_tables * table_bytes;
        end = m->va + m->size;
    }
    if (used > capacity) {
        return false;
    }

    for (unsigned i = 0; i < count; ++i) {
        const struct Gm206VmMapping* m = &mappings[i];
        if (m->physical < backing + used && backing < m->physical + m->size) {
            return false;
        }
    }

    for (uint32_t offset = 0; offset < used; offset += 4) {
        memory->write32(memory->bar1.context, backing + offset, 0);
    }
    uint32_t last_dir = UINT32_MAX;
    uint32_t next = backing + dir_bytes;
    uint32_t table = 0;
    for (unsigned i = 0; i < count; ++i) {
        const struct Gm206VmMapping* m = &mappings[i];
        for (uint64_t off = 0; off < m->size; off += 4096) {
            uint64_t va = m->va + off;
            uint32_t dir = va >> pde_shift;
            if (dir != last_dir) {
                table = next;
                next += table_bytes;
                // High PDE word describes the small-page table in local VRAM.
                memory->write32(memory->bar1.context, backing + dir * 8 + 4, (table >> 8) | 1);
                last_dir = dir;
            }
            uint32_t pte_offset = (uint32_t)((va >> 12) * 8) & (table_bytes - 1);
            store64(memory, table + pte_offset, ((uint64_t)m->kind << 36) |
                ((m->physical + off) >> 8) | (m->privileged ? 3u : 1u));
        }
    }

    *vm = (struct Gm206Vm){backing, (uint32_t)used, end, big_page_shift};
    return true;
}

bool joinGm206Vm(const struct Gm206Memory* memory, uint32_t instance, const struct Gm206Vm* vm)
{
    if (!memory || !memory->write32 || (instance & 4095) || instance > memory->bar1.size ||
        memory->bar1.size - instance < 4096 || !vm || !vm->limit || !vm->table_bytes ||
        (vm->big_page_shift != 16 && vm->big_page_shift != 17) ||
        ((uint64_t)instance < (uint64_t)vm->directory + vm->table_bytes &&
            (uint64_t)vm->directory < (uint64_t)instance + 4096)) {
        return false;
    }
    store64(memory, instance + 0x200, vm->directory | (vm->big_page_shift == 16 ? 0x800u : 0));
    store64(memory, instance + 0x208, vm->limit - 1);
    return true;
}

static uint32_t systemPte(const struct Gm206Memory* memory, const struct Gm206Vm* vm, uint64_t va)
{
    unsigned shift = vm->big_page_shift + 10;
    uint32_t directory_bytes = 8u << (40 - shift);
    uint32_t table_bytes = 8u << (shift - 12);
    uint32_t entry = vm->directory + (uint32_t)(va >> shift) * 8;
    uint32_t large = memory->bar1.read32(memory->bar1.context, entry);
    uint32_t small = memory->bar1.read32(memory->bar1.context, entry + 4);
    uint64_t table = (uint64_t)(small & ~15u) << 8;

    if (large || (small & 15) != 1 || table < (uint64_t)vm->directory + directory_bytes ||
        table > (uint64_t)vm->directory + vm->table_bytes ||
        table_bytes > (uint64_t)vm->directory + vm->table_bytes - table) {
        return 0;
    }

    return (uint32_t)table + ((uint32_t)(va >> 12) * 8 & (table_bytes - 1));
}

static bool mapSystemPages(const struct Gm206Memory* memory, const struct Gm206Vm* vm,
    uint64_t va, uint64_t bus, uint32_t bytes, bool empty)
{
    const uint64_t limit = UINT64_C(1) << 40;
    if (!memory || !memory->bar1.read32 || !memory->write32 || !vm ||
        (vm->big_page_shift != 16 && vm->big_page_shift != 17) ||
        !bytes || ((va | bus | bytes | vm->directory) & 4095) ||
        va >= vm->limit || bytes > vm->limit - va || vm->limit > limit ||
        bus >= limit || bytes > limit - bus || vm->directory > memory->bar1.size ||
        vm->table_bytes > memory->bar1.size - vm->directory ||
        vm->table_bytes < (8u << (30 - vm->big_page_shift))) {
        return false;
    }

    for (uint32_t offset = 0; offset < bytes; offset += 4096) {
        uint32_t pte = systemPte(memory, vm, va + offset);
        if (!pte) {
            return false;
        }
        uint32_t previous = memory->bar1.read32(memory->bar1.context, pte);
        if ((empty ? previous != 0 : (previous & 15) != 1) ||
            memory->bar1.read32(memory->bar1.context, pte + 4)) {
            return false;
        }
    }

    // gf100_vmm_valid/gf100_vmm_aper: VALID, RO, VOL and coherent HOST
    // aperture. VOL bypasses GPU L2 caching of the CPU-written stream.
    const uint64_t flags = UINT64_C(5) | (UINT64_C(5) << 32);
    for (uint32_t offset = 0; offset < bytes; offset += 4096) {
        store64(memory, systemPte(memory, vm, va + offset), ((bus + offset) >> 8) | flags);
    }

    return true;
}

static bool waitRegister(const struct Gm206HdmiIo* io, unsigned address, uint32_t mask, bool set)
{
    for (unsigned i = 0; i < 20000; i++) {
        uint32_t value = io->registers.read32(io->registers.context, address);
        if (value == UINT32_MAX) {
            return false;
        }
        if (!!(value & mask) == set) {
            return true;
        }
        io->delay(io->timer, 100);
    }
    return false;
}

bool flushGm206Vm(const struct Gm206HdmiIo* io, const struct Gm206Vm* vm)
{
    if (!io || !io->registers.read32 || !io->write32 || !io->delay || !vm || !vm->table_bytes ||
        io->registers.size < 0x100cc0) {
        return false;
    }

    io->write32(io->registers.context, 0x070000, 1);
    if (!waitRegister(io, 0x070000, 2, false) || !waitRegister(io, 0x100c80, 0xff0000, true)) {
        return false;
    }

    io->write32(io->registers.context, 0x100cb8, vm->directory >> 8);
    io->write32(io->registers.context, 0x100cbc, 0x80000001);
    return waitRegister(io, 0x100c80, 0x8000, true);
}

bool mapGm206SystemMemory(const struct Gm206Memory* memory, const struct Gm206Vm* vm,
    uint64_t va, uint64_t bus, uint32_t bytes)
{
    return mapSystemPages(memory, vm, va, bus, bytes, false);
}

bool mapGm206EmptySystemMemory(const struct Gm206Memory* memory, const struct Gm206Vm* vm,
    uint64_t va, uint64_t bus, uint32_t bytes)
{
    return mapSystemPages(memory, vm, va, bus, bytes, true);
}
