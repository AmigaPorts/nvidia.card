/* SPDX-License-Identifier: MPL-2.0 */
#include "gm206_3d.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { Entries = 0x1000, Reports = 0x2000, Packets = 0x4000, Slots = 4 };
static uint32_t vram[(Packets + Slots * 8192) / 4];
static struct Gm206PacketSlot slots[Slots];

static uint32_t readVram(void* memory, uint32_t offset)
{
    assert(!(offset & 3) && offset < sizeof(vram));
    return ((uint32_t*)memory)[offset / 4];
}

static void writeVram(void* memory, uint32_t offset, uint32_t value)
{
    assert(!(offset & 3) && offset < sizeof(vram));
    ((uint32_t*)memory)[offset / 4] = value;
}

static uint32_t readFlush(void* failure, uint32_t address)
{
    assert(address == 0x70000);
    return *(bool*)failure ? UINT32_MAX : 0;
}

static void triggerFlush(void* context, uint32_t address, uint32_t value)
{
    (void)context;
    assert(address == 0x70000 && value == 1);
}

int main(void)
{
    bool failure = false;
    struct Gm206Fifo fifo = {
        .io = {.registers = {.context = &failure, .read32 = readFlush}, .write32 = triggerFlush},
        .memory = {{vram, sizeof(vram), readVram}, writeVram}
    };
    struct Gm206Queue queue = {
        .fifo = &fifo, .bound = true, .gr_engines = 1, .entries = Entries,
        .fence = Reports, .put = 510, .sequence = UINT32_MAX - 2
    };

    for (unsigned group = 0; group < 260; ++group) {
        unsigned start = queue.put;
        vram[0x88 / 4] = start;

        for (unsigned i = 0; i < Slots; ++i) {
            unsigned packet = Packets + i * 8192;
            uint64_t address = UINT64_C(0x100000000) + packet;
            unsigned report = Reports + 16 * (i + 1);
            uint32_t words[2] = {group, nextGm206Sequence(&queue)};
            assert(words[1] && enqueueGm206Packet(&queue, &slots[i], packet, address, report, words, 2, words[1]));
        }

        for (unsigned i = 0; i < Slots; ++i) {
            unsigned report = Reports + (i + 1) * 16;
            unsigned packet = Packets + i * 8192;
            unsigned entry = (start + i) % 512;
            assert(vram[Entries / 4 + 2 * entry] == packet);
            assert(vram[Entries / 4 + 2 * entry + 1] == (1 | (2 << 10)));
            assert(vram[packet / 4] == group && vram[packet / 4 + 1] == slots[i].sequence);

            // The final report and consumption of the FIFO entry are both required.
            vram[report / 4] = slots[i].sequence;
            assert(!completedGm206Packet(&queue, &slots[i], report));
            vram[report / 4] = 0;
            vram[0x88 / 4] = (entry + 1) % 512;
            assert(!completedGm206Packet(&queue, &slots[i], report));
            vram[report / 4] = slots[i].sequence;
            assert(completedGm206Packet(&queue, &slots[i], report));
        }
    }

    // A failed BAR flush cannot publish the doorbell or consume the ticket.
    unsigned previous = queue.put;
    uint32_t seq = nextGm206Sequence(&queue);
    failure = true;
    assert(!enqueueGm206Packet(&queue, slots, Packets, Packets, Reports + 16, &seq, 1, seq));
    assert(queue.put == previous && vram[0x8c / 4] == previous && nextGm206Sequence(&queue) == seq);

    uint32_t words[8] = {0}, legacy[8] = {0};
    struct Gm206DrawBatch batch = {.words = words, .capacity = 8, .used = 1, .fence = Reports, .sequence = 123};
    struct Gm206DrawBatch sync = batch;
    sync.words = legacy;
    assert(finishQueuedGm206DrawBatch(&batch) == 6 && finishGm206DrawBatch(&sync) == 8);
    assert(legacy[1] == 0x20010044 && words[1] == 0x200406c0 && words[5] == 0x1000f010);
    assert(!memcmp(words + 1, legacy + 3, 5 * sizeof(*words)));
    puts("GM206 overlapping packet storage, FIFO and sequence wrap, and end-of-pipeline reports passed.");
}
