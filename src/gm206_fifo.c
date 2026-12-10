/* SPDX-License-Identifier: MIT
 * Copyright 2012, 2013, 2016 Red Hat Inc. See COPYING.MIT.
 * Copyright (c) 2020 NVIDIA Corporation. See COPYING.NVIDIA.
 * Instance, USERD and runlist programming follow MIT Nouveau's
 * nvkm/engine/fifo/{gk104,gm107,gpfifogk104,gk208}.c. GPFIFO entries
 * use NVIDIA open-gpu-doc classes/host/clb06f.h.
 */
#include "gm206_fifo.h"
#include "gm206_dma.h"
#include <stddef.h>

enum {
    PMC = 0x200, PBDMA_ENABLE = 0x204,
    USERD = 0x2254, RUN_BASE = 0x2270, RUN_LENGTH = 0x2274,
    RUN_STATUS = 0x2284, PREEMPT = 0x2634, SLOT = 0x800000,
    BAR_FLUSH = 0x70000, ENT_COUNT = 512
};

static uint32_t reg(const struct Gm206Fifo* f, unsigned n)
{
    return f->io.registers.read32(f->io.registers.context, n);
}

static void setReg(const struct Gm206Fifo* f, unsigned n, uint32_t value)
{
    f->io.write32(f->io.registers.context, n, value);
}

static uint32_t load(const struct Gm206Fifo* f, unsigned offset)
{
    return f->memory.bar1.read32(f->memory.bar1.context, offset);
}

static void store(const struct Gm206Fifo* f, unsigned offset, uint32_t value)
{
    f->memory.write32(f->memory.bar1.context, offset, value);
}

static bool waitClear(const struct Gm206Fifo* f, unsigned n, uint32_t bits)
{
    // Posted command writes usually drain within a few PCI reads.
    unsigned fast_polls = n == BAR_FLUSH ? 16 : 0;
    for (unsigned i = 0; i < fast_polls + 20000; ++i) {
        uint32_t v = reg(f, n);
        if (v == UINT32_MAX) {
            break;
        }
        if (!(v & bits)) {
            return true;
        }
        if (i >= fast_polls) {
            f->io.delay(f->io.timer, 100);
        }
    }
    return false;
}

static bool drain(const struct Gm206Fifo* f)
{
    setReg(f, BAR_FLUSH, 1);
    return waitClear(f, BAR_FLUSH, 2);
}

bool openGm206Fifo(struct Gm206Fifo* fifo, const struct Gm206HdmiIo* io,
    const struct Gm206Memory* memory, uint32_t userd)
{
    if (!fifo || fifo->owned || !io || !io->registers.read32 || !io->write32 || !io->delay ||
        io->registers.size < SLOT + 8 * 4096 || !memory || !memory->bar1.read32 || !memory->write32 ||
        userd & 4095 || userd > memory->bar1.size || memory->bar1.size - userd < 4096) {
        return false;
    }

    struct Gm206Fifo f = {.io = *io, .memory = *memory, .userd = userd};
    uint32_t pmc = reg(&f, PMC);
    if (((reg(&f, 0) >> 20) & 0x1ff) != 0x126 || reg(&f, 0x1704) != 0 ||
        pmc == UINT32_MAX || !(pmc & (1u << 8))) {
        return false;
    }

    // USERD is global. Changing its base under a foreign channel would make
    // writes to that channel's control area land in our client's page.
    for (unsigned i = 0; i < 4096; ++i) {
        if (reg(&f, SLOT + 8 * i) & 0x80000000u) {
            return false;
        }
    }
    f.original_userd = reg(&f, USERD);
    if (f.original_userd == UINT32_MAX) {
        return false;
    }

    uint32_t base = 0x10000000u | (userd >> 12);
    f.owned = true;
    *fifo = f;
    setReg(fifo, USERD, base);
    if (reg(fifo, USERD) != base) {
        closeGm206Fifo(fifo);
        return false;
    }
    return true;
}

static bool runlist(const struct Gm206Queue* q, unsigned entries)
{
    struct Gm206Fifo* f = q->fifo;
    unsigned status = RUN_STATUS + 8 * q->runlist;
    if (!waitClear(f, status, 1u << 20)) {
        return false;
    }
    setReg(f, RUN_BASE, q->runlist_page >> 12);
    setReg(f, RUN_LENGTH, (q->runlist << 20) | entries);
    return waitClear(f, status, 1u << 20);
}

static bool intersects(uint64_t a, uint64_t size, uint64_t b, uint64_t length)
{
    return a < b + length && b < a + size;
}

bool openGm206Queue(struct Gm206Queue* queue, struct Gm206Fifo* f, const struct Gm206Vm* vm,
    uint32_t pages, uint64_t entries_va, unsigned run, unsigned pb, unsigned reset_bit, uint64_t gr_context_va)
{
    unsigned push_pages = gr_context_va ? GM206_GR_PUSH_PAGES : GM206_CE_PUSH_PAGES;
    unsigned queue_bytes = (4 + push_pages) * 4096;
    unsigned mapped_bytes = (2 + push_pages) * 4096;

    if (!queue || queue->fifo || !f || !f->owned || !vm || run >= 16 || pb >= 32 || reset_bit >= 32 ||
        (f->runlists & (1u << run)) || (f->pbdmas & (1u << pb)) || (pages & 4095) || (entries_va & 4095) ||
        (gr_context_va & 4095) || gr_context_va >= vm->limit ||
        pages > f->memory.bar1.size || f->memory.bar1.size - pages < queue_bytes ||
        entries_va >= vm->limit || vm->limit - entries_va < mapped_bytes ||
        intersects(pages, queue_bytes, f->userd, 4096) ||
        intersects(pages, queue_bytes, vm->directory, vm->table_bytes)) {
        return false;
    }
    unsigned nr = reg(f, 0x2004) & 255;
    uint32_t route = reg(f, 0x2390 + 4 * pb);
    uint32_t enabled = reg(f, PBDMA_ENABLE);
    uint32_t pmc = reg(f, PMC);
    if (pb >= nr || route == UINT32_MAX || !(route & (1u << run)) || enabled == UINT32_MAX ||
        !(enabled & (1u << pb)) || pmc == UINT32_MAX || !waitClear(f, RUN_STATUS + 8 * run, 1u << 20)) {
        return false;
    }
    unsigned slot = 0;
    while (slot < 8 && (f->slots & (1u << slot))) {
        ++slot;
    }
    if (slot == 8 || (reg(f, SLOT + 8 * slot) & 0x80000000u)) {
        return false;
    }

    unsigned hw = 0x040000 + 0x2000 * pb;
    uint32_t format = reg(f, hw + 0x13c);
    uint32_t timeout = reg(f, hw + 0x12c);
    if (format == UINT32_MAX || timeout == UINT32_MAX) {
        return false;
    }

    uint32_t control = f->userd + slot * 0x200;
    for (unsigned i = 0; i < 0x200; i += 4) {
        store(f, control + i, 0);
    }
    for (unsigned i = 0; i < queue_bytes; i += 4) {
        store(f, pages + i, 0);
    }
    static const struct { unsigned off; uint32_t value; } ramfc[] = {
        {0x10, 0xface}, {0x30, 0xfffff902}, {0x84, 0x20400000}, {0x94, 0x30000001},
        {0x9c, 0x100}, {0xac, 0x1f}, {0xb8, 0xf8000000}, {0xf8, 0x10003080}, {0xfc, 0x10000010}
    };
    for (unsigned i = 0; i < sizeof(ramfc) / sizeof(*ramfc); ++i) {
        store(f, pages + ramfc[i].off, ramfc[i].value);
    }
    store(f, pages + 0x08, control);
    store(f, pages + 0x48, (uint32_t)entries_va);
    store(f, pages + 0x4c, (entries_va >> 32) | (9u << 16));
    store(f, pages + 0xe8, slot);
    if (gr_context_va) {
        store(f, pages + 0x210, (uint32_t)gr_context_va | 4);
        store(f, pages + 0x214, gr_context_va >> 32);
    }
    uint32_t runlist_page = pages + 4096;
    store(f, runlist_page, slot);
    store(f, runlist_page + 4, pages >> 12);
    if (!joinGm206Vm(&f->memory, pages, vm) || !flushGm206Vm(&f->io, vm)) {
        return false;
    }

    uint32_t pmc_bit = 1u << reset_bit;
    queue->fifo = f;
    queue->instance = pages;
    queue->runlist_page = runlist_page;
    queue->entries = pages + 2 * 4096;
    queue->push = pages + 3 * 4096;
    queue->fence = queue->push + push_pages * 4096;
    queue->entries_va = entries_va;
    queue->push_va = entries_va + 4096;
    queue->fence_va = queue->push_va + push_pages * 4096;
    queue->slot = slot;
    queue->runlist = run;
    queue->pbdma = pb;
    queue->format_before = format;
    queue->timeout_before = timeout;
    queue->pmc_bit = pmc_bit;
    queue->pmc_restore = pmc_bit & ~pmc;
    queue->gr_engines = 0;
    queue->put = 0;
    queue->sequence = 0;
    queue->pending = false;
    queue->stalled = false;
    queue->bound = false;
    queue->uploaded_words = 0;
    f->slots |= 1u << slot;
    f->runlists |= 1u << run;
    f->pbdmas |= 1u << pb;
    if (queue->pmc_restore) {
        setReg(f, PMC, pmc | pmc_bit);
        if ((reg(f, PMC) & pmc_bit) == 0) {
            closeGm206Queue(queue);
            return false;
        }
    }
    setReg(f, hw + 0x13c, format & ~0x10000100u);
    setReg(f, hw + 0x12c, 0xffff);
    uint32_t addr = SLOT + 8 * slot;
    setReg(f, addr + 4, (reg(f, addr + 4) & ~0xf0000u) | (run << 16));
    setReg(f, addr, 0x80000000u | (pages >> 12));
    queue->bound = true;
    setReg(f, addr + 4, reg(f, addr + 4) | 0x400);
    if (!runlist(queue, 1)) {
        closeGm206Queue(queue);
        return false;
    }
    setReg(f, addr + 4, reg(f, addr + 4) | 0x400);
    return true;
}

uint32_t nextGm206Sequence(const struct Gm206Queue* q)
{
    uint32_t value = q->sequence + 1;
    return value ? value : 1;
}

enum Gm206Submit submitGm206Queue(struct Gm206Queue* q, const uint32_t* words,
    unsigned count, uint32_t sequence)
{
    if (q && q->stalled) {
        return GM206_IN_FLIGHT;
    }
    if (!q || !q->bound || !words || !count || count > (q->fence - q->push) / sizeof(*words) ||
        sequence != nextGm206Sequence(q)) {
        return GM206_NOT_SUBMITTED;
    }
    struct Gm206Fifo* f = q->fifo;
    uint32_t control = f->userd + q->slot * 0x200;
    // The semaphore confirms execution; GP_GET confirms PFIFO no longer
    // needs the entry. Require both before overwriting the command page.
    if (load(f, control + 0x88) != q->put) {
        return GM206_NOT_SUBMITTED;
    }
    // PFIFO only reads the queue's private command pages. Submit the full
    // packet each time, writing only words that changed since the last flush.
    unsigned uploaded = q->uploaded_words;
    for (unsigned i = 0; i < count; ++i) {
        uint32_t value = words[i];
        if (i >= uploaded || value != q->push_shadow[i]) {
            store(f, q->push + 4 * i, value);
            q->push_shadow[i] = value;
        }
    }
    store(f, q->entries + 8 * q->put, (uint32_t)q->push_va);
    store(f, q->entries + 8 * q->put + 4, (q->push_va >> 32) | (count << 10));
    if (!drain(f)) {
        q->uploaded_words = 0;
        return GM206_NOT_SUBMITTED;
    }
    if (count > uploaded) {
        q->uploaded_words = count;
    }

    q->put = (q->put + 1) & (ENT_COUNT - 1);
    q->sequence = sequence;
    q->pending = true;
    store(f, control + 0x8c, q->put);
    return drainGm206Queue(q) ? GM206_COMPLETED : GM206_IN_FLIGHT;
}

bool drainGm206Queue(struct Gm206Queue* q)
{
    if (!q || !q->pending) {
        return true;
    }
    struct Gm206Fifo* f = q->fifo;
    uint32_t control = f->userd + q->slot * 0x200;
    // Poll short jobs directly. Graphics draws often finish during the first
    // timer interval, so increase that interval as the wait gets longer.
    const unsigned fast_polls = 16, max_delay = 100;
    unsigned interval = q->gr_engines ? 4 : max_delay;
    unsigned remaining = 20000 * max_delay;
    for (unsigned i = 0; remaining; ++i) {
        if (load(f, q->fence) == q->sequence && load(f, control + 0x88) == q->put) {
            q->pending = false;
            q->stalled = false;
            return true;
        }
        if (i >= fast_polls) {
            unsigned delay = interval < remaining ? interval : remaining;
            f->io.delay(f->io.timer, delay);
            remaining -= delay;
            interval = interval < max_delay / 2 ? 2 * interval : max_delay;
        }
    }
    q->stalled = true;
    return false;
}

bool closeGm206Queue(struct Gm206Queue* q)
{
    if (!q || !q->fifo) {
        return true;
    }
    if (!drainGm206Queue(q)) {
        return false;
    }
    struct Gm206Fifo* f = q->fifo;
    uint32_t addr = SLOT + 8 * q->slot;
    if (q->bound) {
        setReg(f, addr + 4, reg(f, addr + 4) | 0x800);
        setReg(f, PREEMPT, q->slot);
        if (!waitClear(f, PREEMPT, 1u << 20) || !runlist(q, 0)) {
            q->stalled = true;
            return false;
        }
        setReg(f, addr, 0);
        if (reg(f, addr) & 0x80000000u) {
            q->stalled = true;
            return false;
        }
        q->bound = false;
    }

    unsigned hw = 0x040000 + 0x2000 * q->pbdma;
    setReg(f, hw + 0x13c, q->format_before);
    setReg(f, hw + 0x12c, q->timeout_before);
    if (q->pmc_restore) {
        setReg(f, PMC, reg(f, PMC) & ~q->pmc_restore);
    }
    f->slots &= ~(1u << q->slot);
    f->runlists &= ~(1u << q->runlist);
    f->pbdmas &= ~(1u << q->pbdma);
    q->fifo = NULL;
    return true;
}

bool closeGm206Fifo(struct Gm206Fifo* f)
{
    if (!f || !f->owned) {
        return true;
    }
    if (f->slots) {
        return false;
    }
    setReg(f, USERD, f->original_userd);
    if (reg(f, USERD) != f->original_userd) {
        return false;
    }
    f->owned = false;
    return true;
}

static bool clearChannelFaults(const struct Gm206Queue* q)
{
    struct Gm206Fifo* f = q->fifo;
    uint32_t mask = reg(f, 0x259c);
    if (mask == UINT32_MAX) {
        return false;
    }
    uint32_t owned = 0;
    for (unsigned unit = 0; mask && unit < 32; ++unit) {
        uint32_t bit = 1u << unit;
        if ((mask & bit) && reg(f, 0x2800 + 16 * unit) == (q->instance >> 12)) {
            owned |= bit;
        }
    }
    if (!owned) {
        return true;
    }
    setReg(f, 0x259c, owned);
    uint32_t remaining = reg(f, 0x259c);
    if (remaining & owned) {
        return false;
    }
    if (!remaining) {
        setReg(f, 0x2100, 0x10000000);
    }
    return true;
}

static bool abortQueue(struct Gm206Queue* q, unsigned engines, uint32_t reset, bool restore)
{
    if (!q || !q->bound || !engines || !reset) {
        return false;
    }
    struct Gm206Fifo* f = q->fifo;
    const uint32_t runmask = 1u << q->runlist;
    const uint32_t channel = SLOT + 8 * q->slot;
    uint32_t blocked = reg(f, 0x2630);
    uint32_t control = reg(f, channel + 4);
    uint32_t pmc = reg(f, PMC);
    if (blocked == UINT32_MAX || control == UINT32_MAX || pmc == UINT32_MAX ||
        !(f->runlists & runmask) || !(f->slots & (1u << q->slot))) {
        return false;
    }

    // Stop new work before resetting the TOP-routed engines this channel owns.
    // Leave it blocked in reset if any acknowledgment fails.
    q->stalled = true;
    setReg(f, channel + 4, control | 0x800);
    setReg(f, 0x2630, blocked | runmask);
    if (reg(f, 0x2630) != (blocked | runmask)) {
        return false;
    }
    setReg(f, PMC, pmc & ~reset);
    if (reg(f, PMC) != (pmc & ~reset) || !clearChannelFaults(q) || !runlist(q, 0)) {
        return false;
    }

    setReg(f, PREEMPT, q->slot);
    if (!waitClear(f, PREEMPT, 1u << 20)) {
        return false;
    }
    for (unsigned engine = 0; engine < 16; ++engine) {
        if ((engines & (1u << engine)) && !waitClear(f, 0x2640 + 8 * engine, 0x8000e000u)) {
            return false;
        }
    }
    setReg(f, channel, 0);
    if (reg(f, channel) & 0x80000000u) {
        return false;
    }
    q->bound = false;
    q->pending = false;
    setReg(f, 0x262c, runmask);
    setReg(f, 0x2630, reg(f, 0x2630) & ~runmask);
    if (restore && !(q->pmc_restore & q->pmc_bit)) {
        setReg(f, PMC, reg(f, PMC) | q->pmc_bit);
    }
    return closeGm206Queue(q);
}

bool abortGm206CopyQueue(struct Gm206Queue* q, unsigned engine)
{
    return q && !q->gr_engines && engine < 16 && abortQueue(q, 1u << engine, q->pmc_bit, true);
}

bool abortGm206GrQueue(struct Gm206Queue* q)
{
    // B197 is the only class dispatched on this queue. Block its runlist
    // and reset GR and the companion engines originally enabled by us.
    return q && q->gr_engines && abortQueue(q, q->gr_engines, q->pmc_bit | q->pmc_restore, false);
}

static bool enqueuePacket(struct Gm206Queue* q, struct Gm206PacketSlot* slot, uint32_t physical,
    uint64_t virtual_address, uint32_t fence, const uint32_t* words, unsigned count, uint32_t sequence,
    unsigned copy_slots)
{
    const uint64_t limit = UINT64_C(1) << 40;
    if (!q || !q->fifo || !slot || !q->bound || q->pending || q->stalled || !count ||
        (virtual_address & 3) || virtual_address >= limit ||
        (words && ((physical & 3) || physical > q->fifo->memory.bar1.size ||
            count > (q->fifo->memory.bar1.size - physical) / 4)) ||
        (uint64_t)count * 4 > limit - virtual_address || fence <= q->fence || (fence & 15) ||
        fence - q->fence > 4096 - 16 ||
        count > (words ? GM206_GR_PUSH_WORDS : GM206_GR_DMA_PUSH_WORDS) ||
        sequence != nextGm206Sequence(q)) {
        return false;
    }
    if (!q->gr_engines) {
        uint32_t slot_offset = fence - q->fence;
        unsigned index = slot_offset / 16 - 1;
        uint64_t address = (uint64_t)q->fence + (index + 1) * 4096;
        if (!words || index >= copy_slots || physical != address ||
            virtual_address != q->fence_va + (index + 1) * 4096 || count > 4096 / 4) {
            return false;
        }
    }

    struct Gm206Fifo* f = q->fifo;
    uint32_t control = f->userd + q->slot * 0x200;
    unsigned next = (q->put + 1) & (ENT_COUNT - 1);
    unsigned get = load(f, control + 0x88);
    if (get >= ENT_COUNT || get == next) {
        return false;
    }

    if (words) {
        for (unsigned i = 0; i < count; ++i) {
            if (i >= slot->uploaded || slot->shadow[i] != words[i]) {
                store(f, physical + 4 * i, words[i]);
                slot->shadow[i] = words[i];
            }
        }
    }

    store(f, fence, 0);
    store(f, q->entries + 8 * q->put, (uint32_t)virtual_address);
    store(f, q->entries + 8 * q->put + 4, (virtual_address >> 32) | (count << 10));
    if (!drain(f)) {
        slot->uploaded = 0;
        return false;
    }
    if (words && slot->uploaded < count) {
        slot->uploaded = count;
    }
    slot->end_put = next;
    slot->sequence = sequence;
    q->sequence = sequence;
    q->put = next;
    store(f, control + 0x8c, next);
    return true;
}


bool enqueueGm206Packet(struct Gm206Queue* q, struct Gm206PacketSlot* slot, uint32_t physical,
    uint64_t virtual_address, uint32_t fence, const uint32_t* words, unsigned count, uint32_t sequence)
{
    return words && enqueuePacket(q, slot, physical, virtual_address, fence, words, count, sequence,
        GM206_CE_PACKET_SLOTS);
}

bool enqueueGm206UploadPacket(struct Gm206Queue* q, struct Gm206PacketSlot* slot, unsigned index,
    const uint32_t* words, unsigned count, uint32_t sequence)
{
    if (!q || q->gr_engines || !words || index >= GM206_UPLOAD_SLOTS) {
        return false;
    }

    uint32_t offset = (index + 1) * 4096;
    return enqueuePacket(q, slot, q->fence + offset, q->fence_va + offset, q->fence + (index + 1) * 16,
        words, count, sequence, GM206_UPLOAD_SLOTS);
}

bool enqueueGm206MappedPacket(struct Gm206Queue* q, struct Gm206PacketSlot* slot, uint64_t virtual_address,
    uint32_t fence, unsigned count, uint32_t sequence)
{
    return enqueuePacket(q, slot, 0, virtual_address, fence, NULL, count, sequence, 0);
}

bool completedGm206Packet(struct Gm206Queue* q, const struct Gm206PacketSlot* slot, uint32_t fence)
{
    struct Gm206Fifo* f = q->fifo;
    if (load(f, fence) != slot->sequence) {
        return false;
    }
    unsigned get = load(f, f->userd + q->slot * 0x200 + 0x88);
    // Fewer than half the FIFO entries can be outstanding between observations.
    return get < ENT_COUNT && ((get - slot->end_put) & (ENT_COUNT - 1)) < ENT_COUNT / 2;
}
