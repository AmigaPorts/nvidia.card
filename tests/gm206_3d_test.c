/* SPDX-License-Identifier: MPL-2.0 */
#include "gm206_3d.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void writeProgram(void* context, uint32_t offset, uint32_t word)
{
    uint32_t* memory = context;
    assert(!(offset & 3) && offset < 768);
    memory[offset / 4] = word;
}

static void testTriangles(void)
{
    const uint64_t programs = UINT64_C(0x110000000);
    const uint64_t vertices = UINT64_C(0x1ffffffc0);
    const uint64_t fence = UINT64_C(0x310000000);
    const struct Gm206Surface surface = {UINT64_C(0x280000000), 4096, 128, 64, 32, GM206_R5G6B5};
    const struct Gm206Rect rect = {2, 3, 35, 18};
    const uint32_t viewport[] = {0x42000000, 0xc1800000, 0x3f000000, 0x42000000, 0x41800000, 0x3f000000};
    uint32_t storage[768 / 4], packet[256];
    struct Gm206Memory mem = { .bar1 = { .context = storage, .size = sizeof(storage) }, .write32 = writeProgram };

    memset(storage, 0xab, sizeof(storage));
    assert(!uploadGm206ClipPrograms(&mem, 512));
    for (size_t i = 0; i < sizeof(storage) / sizeof(*storage); ++i) {
        assert(storage[i] == 0xabababab);
    }

    assert(uploadGm206ClipPrograms(&mem, 256));
    memset(packet, 0xab, sizeof(packet));
    size_t count = encodeGm206Triangles(&surface, rect, viewport, programs, vertices, 6, fence, 17, packet, 256);
    assert(count > 0 && count < 256 && packet[count] == 0xabababab);

    unsigned stages = 0;
    bool format = false, fetched = false, limit = false, begin = false, draw = false, end = false, report = false;
    for (size_t i = 0; i < count;) {
        uint32_t header = packet[i++];
        unsigned address = (header & 0x1fff) * 4;
        unsigned n = (header >> 16) & 0x1fff;
        const uint32_t* data = &packet[i];
        assert(header >> 29 == 1 && !(header & 0xe000) && n && n <= count - i);

        switch (address) {
            case 0x0a00:
                assert(n >= 6 && !memcmp(data, viewport, sizeof(viewport)));
                break;
            case 0x1608:
                assert(n == 2 && (((uint64_t)data[0] << 32) | data[1]) == programs);
                break;
            case 0x1160:
                // Stream zero holds four floats at offset 0 and four UNORM8s at offset 16.
                assert(n == 2 && data[0] == 0x38200000 && data[1] == 0x11400800);
                format = true;
                break;
            case 0x2040:
            case 0x2140: {
                unsigned stage = address == 0x2040 ? 1 : 5;
                assert(n == 4 && data[0] == ((stage << 4) | 1) && data[3] == 8);
                uint32_t start = data[1];
                assert(start <= 512 - 80 - 8 && (start + 80) % 128 == 0);
                const uint32_t* shader = &storage[(256 + start) / 4];
                assert(shader[0] == (stage == 1 ? 0x02000461 : 0x00001462));
                assert(shader[20] == 0xe4200701 && shader[21] == (stage == 1 ? 0x002b8400 : 0x005c0401));
                assert(shader[-1] == 0xabababab);
                stages |= 1u << stage;
                break;
            }
            case 0x1c00:
                assert(n == 3 && data[0] == (0x1000 | 20));
                assert((((uint64_t)data[1] << 32) | data[2]) == vertices);
                fetched = true;
                break;
            case 0x1f00:
                assert(n == 2 && (((uint64_t)data[0] << 32) | data[1]) == vertices + 6 * 20 - 1);
                limit = true;
                break;
            case 0x1618:
                assert(stages == (2 | 32) && format && fetched && limit && n == 1 && data[0] == 4);
                begin = true;
                break;
            case 0x0d74:
                assert(begin && n == 2 && data[0] == 0 && data[1] == 6);
                draw = true;
                break;
            case 0x1614:
                assert(draw && n == 1 && data[0] == 0);
                end = true;
                break;
            case 0x1b00:
                assert(end && n == 4 && (((uint64_t)data[0] << 32) | data[1]) == fence);
                assert(data[2] == 17 && i + n == count);
                report = true;
                break;
        }
        i += n;
    }
    assert(report);

    packet[0] = 123;
    assert(!encodeGm206Triangles(&surface, rect, viewport, programs, vertices, 6, fence, 17, packet, count - 1));
    assert(!encodeGm206Triangles(&surface, rect, viewport, programs, vertices, 4, fence, 17, packet, 256));
    assert(packet[0] == 123);
}

int main(void)
{
    struct Gm206Surface s = {UINT64_C(0x100100000), 4096, 128, 32, 32, GM206_A8R8G8B8};
    struct Gm206Rect r = {3, 5, 6, 9};
    uint32_t color[4] = {0x3f800000,0,0x3f800000,0x3f800000};
    uint32_t packet[64];
    memset(packet, 0xab, sizeof(packet));
    size_t count = encodeGm206GrClear(&s, r, color, s.address + 4096, 17, packet, 64);
    assert(count > 8 && packet[count] == 0xabababab && packet[1] == 0xb197);
    unsigned target = 0, clear_rect = 0, clear = 0, reports = 0;
    for (size_t i = 0; i < count;) {
        uint32_t header = packet[i++];
        assert((header >> 29) == 1 && (header & 0xe000) == 0);
        unsigned address = (header & 0x1fff) * 4;
        unsigned n = (header >> 16) & 0x1fff;
        assert(n && n <= count - i);
        if (address == 0x800) {
            assert(n == 9 && packet[i] == 1 && packet[i + 1] == 0x100000 && packet[i + 2] == 128);
            assert(packet[i + 3] == 32 && packet[i + 4] == 0xcf && packet[i + 5] == 0x1000);
            ++target;
        } else if (address == 0xd6c) {
            assert(n == 2 && packet[i] == 0x00090003 && packet[i+1] == 0x000e0005);
            ++clear_rect;
        } else if (address == 0x19d0) {
            assert(target && clear_rect && n == 1 && packet[i] == 0x3c);
            ++clear;
        } else if (address == 0x1b00) {
            assert(clear && n == 4 && packet[i] == 1 && packet[i + 1] == 0x101000);
            assert(packet[i + 2] == 17 && packet[i + 3] == 0x1000f010 && i+n == count);
            ++reports;
        }
        i += n;
    }
    assert(target == 1 && clear_rect == 1 && clear == 1 && reports == 1);
    packet[0] = 123;
    assert(!encodeGm206GrClear(&s, r, color, s.address + 4096, 1, packet, count-1) && packet[0] == 123);
    assert(!encodeGm206GrClear(&s, r, color, s.address + 16, 1, packet, 64));
    r.x = 28;
    assert(!encodeGm206GrClear(&s, r, color, s.address + 4096, 1, packet, 64));
    testTriangles();
    puts("GM206 B197 clear, triangle fetch, shader placement and completion packets passed.");
}
