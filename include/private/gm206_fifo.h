/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "gm206_vm.h"

// The exclusive PCI owner serializes all PFIFO operations. A single shared
// USERD page has eight channel slots and is kept until the last close.
struct Gm206Fifo {
    struct Gm206HdmiIo io;
    struct Gm206Memory memory;
    uint32_t userd, original_userd;
    unsigned slots, runlists, pbdmas;
    bool owned;
};

enum {
    GM206_CE_PUSH_PAGES = 1,
    GM206_CE_PACKET_SLOTS = 4,
    GM206_UPLOAD_SLOTS = 8,
    GM206_GR_PUSH_PAGES = 2,
    GM206_GR_PUSH_WORDS = GM206_GR_PUSH_PAGES * 4096 / 4
};

struct Gm206Queue {
    struct Gm206Fifo* fifo;
    uint32_t instance, runlist_page, entries, push, fence;
    uint64_t entries_va, push_va, fence_va;
    unsigned slot, runlist, pbdma, put;
    unsigned gr_engines;
    uint32_t format_before, timeout_before, pmc_bit, pmc_restore, sequence;
    bool bound, stalled, pending;
    unsigned uploaded_words;
    uint32_t push_shadow[GM206_GR_PUSH_WORDS];
};

enum Gm206Submit {
    GM206_NOT_SUBMITTED,
    GM206_COMPLETED,
    GM206_IN_FLIGHT
};

// BAR1 must be an identity aperture. The caller must exclusively own the
// physical allocations. The instance, runlist and GPFIFO entries each use
// one page, followed by the command pages and a separate semaphore page.
// Map the entries, commands and semaphore at entries_va, outside drawable VRAM.
bool openGm206Fifo(struct Gm206Fifo* fifo, const struct Gm206HdmiIo* io,
    const struct Gm206Memory* memory, uint32_t userd);
bool openGm206Queue(struct Gm206Queue* queue, struct Gm206Fifo* fifo, const struct Gm206Vm* vm,
    uint32_t pages, uint64_t entries_va, unsigned runlist, unsigned pbdma, unsigned reset_bit, uint64_t gr_context_va);

// Commands must terminate by releasing this nonzero sequence at fence_va.
// On a timeout the initial transfer may still be executing. Keep it and its
// memory pinned. Never retry a partially executed overlapping copy in software.
enum Gm206Submit submitGm206Queue(struct Gm206Queue* queue, const uint32_t* words,
    unsigned count, uint32_t sequence);
uint32_t nextGm206Sequence(const struct Gm206Queue* queue);
bool drainGm206Queue(struct Gm206Queue* queue);
bool closeGm206Queue(struct Gm206Queue* queue);
// Restricted to one independently resettable CE on a dedicated runlist.
bool abortGm206CopyQueue(struct Gm206Queue* queue, unsigned engine);
// GR has exclusive use of its runlist and can have a copy engine sharing it.
bool abortGm206GrQueue(struct Gm206Queue* queue);
bool closeGm206Fifo(struct Gm206Fifo* fifo);

struct Gm206PacketSlot {
    uint32_t shadow[GM206_GR_PUSH_WORDS];
    unsigned uploaded, end_put;
    uint32_t sequence;
};

bool enqueueGm206Packet(struct Gm206Queue* q, struct Gm206PacketSlot* slot, uint32_t physical,
    uint64_t virtual_address, uint32_t fence, const uint32_t* words, unsigned count, uint32_t sequence);
bool enqueueGm206UploadPacket(struct Gm206Queue* q, struct Gm206PacketSlot* slot, unsigned index,
    const uint32_t* words, unsigned count, uint32_t sequence);
// The slot owns count little-endian words in mapped, cache-prepared system RAM
// until both the release and GP_GET confirm retirement or the channel is reset.
bool enqueueGm206MappedPacket(struct Gm206Queue* q, struct Gm206PacketSlot* slot, uint64_t virtual_address,
    uint32_t fence, unsigned count, uint32_t sequence);
bool completedGm206Packet(struct Gm206Queue* q, const struct Gm206PacketSlot* slot, uint32_t fence);
