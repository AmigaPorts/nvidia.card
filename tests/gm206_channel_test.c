/* SPDX-License-Identifier: MPL-2.0 */
#include "gm206_channel.h"
#include "display_mode.h"
#include <assert.h>
#include <string.h>

enum { APERTURE = 4 << 20 };
struct Device {
    uint32_t instance, push, limit, fetch, control, put, get, errors, selector;
    uint32_t wpr[4], dma, flushes, jumps, notifications, vram_writes, polls, batches;
    bool dirty, no_fetch, no_notify, no_flush, no_open, no_stop;
    uint32_t memory[APERTURE / 4];
};

static uint32_t readGpu(void* context, uint32_t address)
{
    struct Device* d = context;
    switch (address) {
        case 0: return 0x126000a1;
        case 0x22438:
        case 0x22450:
        case 0x22458:
        case 0x612004: return 1;
        case 0x11020c: return 256;
        case 0x21d38:
        case 0x21d70:
        case 0x21c14:
        case 0x6100ac: return 0;
        case 0x100cd4: return d->wpr[d->selector] | d->selector;
        case 0x070000: return d->no_flush ? 2 : 0;
        case 0x610010: return d->instance;
        case 0x610494: return d->push;
        case 0x610498: return d->limit;
        case 0x61049c: return d->fetch;
        case 0x610490: return d->control;
        case 0x61009c: return d->errors;
        case 0x640000: return d->put;
        case 0x640004: return d->get;
    }
    assert(0);
    return 0;
}

static uint32_t readVram(void* context, uint32_t address)
{
    struct Device* d = context;
    assert(address < APERTURE && !(address & 3));
    return d->memory[address / 4];
}

static void writeVram(void* context, uint32_t address, uint32_t value)
{
    struct Device* d = context;
    assert(address < APERTURE && !(address & 3));
    d->memory[address / 4] = value;
    d->vram_writes++;
    d->dirty = true;
}

static void writeGpu(void* context, uint32_t address, uint32_t value)
{
    struct Device* d = context;
    switch (address) {
        case 0x100cd4:
            assert(value < 4);
            d->selector = value;
            break;
        case 0x070000:
            assert(value == 1);
            d->dirty = false;
            d->flushes++;
            break;
        case 0x610010: d->instance = value; break;
        case 0x610494: d->push = value; break;
        case 0x610498: d->limit = value; break;
        case 0x61049c: d->fetch = value; break;
        case 0x610490:
            d->control = value;
            if (value == 0x01000013) {
                if (d->no_open) {
                    d->control |= 0x80000000;
                }
            } else if (d->no_stop && !(value & 0x13)) {
                d->control |= 0xe0000;
            } else if (!(value & 0x13)) {
                d->control &= ~0x801e0000u;
            }
            break;
        case 0x61009c:
            assert(value == 1);
            d->errors &= ~1u;
            break;
        case 0x6101f0:
            assert(value == 0x90000000);
            break;
        case 0x640000: {
            assert(!d->dirty);
            uint32_t push_base = (d->push & ~1u) << 8;
            if (!value && d->get) {
                assert(readVram(d, push_base + d->get) == 0x20000000);
                d->jumps++;
            } else if (value) {
                unsigned limit = value / 4;
                assert(value < 4096 && value > d->get);

                // Check the UPDATE payload against the real object's address
                // and RAMHT entry; a PUT alone must never complete it.
                uint32_t* stream = &d->memory[push_base / 4];
                assert(stream[limit - 7] == 0x40088 && stream[limit - 6] == 1);
                assert(stream[limit - 5] == 0x40084 && stream[limit - 4] == 0x80000000);
                assert(stream[limit - 3] == 0x80080 && !stream[limit - 2] && !stream[limit - 1]);

                uint32_t instance = (d->instance & ~0xfu) << 8;
                assert(readVram(d, instance + 8) == 1 && readVram(d, instance + 12) == 0x200001);
                uint32_t object = instance + 4096;
                assert(readVram(d, object) == 0x49);
                d->dma = readVram(d, object + 4) << 8;
                assert(!readVram(d, d->dma));
                if (!d->no_fetch && !d->no_notify) {
                    d->memory[d->dma / 4] = 0x0d040001;
                    d->notifications++;
                }
                d->batches++;
            }
            d->put = value;
            if (!d->no_fetch) {
                d->get = value;
            }
            break;
        }
        default: assert(0);
    }
}

static void delay(void* context, unsigned us)
{
    assert(us == 100 || us == 50);
    ((struct Device*)context)->polls++;
}

static bool openChannel(struct Device* d, struct Gm206Channel* ch, struct Gm206VramRange owned)
{
    struct Gm206HdmiIo io = {{d, 0x1000000, readGpu}, writeGpu, d, delay};
    struct NvidiaRegisters bar1 = {d, APERTURE, readVram};
    uint8_t instance[GM206_DISPLAY_INSTANCE_BYTES];
    return openGm206Channel(ch, &io, &bar1, writeVram, owned, instance, sizeof(instance));
}

static bool submit(struct Gm206Channel* ch)
{
    uint8_t packet[GM206_SOR_COMMAND_BYTES];
    assert(encodeGm206TmdsOutput(0, 0, 1, false, packet, sizeof(packet)));
    return submitGm206Channel(ch, packet, sizeof(packet), NULL, NULL, 0, 0, NULL, NULL);
}

static struct Device d;

static void resetDevice(void)
{
    memset(&d, 0, sizeof(d));
    d.instance = 1;
    d.control = 0x48000088;
    d.selector = 1;
    d.push = 0x11;
    d.limit = 0x22;
    d.fetch = 0x33;
}

int main(void)
{
    struct Gm206VramRange owned = {0, APERTURE * 2};
    struct Gm206Channel ch = {0};

    resetDevice();
    // WPR occupies [1 MiB, 2 MiB). Use the larger remaining extent.
    d.wpr[2] = 0x1000;
    d.wpr[3] = 0x1e00;
    assert(openChannel(&d, &ch, owned) && ch.owned && !ch.failed);
    assert(d.selector == 1 && ch.instance == 0x200000 && ch.push == 0x210000);
    assert(ch.dma_base == 0x220000 && ch.pixels == 0x221000 && ch.pixel_bytes + ch.pixels == APERTURE);
    assert(!openChannel(&d, &ch, owned));
    d.memory[(ch.dma_base + 512) / 4] = 0x1234abcd;
    for (unsigned i = 0; i < 250; i++) {
        assert(submit(&ch));
    }
    assert(d.jumps == 2 && d.notifications == 250 && d.batches == 250);
    assert(d.flushes == 253 && d.dma == ch.dma_base && d.put == d.get);
    assert(d.memory[(ch.dma_base + 512) / 4] == 0x1234abcd);
    assert(closeGm206Channel(&ch) && !ch.owned && closeGm206Channel(&ch));
    assert(d.instance == 1 && d.push == 0x11 && d.limit == 0x22 && d.fetch == 0x33);

    resetDevice();
    d.control |= 2;
    assert(!openChannel(&d, &ch, owned) && !d.vram_writes);
    d.control &= ~2u;
    assert(!openChannel(&d, &ch, (struct Gm206VramRange){0x40000, 0x20000}) && !d.vram_writes);
    assert(!openChannel(&d, &ch, (struct Gm206VramRange){UINT64_MAX, 8}) && !d.vram_writes);
    d.wpr[2] = 0x800;
    d.wpr[3] = 0x3e00;
    assert(!openChannel(&d, &ch, (struct Gm206VramRange){0x80000, 0x100000}) && !d.vram_writes);
    assert(openChannel(&d, &ch, owned) && ch.instance == 0x40000 && ch.pixel_bytes + ch.pixels == 0x80000);

    assert(!submitGm206Channel(&ch, NULL, 3, NULL, NULL, 0, 0, NULL, NULL) && !ch.failed);
    d.no_notify = true;
    assert(!submit(&ch) && d.put == d.get && ch.failed && ch.owned);
    unsigned batches = d.batches;
    assert(!submit(&ch) && d.batches == batches);
    d.no_stop = true;
    assert(!closeGm206Channel(&ch) && ch.owned && d.instance != 1);
    d.no_stop = false;
    assert(closeGm206Channel(&ch) && !ch.owned);

    resetDevice();
    d.no_open = true;
    d.no_stop = true;
    assert(!openChannel(&d, &ch, owned) && ch.owned && ch.failed);
    d.no_stop = false;
    assert(closeGm206Channel(&ch) && !ch.owned);

    resetDevice();
    d.no_flush = true;
    assert(!openChannel(&d, &ch, owned) && !ch.owned && d.instance == 1);
    d.no_flush = false;
    assert(openChannel(&d, &ch, owned));
    d.errors = 1;
    assert(!submit(&ch) && !d.batches && ch.failed && ch.owned);
    assert(closeGm206Channel(&ch) && !d.errors);
    return 0;
}
