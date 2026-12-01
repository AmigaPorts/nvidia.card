/* SPDX-License-Identifier: MPL-2.0 */
#include "gm206_gr.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

struct Device {
    uint32_t pmc, mailbox, source, argument, starts, method, writes;
    unsigned mmu_writes, pairs, delays, controls, gpcs, tpcs[2];
    uint32_t bank_map;
    bool busy, no_reply, corrupt;
    const uint8_t* table;
};

static uint32_t get32(const uint8_t* bytes)
{
    return bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static uint32_t readReg(void* context, uint32_t reg)
{
    struct Device* d = context;
    switch (reg) {
        case 0: return 0x126010a1;
        case 0x200: return d->pmc;
        case 0x100c80: return 0x208001;
        case 0x100cc4: return 0x11;
        case 0x100cc8: return 0x22;
        case 0x100ccc: return 0x33;
        case 0x400500: return 0x10003;
        case 0x40060c: return d->busy;
        case 0x400700: return 0;
        case 0x409100: return 0x40;
        case 0x41a100: return 0;
        case 0x409800: return d->corrupt ? UINT32_MAX : d->no_reply ? 0 : d->mailbox;
        case 0x409604: return d->gpcs;
        case 0x502608: return 0x40000 | d->tpcs[0];
        case 0x50a608: return 0x40000 | d->tpcs[1];
        case 0x100800: return 2;
        case 0x100804: return 4;
        case 0x12006c: return 2;
        case 0x408850:
        case 0x408958: return 0x108;
        default: assert(0); return UINT32_MAX;
    }
}

static void writeReg(void* context, uint32_t reg, uint32_t value)
{
    struct Device* d = context;
    ++d->writes;
    if (reg == 0x200) {
        assert(!((d->pmc ^ value) & ~0x1000u));
        d->pmc = value;
        return;
    }
    assert(d->pmc & 0x1000);
    if (d->mmu_writes < 7) {
        const uint32_t regs[] = {0x400500, 0x418880, 0x418890, 0x418894, 0x4188b4, 0x4188b8, 0x4188b0};
        const uint32_t vals[] = {2, 0x0001, 0, 0, 0x22, 0x33, 0x11};
        assert(reg == regs[d->mmu_writes] && value == vals[d->mmu_writes]);
        ++d->mmu_writes;
        return;
    }
    if (d->pairs < d->source) {
        assert(reg == get32(d->table + d->pairs * 8));
        assert(value == get32(d->table + d->pairs * 8 + 4));
        ++d->pairs;
        return;
    }
    switch (reg) {
        case 0x400500: assert(value == 0x10001 && d->controls == 6); break;
        case 0x503018: assert(value == 1); break;
        case 0x418980: d->bank_map = value; break;
        case 0x418984:
        case 0x418988:
        case 0x41898c: assert(!value); break;
        case 0x500910:
        case 0x508910: assert(value == (0x40000 | (d->tpcs[0] + d->tpcs[1]))); break;
        case 0x500914: assert((value & 255) == d->tpcs[0]); break;
        case 0x508914: assert((value & 255) == d->tpcs[1]); break;
        case 0x500918:
        case 0x508918:
        case 0x41bfd4:
            assert(value == (0x800000 + d->tpcs[0] + d->tpcs[1] - 1) / (d->tpcs[0] + d->tpcs[1]));
            break;
        case 0x4188ac: assert(value == 2); break;
        case 0x41833c: assert(value == 4); break;
        case 0x408850:
        case 0x408958: assert(value == 0x102); break;
        case 0x419ed8:
        case 0x419ee0:
        case 0x419ad0:
        case 0x419ad4: {
            const uint32_t regs[] = {0x419ed8, 0x419ee0, 0x419ee0, 0x419ad0, 0x419ad4, 0x419ad4};
            const uint32_t values[] = {0x01000001, 0xeecc, 0xbbdd, 0x02000003, 0xeecc, 0xbbdd};
            assert(d->controls < 6 && regs[d->controls] == reg && values[d->controls] == value);
            ++d->controls;
            break;
        }
        case 0x41a10c:
        case 0x40910c:
            assert(!value);
            break;
        case 0x41a100:
            assert(value == 2 && !d->starts);
            d->starts++;
            break;
        case 0x409130:
            assert(value == 2 && d->starts == 1);
            d->starts++;
            d->mailbox = 1;
            break;
        case 0x409800:
            assert(!value);
            d->mailbox = 0;
            break;
        case 0x409500: d->argument = value; break;
        case 0x409504: {
            const uint8_t methods[] = {0x21, 0x10, 0x16, 0x25};
            const uint32_t values[] = {0, 0x69000, 0x5200, 0x1800};
            assert(d->method < 4 && value == methods[d->method]);
            assert(d->argument == (d->method == 0 ? 0x7fffffffu : 0));
            d->mailbox = values[d->method++];
            break;
        }
        default: assert(0);
    }
}

static void delay(void* context, unsigned us)
{
    assert(us == 100);
    ((struct Device*)context)->delays++;
}

int main(int argc, char** argv)
{
    uint8_t table[] = {0x80, 0, 0x40, 0, 1, 2, 3, 4};
    struct Gm206Blob nonctx = {table, sizeof(table)};
    uint8_t* firmware = NULL;
    if (argc == 2) {
        FILE* file = fopen(argv[1], "rb");
        assert(file && !fseek(file, 0, SEEK_END));
        long length = ftell(file);
        assert(length > 0 && (unsigned long)length <= UINT32_MAX);
        rewind(file);
        firmware = malloc(length);
        assert(firmware && fread(firmware, 1, length, file) == (size_t)length);
        assert(fclose(file) == 0);
        nonctx = (struct Gm206Blob){firmware, length};
    }

    struct Device d = {.pmc = 0xc0012161, .table = nonctx.bytes, .source = nonctx.size / 8,
        .gpcs = 2, .tpcs = {4, 4}};
    const struct Gm206HdmiIo io = {{&d, 0x800000, readReg}, writeReg, &d, delay};
    struct Gm206Gr gr = {0};
    const unsigned char rom[] = {1, 0, 0, 1, 3, 0, 0, 2, 0xcc, 0xee, 0, 0, 0xdd, 0xbb, 0, 0};
    const struct Gm206GrConfig cfg = {.controls = 2, .values = 2};
    uint8_t bad[] = {0x80, 0, 0x40, 0, 1, 2, 3, 4, 0, 2, 0, 0, 0, 0, 0, 0};
    assert(!prepareGm206Gr(&gr, &io, &(struct Gm206Blob){bad, sizeof(bad)}, &cfg, rom));
    assert(!d.writes && !gr.powered);
    d.pmc |= 0x1000;
    assert(!prepareGm206Gr(&gr, &io, &nonctx, &cfg, rom) && !d.writes);
    d.pmc &= ~0x1000u;
    assert(prepareGm206Gr(&gr, &io, &nonctx, &cfg, rom) && gr.powered && d.pairs == d.source && d.controls == 6);
    assert(gr.gpcs == 2 && gr.total_tpcs == 8 && gr.row_offset == 1 && d.bank_map == 0x33221100);
    assert(startGm206GrContextControl(&gr, &io));
    assert(d.method == 4 && gr.context_bytes == 0x69000 && gr.zcull_bytes == 0x5200 && gr.perfmon_bytes == 0x1800);
    assert(!startGm206GrContextControl(&gr, &io));
    assert(powerDownGm206Gr(&gr, &io) && d.pmc == 0xc0012161 && !gr.powered && !gr.context_bytes);

    d.busy = true;
    d.pairs = d.mmu_writes = d.controls = 0;
    assert(!prepareGm206Gr(&gr, &io, &nonctx, &cfg, rom) && !gr.powered && d.delays == 20000 && !d.controls);
    d.busy = false;
    d.starts = d.pairs = d.mmu_writes = 0;
    d.tpcs[0] = 2;
    d.tpcs[1] = 4;
    d.no_reply = true;
    assert(prepareGm206Gr(&gr, &io, &nonctx, &cfg, rom));
    assert(gr.total_tpcs == 6 && gr.row_offset == 5);
    unsigned distribution[2] = {0};
    for (unsigned i = 0; i < gr.total_tpcs; ++i) {
        ++distribution[gr.tiles[i]];
    }
    assert(distribution[0] == 2 && distribution[1] == 4);
    assert(!startGm206GrContextControl(&gr, &io) && !gr.context_bytes && d.delays == 40000);
    assert(powerDownGm206Gr(&gr, &io));
    free(firmware);
    return 0;
}
