/* SPDX-License-Identifier: MPL-2.0 */
#include "gm206_ce.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { BAR0 = 0x810000, BAR1 = 0x800000, USERD = 0x1000, PRIVATE = BAR1 / 2, PIXELS = 0x10000 };
struct Gpu {
    uint32_t* regs;
    uint8_t* vram;
    uint32_t pdb;
    unsigned launches;
    bool fetch_only;
    bool block_reset;
    unsigned flush_busy_reads, sleeps;
};

static uint32_t rd(void* context, uint32_t n)
{
    struct Gpu* gpu = context;
    assert(!(n & 3) && n <= BAR0 - 4);
    if (n == 0x70000 && gpu->flush_busy_reads) {
        --gpu->flush_busy_reads;
        return 2;
    }
    return gpu->regs[n / 4];
}

static void wr(void* context, uint32_t n, uint32_t v)
{
    struct Gpu* gpu = context;
    assert(!(n & 3) && n <= BAR0 - 4);
    if (gpu->block_reset && n == 0x200) {
        return;
    }
    if (n == 0x259c || n == 0x2100) {
        gpu->regs[n / 4] &= ~v;
    } else {
        gpu->regs[n / 4] = v;
    }
}

// The BAR accessors exchange CPU words, while the copy engine accesses
// little-endian VRAM by byte. Keep those views consistent on both hosts.
static uint32_t load(void* context, uint32_t off)
{
    struct Gpu* gpu = context;
    assert(!(off & 3) && off <= BAR1 - 4);

    const uint8_t* bytes = gpu->vram + off;
    return bytes[0] | (uint32_t)bytes[1] << 8 | (uint32_t)bytes[2] << 16 | (uint32_t)bytes[3] << 24;
}

static void writeWord(struct Gpu* gpu, uint32_t off, uint32_t word)
{
    assert(!(off & 3) && off <= BAR1 - 4);

    uint8_t* bytes = gpu->vram + off;
    for (unsigned i = 0; i < 4; ++i) {
        bytes[i] = word >> (8 * i);
    }
}

static unsigned translateKind(struct Gpu* gpu, uint64_t va, unsigned kind)
{
    uint32_t ctrl = rd(gpu, 0x100c80);
    unsigned big = ctrl & 0x800 ? (gpu->pdb & 0x800 ? 16 : 17) : (ctrl & 1 ? 16 : 17);
    unsigned pde = (gpu->pdb & ~4095u) + 8 * (va >> (big + 10));
    uint32_t small = load(gpu, pde + 4);
    assert((small & 15) == 1);
    uint32_t pte = ((small & ~15u) << 8) + ((va >> 12) & ((1u << (big - 2)) - 1)) * 8;
    uint32_t valid = load(gpu, pte);
    assert((valid & 15) == 1 && load(gpu, pte + 4) == kind << 4);
    uint32_t off = ((valid & ~15u) << 8) | (va & 4095);
    assert(off < BAR1);
    return off;
}

static unsigned translate(struct Gpu* gpu, uint64_t va)
{
    return translateKind(gpu, va, GM206_PITCH);
}

static uint64_t address(const uint32_t* p)
{
    return ((uint64_t)p[0] << 32) | p[1];
}

static void consume(struct Gpu* gpu, unsigned put)
{
    unsigned slot = 0;
    uint32_t instance = (rd(gpu, 0x800000) & 0x0fffffffu) << 12;
    unsigned userd = load(gpu, instance + 8);
    assert(userd == USERD);
    assert(load(gpu, instance + 0xe8) == slot);
    assert((rd(gpu, 0x2254) & 0xfffff) == userd >> 12);
    assert(load(gpu, instance + 0x4c) == 9u << 16);
    assert(load(gpu, instance + 0x210) == 0);
    gpu->pdb = load(gpu, instance + 0x200);
    unsigned get = load(gpu, userd + 0x88);
    assert(put == ((get + 1) & 511));
    unsigned entry = translate(gpu, load(gpu, instance + 0x48) + get * 8);
    unsigned push = translate(gpu, load(gpu, entry));
    unsigned words = load(gpu, entry + 4) >> 10;
    assert(!(load(gpu, entry + 4) & 0x3ff));
    assert(words >= 17 && words <= 1024);
    writeWord(gpu, userd + 0x88, put);
    if (gpu->fetch_only) {
        return;
    }

    uint32_t cmd[1024];
    for (unsigned i = 0; i < words; ++i) {
        cmd[i] = load(gpu, push + i * 4);
    }

    assert(cmd[0] == 0x20018000 && cmd[1] == 0xb0b5 && cmd[2] == 0x20038090);
    unsigned fence = translate(gpu, address(cmd + 3));
    unsigned sequence = cmd[5];
    if (cmd[6] == 0x200281c1) {
        assert(words == 18 && cmd[9] == 0x20068102);
        assert(cmd[8] == 5 || cmd[8] == 0x10005 || cmd[8] == 0x30005);
        assert(cmd[16] == 0x200180c0 && cmd[17] == 0x78e);
        unsigned cpp = ((cmd[8] >> 16) & 3) + 1;
        uint64_t dst = address(cmd + 10);
        assert(cmd[13] >= cmd[14] * cpp);
        for (unsigned y = 0; y < cmd[15]; ++y) {
            for (unsigned x = 0; x < cmd[14] * cpp; ++x) {
                unsigned off = translate(gpu, dst + y * cmd[13] + x);
                gpu->vram[off] = (uint8_t)(cmd[7] >> (8 * (x % cpp)));
            }
        }
        writeWord(gpu, fence, sequence);
        ++gpu->launches;
        return;
    }
    for (unsigned i = 6; i < words; i += 11) {
        const uint32_t* p = cmd + i;
        assert(p[0] == 0x20088100 && p[9] == 0x200180c0);
        bool last = i + 11 == words;
        assert(p[10] == (last ? 0x38e : 0x386));
        uint64_t from = address(p + 1), to = address(p + 3);
        // Compare the actual row intervals, including between different rows.
        unsigned sy = 0, dy = 0;
        while (sy < p[8] && dy < p[8]) {
            uint64_t s = from + (uint64_t)sy * p[5];
            uint64_t d = to + (uint64_t)dy * p[6];
            if (s + p[7] <= d) {
                ++sy;
            } else {
                assert(d + p[7] <= s);
                ++dy;
            }
        }
        for (unsigned y = 0; y < p[8]; ++y) {
            for (unsigned x = 0; x < p[7]; ++x) {
                unsigned src = translate(gpu, from + y * p[5] + x);
                unsigned dst = translate(gpu, to + y * p[6] + x);
                gpu->vram[dst] = gpu->vram[src];
            }
        }
        if (last) {
            writeWord(gpu, fence, sequence);
        }
        gpu->launches++;
    }
}

static void store(void* context, uint32_t off, uint32_t v)
{
    struct Gpu* gpu = context;
    writeWord(gpu, off, v);
    if (off == USERD + 0x8c && rd(gpu, 0x800000) & 0x80000000u) {
        assert(!gpu->flush_busy_reads);
        consume(gpu, v);
    }
}

static void delay(void* context, unsigned us)
{
    struct Gpu* gpu = context;
    ++gpu->sleeps;
    assert(us == 100);
}

static void checkColumns(struct Gpu* gpu, struct Gm206Ce* ce, unsigned x1, unsigned x2, unsigned base2,
    unsigned pitch2, unsigned launches)
{
    struct Gm206Surface src = {PIXELS, 2048, 64, 30, 30, GM206_R5G6B5};
    struct Gm206Surface dst = {PIXELS + base2, 2048 - base2, pitch2, 30, 30, GM206_R5G6B5};
    struct Gm206Rect rect = {x1, 4, 9, 17};
    uint8_t* pixels = gpu->vram + PIXELS;
    uint8_t expected[2048];
    for (unsigned i = 0; i < sizeof(expected); ++i) {
        expected[i] = pixels[i] = i * 19 + (i >> 5);
    }
    for (unsigned row = 0; row < rect.height; ++row) {
        memcpy(expected + base2 + (row + 5) * pitch2 + x2 * 2,
            pixels + (row + rect.y) * src.pitch + x1 * 2, rect.width * 2);
    }
    unsigned previous = gpu->launches;
    assert(copyGm206Ce(ce, &src, &dst, rect, x2, 5) == GM206_COMPLETED);
    assert(gpu->launches - previous == launches);
    assert(!memcmp(expected, pixels, sizeof(expected)));
}

struct FencePoll {
    unsigned reads, fetches, delays;
    unsigned release_read, fetch_read;
};

static uint32_t delayedRead(void* context, uint32_t address)
{
    struct FencePoll* poll = context;
    if (address == USERD + 0x88) {
        return ++poll->fetches >= poll->fetch_read ? 6 : 5;
    }
    assert(address == PRIVATE);
    return ++poll->reads >= poll->release_read ? 91 : 90;
}

static void countDelay(void* context, unsigned us)
{
    struct FencePoll* poll = context;
    assert(us == 100);
    ++poll->delays;
}

static void checkFencePoll(unsigned release_read, unsigned fetch_read, unsigned delays)
{
    struct FencePoll poll = {.release_read = release_read, .fetch_read = fetch_read};
    struct Gm206Fifo fifo = {.userd = USERD, .memory.bar1 = {&poll, BAR1, delayedRead},
        .io.timer = &poll, .io.delay = countDelay};
    struct Gm206Queue queue = {.fifo = &fifo, .pending = true, .fence = PRIVATE, .put = 6, .sequence = 91};
    assert(drainGm206Queue(&queue));
    assert(!queue.pending && !queue.stalled && poll.delays == delays);
    assert(poll.reads == release_read + fetch_read - 1);
}

int main(void)
{
    checkFencePoll(1, 1, 0);   // Already complete.
    checkFencePoll(4, 3, 0);   // Fence becomes visible before GP_GET.
    checkFencePoll(17, 3, 2);  // A delayed job returns to the timer poll.

    struct Gpu gpu = {.regs = calloc(BAR0 / 4, 4), .vram = calloc(BAR1, 1)};
    assert(gpu.regs && gpu.vram);
    const struct Gm206HdmiIo io = {{&gpu, BAR0, rd}, wr, &gpu, delay};
    const struct Gm206Memory mem = {{&gpu, BAR1, load}, store};
    // Physical values recorded on the driver's R230 GTX 960.
    const uint32_t top[] = {0x8006183e, 0x80000003, 0x00400005, 0x90828c3e, 0x80000007, 0x001040ad,
        0x94a30e3e, 0x8000000b, 0x001050b5, 0x9c03aa3e, 0x8000000f, 0x001060dd};
    wr(&gpu, 0, 0x126010a1);
    wr(&gpu, 0x200, 0xc0012121);
    wr(&gpu, 0x204, 7);
    wr(&gpu, 0x2004, 3);
    wr(&gpu, 0x2390, 1);
    wr(&gpu, 0x2394, 0x6e);
    wr(&gpu, 0x2398, 0x10);
    wr(&gpu, 0x100c80, 0x208001);
    for (unsigned i = 0; i < sizeof(top) / sizeof(*top); ++i) {
        wr(&gpu, 0x22700 + i * 4, top[i]);
    }
    struct Gm206CeRoute route;
    assert(findGm206Ce(&io.registers, &route));
    assert(route.index == 0 && route.engine == 4 && route.runlist == 4 && route.pbdma == 2 && route.reset_bit == 6);

    struct Gm206Fifo fifo = {0};
    struct Gm206Ce ce = {0};
    wr(&gpu, 0x800800, 0x80000012); // A foreign channel blocks global USERD changes.
    assert(!openGm206Fifo(&fifo, &io, &mem, USERD));
    assert(!rd(&gpu, 0x2254));
    wr(&gpu, 0x800800, 0);
    assert(openGm206Fifo(&fifo, &io, &mem, USERD));
    struct Gm206VramRange drawable = {PIXELS, PRIVATE - PIXELS};
    struct Gm206VramRange owned = {PRIVATE, sizeGm206Ce(BAR1)};
    assert(!openGm206Ce(&ce, &fifo, &mem, drawable, drawable));
    assert(openGm206Ce(&ce, &fifo, &mem, owned, drawable));
    assert(translateKind(&gpu, GM206_COLOR_VA + PIXELS, GM206_BLOCK) == PIXELS);
    assert(translateKind(&gpu, GM206_Z16_VA + PIXELS, GM206_Z16) == PIXELS);
    assert(translateKind(&gpu, GM206_Z16_VA + PRIVATE - 1, GM206_Z16) == PRIVATE - 1);
    assert(!closeGm206Fifo(&fifo));
    assert(rd(&gpu, 0x2274) == 0x400001 && (rd(&gpu, 0x200) & 64));
    assert(!rd(&gpu, 0x800008));

    struct Gm206Surface surf = {PIXELS, drawable.size, 80, 37, 31, GM206_R5G6B5};
    uint8_t before[80 * 31], expected[sizeof(before)];
    uint8_t* pixels = gpu.vram + surf.address;
    for (unsigned i = 0; i < sizeof(before); ++i) {
        before[i] = i * 17 + (i >> 7);
    }
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            if (!dx && !dy) {
                continue;
            }
            struct Gm206Rect r = {2, 2, 31, 25};
            memcpy(pixels, before, sizeof(before));
            memcpy(expected, before, sizeof(before));
            for (int y = 0; y < r.height; ++y) {
                memcpy(expected + (y + r.y + dy) * 80 + (r.x + dx) * 2, before + (y + r.y) * 80 + r.x * 2,
                    r.width * 2);
            }
            assert(copyGm206Ce(&ce, &surf, &surf, r, r.x + dx, r.y + dy) == GM206_COMPLETED);
            assert(!memcmp(expected, pixels, sizeof(expected)));
        }
    }
    assert(gpu.launches == 17);
    unsigned sleeps = gpu.sleeps;
    for (unsigned i = 0; i < 513; ++i) {
        gpu.flush_busy_reads = i == 0 ? 17 : 3;
        assert(copyGm206Ce(&ce, &surf, &surf, (struct Gm206Rect){0, 0, 1, 1}, 25, 30) == GM206_COMPLETED);
        assert(gpu.sleeps == sleeps + 1);
    }
    assert(ce.queue.put == 10 && gpu.launches == 530);
    struct Gm206Surface large = {PIXELS, drawable.size, 4096, 1024, 600, GM206_A8R8G8B8};
    unsigned bytes = 600 * 4096;
    uint8_t* reference = malloc(bytes);
    assert(reference);
    for (unsigned i = 0; i < bytes; ++i) {
        reference[i] = pixels[i] = (i >> 15) + (i >> 7) + i * 17;
    }
    for (unsigned shift = 0; shift < 2; ++shift) {
        unsigned sy = shift, dy = 1 - sy;
        memmove(reference + dy * 4096, reference + sy * 4096, 599 * 4096);
        struct Gm206Rect r = {0, sy, 1024, 599};
        assert(copyGm206Ce(&ce, &large, &large, r, 0, dy) == GM206_COMPLETED);
        assert(!memcmp(reference, pixels, bytes));
    }
    free(reference);
    assert(gpu.launches == 542); // Six CE transfers per three-chunk scroll.
    assert(verifyGm206CeFill(&ce));
    for (unsigned cpp = 1; cpp <= 4; cpp *= 2) {
        struct Gm206Surface colored = {PIXELS, drawable.size, 80, 19, 31,
            cpp == 1 ? GM206_I8 : cpp == 2 ? GM206_R5G6B5 : GM206_A8R8G8B8};
        uint32_t pen = cpp == 2 ? 0x4ac3 : 0x839d45e1;
        memset(pixels, 0x17, sizeof(before));
        assert(fillGm206Ce(&ce, &colored, (struct Gm206Rect){3, 5, 11, 12}, pen) == GM206_COMPLETED);
        for (unsigned row = 0; row < 31; ++row) {
            for (unsigned x = 0; x < 80; ++x) {
                uint8_t want = 0x17;
                if (row >= 5 && row < 17 && x / cpp >= 3 && x / cpp < 14) {
                    want = (uint8_t)(pen >> (8 * (cpp - 1 - (x % cpp))));
                }
                assert(pixels[row * 80 + x] == want);
            }
        }
        assert(fillGm206Ce(&ce, &colored, (struct Gm206Rect){18, 30, 2, 1}, pen) == GM206_NOT_SUBMITTED);
        colored.address = PRIVATE;
        assert(fillGm206Ce(&ce, &colored, (struct Gm206Rect){0, 0, 1, 1}, pen) == GM206_NOT_SUBMITTED);
    }
    assert(gpu.launches == 548);

    // Non-word-aligned indexed spans must keep both row guards and
    // preserve overlapping source bytes even when scrolling down.
    struct Gm206Surface indexed = {PIXELS, drawable.size, 80, 63, 31, GM206_I8};
    memcpy(pixels, before, sizeof(before));
    memcpy(expected, before, sizeof(before));
    for (unsigned y = 0; y < 24; ++y) {
        memcpy(expected + (y + 3) * 80 + 7, before + (y + 2) * 80 + 1, 53);
    }
    assert(copyGm206Ce(&ce, &indexed, &indexed, (struct Gm206Rect){1, 2, 53, 24}, 7, 3) == GM206_COMPLETED);
    assert(!memcmp(expected, pixels, sizeof(expected)));
    assert(copyGm206Ce(&ce, &indexed, &surf, (struct Gm206Rect){1, 2, 8, 2}, 7, 3) == GM206_NOT_SUBMITTED);
    checkColumns(&gpu, &ce, 2, 11, 0, 64, 1); // Touching edges.
    checkColumns(&gpu, &ce, 18, 3, 0, 64, 1); // Right to left with a gap.
    checkColumns(&gpu, &ce, 11, 3, 0, 64, 2); // One shared column.
    checkColumns(&gpu, &ce, 2, 11, 16, 64, 1); // Shifted origin, disjoint rows.
    checkColumns(&gpu, &ce, 2, 11, 28, 64, 1); // Exactly touches the next row.
    checkColumns(&gpu, &ce, 2, 11, 30, 64, 2); // Shares a pixel with the next row.
    checkColumns(&gpu, &ce, 20, 1, 16, 64, 1); // Destination lies to the left.
    checkColumns(&gpu, &ce, 2, 11, 0, 60, 2); // Different row strides.
    gpu.fetch_only = true;
    assert(copyGm206Ce(&ce, &surf, &surf, (struct Gm206Rect){0, 0, 1, 1}, 1, 0) == GM206_IN_FLIGHT);
    assert(ce.queue.pending);
    assert(!drainGm206Queue(&ce.queue));
    assert(copyGm206Ce(&ce, &surf, &surf, (struct Gm206Rect){0, 0, 1, 1}, 1, 0) == GM206_IN_FLIGHT);
    gpu.block_reset = true;
    assert(!closeGm206Ce(&ce));
    assert(ce.queue.bound && !closeGm206Fifo(&fifo));
    gpu.block_reset = false;
    // Both channels have a fault. Recover only the CE instance's own record.
    gpu.regs[0x259c / 4] = (1u << 7) | (1u << 11);
    gpu.regs[0x2100 / 4] = 0x10000000;
    wr(&gpu, 0x2800 + 16 * 11, ce.queue.instance >> 12);
    wr(&gpu, 0x2800 + 16 * 7, (ce.queue.instance >> 12) + 1);
    assert(closeGm206Ce(&ce));
    assert(rd(&gpu, 0x200) == 0xc0012121 && rd(&gpu, 0x2274) == 0x400000);
    assert(rd(&gpu, 0x259c) == (1u << 7) && rd(&gpu, 0x2100) == 0x10000000);
    assert(!rd(&gpu, 0x2630) && !rd(&gpu, 0x800000));
    assert(closeGm206Fifo(&fifo) && !rd(&gpu, 0x2254));

    free(gpu.regs);
    free(gpu.vram);
    puts("GM206 CE route, VM translations, overlaps, GPFIFO wrap, fence and recovery passed.");
    return 0;
}
