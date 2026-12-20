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
                assert(n == 3 && data[0] == 0x38200000 && data[1] == 0x11400800 && data[2] == 0x38200040);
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
                assert(shader[20] == (stage == 1 ? 0xe4200701 : 0xe5e0070f));
                assert(shader[21] == (stage == 1 ? 0x002b8400 : 0x005c0401));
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

static bool findWord(const uint32_t* packet, size_t count, unsigned sub, unsigned address, uint32_t expected)
{
    for (size_t i = 0; i < count;) {
        uint32_t header = packet[i++];
        unsigned first = (header & 0x1fff) * 4;
        unsigned n = (header >> 16) & 0x1fff;
        assert(header >> 29 == 1 && n <= count - i && n);
        if (((header >> 13) & 7) == sub && address >= first && address < first + n * 4) {
            return packet[i + (address - first) / 4] == expected;
        }
        i += n;
    }
    return false;
}

static void testPolygonFacing(void)
{
    const struct Gm206Surface s = {0x400000, 256 * 32, 256, 64, 32, GM206_A8R8G8B8};
    const struct Gm206Rect rect = {0, 0, 64, 32};
    const uint32_t viewport[6] = {0};
    const uint32_t binding[] = {0x20010582, 0};
    const unsigned modes[] = {0, 0x404, 0x405, 0x408};
    uint32_t packet[256];
    struct Gm206GrState state = {
        .program_binding = binding, .program_words = 2, .program_stride = 16, .channels = 15, .raster_face = true
    };
    for (unsigned primitive = 0; primitive <= 6; ++primitive) {
        state.primitive = primitive;
        for (unsigned winding = 0x900; winding <= 0x901; ++winding) {
            state.front_face = winding;
            for (unsigned i = 0; i < sizeof(modes) / sizeof(*modes); ++i) {
                state.cull_face = modes[i];
                size_t n = encodeGm206TiledTriangles(&s, rect, &state, viewport, 0x100000, 0x101000, 6, 0x1000, 1, packet, 256);
                assert(n && findWord(packet, n, 0, 0x1918, modes[i] != 0));
                assert(findWord(packet, n, 0, 0x191c, winding));
                assert(!modes[i] || findWord(packet, n, 0, 0x1920, modes[i]));
            }
        }
    }
    state.cull_face = 0x407;
    assert(!encodeGm206TiledTriangles(&s, rect, &state, viewport, 0x100000, 0x101000, 6, 0x1000, 1, packet, 256));
    state.raster_face = false;
    size_t n = encodeGm206TiledTriangles(&s, rect, &state, viewport, 0x100000, 0x101000, 6, 0x1000, 1, packet, 256);
    assert(n && findWord(packet, n, 0, 0x1918, 0));

    for (unsigned legacy = 0x900; legacy <= 0x901; ++legacy) {
        uint32_t words[512];
        struct Gm206DrawBatch batch = {.words = words, .capacity = 512, .fence = 0x1000,
            .sequence = 2, .legacy_front_face = legacy};
        state.raster_face = true;
        state.front_face = legacy ^ 1;
        state.cull_face = 0x405;
        assert(appendGm206Draw(&batch, &s, rect, &state, viewport, 0x100000, 0x101000, 6));
        size_t first = batch.used;
        // Invalid following members cannot advance or alter the pending restore.
        state.raster_face = false;
        assert(!appendGm206Draw(&batch, &s, rect, &state, viewport, 0x100000, 0x101003, 6));
        assert(batch.used == first && batch.raster_active);
        assert(appendGm206Draw(&batch, &s, rect, &state, viewport, 0x100000, 0x101000, 6));
        assert(words[first] == 0x20020646 && !words[first+1] && words[first+2] == legacy);
        assert(!batch.raster_active && batch.legacy_front_face == legacy);

        for (unsigned async = 0; async <= 1; ++async) {
            batch.used = 0;
            batch.sealed = false;
            state.raster_face = true;
            assert(appendGm206Draw(&batch, &s, rect, &state, viewport, 0x100000, 0x101000, 6));
            size_t end = batch.used;
            batch.capacity = end + (async ? 5 : 7) + 2;
            assert(!(async ? finishQueuedGm206DrawBatch(&batch) : finishGm206DrawBatch(&batch)));
            assert(batch.used == end && batch.raster_active && !batch.sealed);
            batch.capacity = 512;
            assert(async ? finishQueuedGm206DrawBatch(&batch) : finishGm206DrawBatch(&batch));
            assert(words[end] == 0x20020646 && !words[end+1] && words[end+2] == legacy);
            assert(batch.sealed && !batch.raster_active);
        }
    }
}

static void testPackedStencil(void)
{
    const struct Gm206Surface s = {0x20000, 256 * 32, 256, 64, 32, GM206_A8R8G8B8};
    const struct Gm206Rect rect = {2, 1, 41, 28};
    const uint32_t color[4] = {0};
    const uint32_t viewport[6] = {0};
    uint32_t words[256];
    struct Gm206GrState state = {
        .depth = 0x30000, .depth_pitch = 256, .depth_bits = 24, .stencil_value = 0xa5,
        .stencil = {{0x204, 0x1e02, 0x8508, 0x1e01, 7, 0xa7, 0x0f},
                    {0x202, 0x150a, 0, 0x8507, 2, 0x15, 0xf0}},
        .front_face = 0x900, .clear_stencil = true,
    };

    size_t n = encodeGm206TiledClear(&s, rect, &state, color, 0x1000, 1, words, 256);
    assert(n && findWord(words, n, 0, 0xfe8, 0x14) && findWord(words, n, 0, 0x1228, 64));
    assert(findWord(words, n, 0, 0x111c, 0) && findWord(words, n, 0, 0x0da0, 0xa5));
    assert(findWord(words, n, 0, 0x139c, 0x0f) && findWord(words, n, 0, 0x0f58, 0x0f));
    assert(findWord(words, n, 0, 0x10f8, 0x11) && findWord(words, n, 0, 0x19d0, 2));
    state.clear_depth = true;
    state.channels = 3;
    n = encodeGm206TiledClear(&s, rect, &state, color, 0x1000, 2, words, 256);
    assert(findWord(words, n, 0, 0x19d0, 15));

    // A queued clear emits the same surface, scissor, component, depth and
    // stencil methods, followed directly by the ordered completion report.
    uint32_t queued[256];
    struct Gm206DrawBatch batch = {.words = queued, .capacity = 256, .fence = 0x1000, .sequence = 2};
    for (unsigned channels = 0; channels < 16; ++channels) {
        for (unsigned planes = 0; planes < 4; ++planes) {
            state.channels = channels;
            state.clear_depth = planes & 1;
            state.clear_stencil = planes & 2;
            batch.used = 0;
            batch.sealed = false;
            memset(queued, 0xa5, sizeof(queued));
            n = encodeGm206TiledClear(&s, rect, &state, color, batch.fence, batch.sequence, words, 256);
            assert(n > 7 && appendGm206Clear(&batch, &s, rect, &state, color));
            assert(batch.used == n - 7 && !memcmp(queued, words, batch.used * sizeof(*words)));
            assert(finishQueuedGm206DrawBatch(&batch) == n - 2);
            assert(!memcmp(queued + n - 7, words + n - 5, 5 * sizeof(*words)));
            assert(queued[n - 2] == 0xa5a5a5a5);
            assert(!appendGm206Clear(&batch, &s, rect, &state, color));

            batch.sealed = false;
            batch.used = 0;
            batch.capacity = n - 8;
            memset(queued, 0xa5, sizeof(queued));
            assert(!appendGm206Clear(&batch, &s, rect, &state, color));
            assert(!batch.used && queued[0] == 0xa5a5a5a5);
            batch.capacity = 256;
        }
    }

    state.clear_depth = state.clear_stencil = false;
    state.stencil_test = true;
    n = encodeGm206TiledTriangles(&s, rect, &state, viewport, 0x100000, 0x101000, 3, 0x1000, 3, words, 256);
    assert(n && findWord(words, n, 0, 0x191c, 0x900) && findWord(words, n, 0, 0x1380, 1));
    assert(findWord(words, n, 0, 0x1384, 0x1e02) && findWord(words, n, 0, 0x1388, 0x8508));
    assert(findWord(words, n, 0, 0x138c, 0x1e01) && findWord(words, n, 0, 0x1390, 0x204));
    assert(findWord(words, n, 0, 0x1394, 7) && findWord(words, n, 0, 0x1398, 0xa7));
    assert(findWord(words, n, 0, 0x1594, 1) && findWord(words, n, 0, 0x1598, 0x150a));
    assert(findWord(words, n, 0, 0x159c, 0) && findWord(words, n, 0, 0x15a0, 0x8507));
    assert(findWord(words, n, 0, 0x15a4, 0x202) && findWord(words, n, 0, 0x0f54, 2));
    assert(findWord(words, n, 0, 0x0f58, 0xf0) && findWord(words, n, 0, 0x0f5c, 0x15));
    assert(!encodeGm206TiledTriangles(&s, rect, &state, viewport, 0x100000, 0x101000, 3, 0x1000, 3, words, n - 1));

    state.stencil[1].fail = 0xdead;
    assert(!encodeGm206TiledTriangles(&s, rect, &state, viewport, 0x100000, 0x101000, 3, 0x1000, 3, words, 256));
    state.stencil_test = false;
    n = encodeGm206TiledTriangles(&s, rect, &state, viewport, 0x100000, 0x101000, 3, 0x1000, 4, words, 256);
    assert(findWord(words, n, 0, 0x1380, 0));
    state.depth_pitch = 192;
    assert(!encodeGm206TiledClear(&s, rect, &state, color, 0x1000, 5, words, 256));
    state.depth_pitch = 256;
    state.depth_bits = 32;
    state.clear_stencil = true;
    assert(!encodeGm206TiledClear(&s, rect, &state, color, 0x1000, 5, words, 256));
}

static void testTiled(void)
{
    const struct Gm206Surface linear = {0x10000, 256 * 39, 256, 101, 39, GM206_R5G6B5};
    struct Gm206Surface tiled = {0x20000, 256 * 40, 256, 101, 39, GM206_R5G6B5};
    uint32_t packet[256];
    for (unsigned store = 0; store < 2; ++store) {
        size_t n = encodeGm206ColorTransfer(&linear, &tiled, store, 0x1000, 7, packet, 256);
        unsigned tile = store ? 0x728 : 0x70c;
        assert(n && findWord(packet, n, 4, tile, 0x1000) && findWord(packet, n, 4, tile + 4, 256));
        assert(findWord(packet, n, 4, tile + 8, 40) && findWord(packet, n, 4, 0x418, 202));
        assert(findWord(packet, n, 4, 0x41c, 39) && findWord(packet, n, 4, 0x300, store ? 0x30e : 0x28e));
        assert(findWord(packet, n, 4, 0x404, store ? tiled.address : linear.address));
        assert(findWord(packet, n, 4, 0x40c, store ? linear.address : tiled.address));
    }
    const struct Gm206Rect rect = {3, 5, 6, 9};
    struct Gm206Surface short_pitch = linear;
    short_pitch.width = 16;
    short_pitch.pitch = 32;
    short_pitch.bytes = short_pitch.pitch * short_pitch.height;
    const uint32_t short_color[4] = {0};
    assert(!encodeGm206GrClear(&short_pitch, (struct Gm206Rect){0,0,1,1}, short_color, 0x1000, 7, packet, 256));

    struct Gm206GrState state = {.depth = 0x30000, .depth_pitch = 256, .depth_bits = 16,
        .channels = 5, .clear_depth = true, .depth_value = 0x3f800000,
        .depth_func = 0x203, .depth_write = true, .alpha_func = 0x204,
        .blend = true, .src_rgb = 0x302, .dst_rgb = 0x303, .src_alpha = 1, .dst_alpha = 0,
        .equation_rgb = 0x8006, .equation_alpha = 0x8006, .alpha_ref = 0x3f000000};
    const uint32_t color[] = {0, 0x3f800000, 0, 0};
    size_t n = encodeGm206TiledClear(&tiled, rect, &state, color, 0x1000, 8, packet, 256);
    assert(n && findWord(packet, n, 0, 0x808, 128) && findWord(packet, n, 0, 0x814, 0));
    assert(findWord(packet, n, 0, 0xff4, 101u << 16) && findWord(packet, n, 0, 0x19e0, 0));
    assert(findWord(packet, n, 0, 0xfe4, 0x30000) && findWord(packet, n, 0, 0xfe8, 0x13));
    assert(findWord(packet, n, 0, 0x1228, 128) && findWord(packet, n, 0, 0x1230, 1));
    assert(findWord(packet, n, 0, 0xd90, 0x3f800000) && findWord(packet, n, 0, 0x19d0, 0x15));
    state.depth_bits = 32;
    state.depth_pitch = 448;
    const uint32_t view[6] = {0};
    n = encodeGm206TiledTriangles(&tiled, rect, &state, view, 0x100000, 0x101000, 3, 0x1000, 9, packet, 256);
    assert(findWord(packet, n, 0, 0x808, 128) && findWord(packet, n, 0, 0x1228, 112));
    assert(findWord(packet, n, 0, 0xfe8, 0x0a) && findWord(packet, n, 0, 0x19e0, 0));
    assert(n && findWord(packet, n, 0, 0x12cc, 1) && findWord(packet, n, 0, 0x12e8, 1));
    assert(findWord(packet, n, 0, 0x130c, 0x203) && findWord(packet, n, 0, 0x1314, 0x204));
    assert(findWord(packet, n, 0, 0x1344, 0x4302) && findWord(packet, n, 0, 0x1348, 0x4303));
    assert(findWord(packet, n, 0, 0x1a00, 0x101));
    state.depth = tiled.address;
    assert(!encodeGm206TiledClear(&tiled, rect, &state, color, 0x1000, 8, packet, 256));
    tiled.bytes--;
    assert(!encodeGm206ColorTransfer(&linear, &tiled, true, 0x1000, 7, packet, 256));

    // The last mip levels can start between GPU page boundaries, on any GOB.
    struct Gm206Surface small = {0x40000, 256, 64, 4, 4, GM206_A8R8G8B8};
    struct Gm206Surface mip = {UINT64_C(0x200080200), 512, 64, 4, 4, GM206_A8R8G8B8};
    n = encodeGm206ColorTransfer(&small, &mip, false, 0x1000, 7, packet, 256);
    assert(n && findWord(packet, n, 4, 0x408, 2) && findWord(packet, n, 4, 0x40c, 0x80200));
    assert(findWord(packet, n, 4, 0x714, 8) && findWord(packet, n, 4, 0x418, 16));
    assert(findWord(packet, n, 4, 0x41c, 4));
    --mip.bytes;
    assert(!encodeGm206ColorTransfer(&small, &mip, false, 0x1000, 7, packet, 256));
    ++mip.bytes;
    mip.address += 32;
    assert(!encodeGm206ColorTransfer(&small, &mip, false, 0x1000, 7, packet, 256));
}

static void testDepthTarget(void)
{
    struct Gm206Surface plane = {0x32000, 2048, 128, 49, 13, GM206_Z16_UNORM};
    struct Gm206GrState state = {.depth = plane.address, .depth_pitch = plane.pitch, .depth_bits = 16,
        .clear_depth = true, .depth_value = 0x3f800000};
    const uint32_t color[4] = {0};
    struct Gm206Rect rect = {0, 0, plane.width, plane.height};
    uint32_t words[256];
    size_t n = encodeGm206TiledClear(&plane, rect, &state, color, 0x1000, 1, words, 256);

    assert(n && findWord(words, n, 0, 0x121c, 0) && findWord(words, n, 0, 0x810, 0));
    assert(findWord(words, n, 0, 0xfe8, 0x13) && findWord(words, n, 0, 0x1228, 64));
    assert(findWord(words, n, 0, 0x19d0, 1));
    state.channels = 1;
    assert(!encodeGm206TiledClear(&plane, rect, &state, color, 0x1000, 1, words, 256));
    state.channels = 0;
    state.depth_pitch = 64;
    assert(!encodeGm206TiledClear(&plane, rect, &state, color, 0x1000, 1, words, 256));
}

static void testMultisample(void)
{
    struct Gm206Surface tiled = {0x400000, 32 * 448, 448, 49, 13, GM206_A8R8G8B8};
    struct Gm206Surface linear = {0x800000, 64 * 256, 256, 64, 64, GM206_A8R8G8B8};
    struct Gm206Rect rect = {2, 3, 44, 9};
    struct Gm206GrState state = {.depth = 0x500000, .depth_pitch = 448, .depth_bits = 24,
        .msaa4 = true, .channels = 15, .clear_depth = true};
    const uint32_t color[4] = {0};
    uint32_t words[256];
    size_t n = encodeGm206TiledClear(&tiled, rect, &state, color, 0x1000, 3, words, 256);

    assert(n && findWord(words, n, 0, 0x15d0, 2) && findWord(words, n, 0, 0x1534, 1));
    assert(findWord(words, n, 0, 0x808, 112) && findWord(words, n, 0, 0x80c, 26));
    assert(findWord(words, n, 0, 0x122c, 26) && findWord(words, n, 0, 0xff8, 13u << 16));
    state.depth_pitch = 256;
    assert(!encodeGm206TiledClear(&tiled, rect, &state, color, 0x1000, 3, words, 256));

    n = encodeGm206Resolve4(&linear, &tiled, rect, 8, 9, 0x1000, 3, words, 256);
    assert(n && findWord(words, n, 3, 0x88c, 0x11));
    assert(findWord(words, n, 3, 0x8b0, 8) && findWord(words, n, 3, 0x8b4, 9));
    assert(findWord(words, n, 3, 0x8c4, 2) && findWord(words, n, 3, 0x8cc, 2));
    assert(findWord(words, n, 3, 0x8d4, 5) && findWord(words, n, 3, 0x8dc, 7));
    assert(findWord(words, n, 0, 0x1b08, 3));

    words[0] = 123;
    assert(!encodeGm206Resolve4(&linear, &tiled, rect, 8, 9, 0x1000, 3, words, n - 1));
    assert(!encodeGm206Resolve4(&linear, &tiled, rect, 21, 9, 0x1000, 3, words, 256));
    assert(!encodeGm206Resolve4(&linear, &tiled, rect, 8, 9, tiled.address, 3, words, 256));
    linear.width = 12;
    linear.pitch = 64;
    assert(!encodeGm206Resolve4(&linear, &tiled, (struct Gm206Rect){0, 0, 12, 12}, 0, 0, 0x1000, 3, words, 256));
    linear.width = 64;
    linear.pitch = 256;
    --tiled.bytes;
    assert(!encodeGm206Resolve4(&linear, &tiled, rect, 8, 9, 0x1000, 3, words, 256));
    assert(words[0] == 123);

    state.msaa4 = false;
    n = encodeGm206TiledClear(&tiled, rect, &state, color, 0x1000, 3, words, 256);
    assert(n && findWord(words, n, 0, 0x15d0, 0) && findWord(words, n, 0, 0x1534, 0));
}

int main(void)
{
    testDepthTarget();
    testMultisample();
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
    testPackedStencil();
    testPolygonFacing();
    testTiled();
    puts("GM206 B197 clear, triangle fetch, shader placement and completion packets passed.");
}
