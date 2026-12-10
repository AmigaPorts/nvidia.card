/* SPDX-License-Identifier: MPL-2.0 */
#include "gm206_3d.h"
#include "gm206_dma.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static const struct Gm206Surface surface = {UINT64_C(0x280000000), 4096, 128, 64, 32, GM206_R5G6B5};
static const struct Gm206Rect rect = {2, 3, 35, 18};
static const uint32_t viewport[6] = {0x42000000, 0xc1800000, 0x3f000000, 0x42000000, 0x41800000, 0x3f000000};
static const uint32_t binding[] = {0x20010000 | (0x1608 >> 2), 1};

static size_t encode(const struct Gm206GrState* state, unsigned vertices, uint32_t* packet, size_t capacity)
{
    return encodeGm206TiledTriangles(&surface, rect, state, viewport, UINT64_C(0x110000000),
        UINT64_C(0x1ffffffc0), vertices, UINT64_C(0x310000000), 17, packet, capacity);
}

struct VertexBases {
    uint32_t fetch, id;
};

static void checkPacket(struct VertexBases* bases, const struct Gm206GrState* state,
    const uint32_t* packet, size_t words, unsigned vertices)
{
    const struct Gm206IndexBuffer* indices = state->indices;
    unsigned phase = 0;
    bool restart = false, bound = false;
    for (size_t i = 0; i < words;) {
        uint32_t header = packet[i++];
        unsigned method = (header & 0x1fff) * 4;
        size_t n = (header >> 16) & 0x1fff;
        const uint32_t* data = &packet[i];
        assert(header >> 29 == 1 && !(header & 0xe000) && n && n <= words - i);
        i += n;

        switch (method) {
            case 0x1644:
                assert(indices && !phase && n == 1 && !data[0]);
                restart = true;
                break;
            case 0x17c8:
                assert(indices && !phase && n == 5 && !bound);
                assert((((uint64_t)data[0] << 32) | data[1]) == indices->address);
                assert((((uint64_t)data[2] << 32) | data[3]) == indices->address + indices->bytes - 1);
                assert(data[4] < 3 && (1u << data[4]) == indices->element_bytes);
                bound = true;
                break;
            case 0x1434:
            case 0x1118:
                assert((indices || (method == 0x1118 && state->array_id_base)) && (phase == 0 || phase == 3) && n == 1);
                if (method == 0x1434) {
                    bases->fetch = data[0];
                } else {
                    bases->id = data[0];
                }
                break;
            case 0x1618:
                assert(phase == 0 && n == 1 && data[0] == state->primitive);
                assert(bound == !!indices && restart == !!indices);
                assert(bases->fetch == (indices ? (uint32_t)indices->fetch_base : 0));
                assert(bases->id == (uint32_t)(indices ? indices->vertex_id_base : state->array_id_base));
                ++phase;
                break;
            case 0x17dc:
            case 0x0d74:
                assert(phase == 1 && n == 2 && method == (indices ? 0x17dc : 0x0d74));
                assert(data[0] == (indices ? indices->first : 0));
                assert(data[1] == (indices ? indices->count : vertices));
                ++phase;
                break;
            case 0x1614:
                assert(phase == 2 && n == 1 && !data[0]);
                ++phase;
                break;
            case 0x0110:
                assert(phase == 3 && n == 1 && !data[0] && !bases->fetch && !bases->id);
                ++phase;
                break;
            case 0x1b00:
                assert(phase == 4 && n == 4 && i == words);
                assert(data[0] == 3 && data[1] == 0x10000000 && data[2] == 17 && data[3] == 0x1000f010);
                ++phase;
                break;
        }
    }
    assert(phase == 5);
}

static void testBounds(struct Gm206GrState* state, const struct Gm206IndexBuffer* valid)
{
    struct Gm206IndexBuffer b;
    uint32_t packet[256], untouched[256];
    memset(packet, 0xa5, sizeof(packet));
    memcpy(untouched, packet, sizeof(packet));
    state->indices = &b;

#define REJECT(field, value) do { \
    b = *valid; b.field = (value); \
    assert(encode(state, 4, packet, 256) == 0 && !memcmp(packet, untouched, sizeof(packet))); \
} while (0)
    REJECT(count, 0);
    REJECT(element_bytes, 0);
    REJECT(element_bytes, 3);
    REJECT(element_bytes, 8);
    REJECT(address, valid->address + 1);
    REJECT(address, UINT64_C(1) << 40);
    REJECT(address, (UINT64_C(1) << 40) - 4);
    REJECT(first, UINT32_MAX);
    REJECT(bytes, 0);
    REJECT(bytes, ((uint64_t)valid->first + valid->count) * valid->element_bytes - 1);
    REJECT(bytes, UINT64_MAX);
    REJECT(min_index, valid->max_index + 1);
    REJECT(max_index, 65536);
    REJECT(fetch_base, valid->fetch_base - 1);
    REJECT(fetch_base, valid->fetch_base + 1);
#undef REJECT

    b = *valid;
    state->program_words = UINT32_MAX;
    assert(!encode(state, 4, packet, 256) && !memcmp(packet, untouched, sizeof(packet)));
    state->program_words = 2;
    state->program_binding = NULL;
    assert(!encode(state, 6, packet, 256) && !memcmp(packet, untouched, sizeof(packet)));
    state->program_binding = binding;
}

static void testMixedBatch(void)
{
    struct Gm206GrState state = {.program_binding = binding, .program_words = 2,
        .program_stride = 16, .primitive = 4};
    const struct Gm206IndexBuffer indices = {.address = 0x200000, .bytes = 12, .element_bytes = 2,
        .count = 6, .min_index = 0, .max_index = 3, .vertex_id_base = -2};
    const int32_t bias[] = {41, -2, 0};

    uint32_t expected[GM206_GR_DMA_PUSH_WORDS], packet[GM206_GR_DMA_PUSH_WORDS], individual[256];
    size_t body = 0;
    for (unsigned i = 0; i < 3; ++i) {
        struct VertexBases bases = {0};
        state.indices = i == 1 ? &indices : NULL;
        state.array_id_base = bias[i];
        size_t n = encode(&state, 4, individual, 256);
        assert(n > 7);
        checkPacket(&bases, &state, individual, n, 4);

        memcpy(expected + body, individual, (n - 7) * sizeof(*expected));
        body += n - 7;
        if (i == 2) {
            memcpy(expected + body, individual + n - 7, 7 * sizeof(*expected));
        }
    }

    for (unsigned capacity = 0; capacity <= GM206_GR_DMA_PUSH_WORDS + 1; ++capacity) {
        memset(packet, 0xa5, sizeof(packet));
        struct Gm206DrawBatch batch = {.words = packet, .capacity = capacity,
            .fence = UINT64_C(0x310000000), .sequence = 17};
        assert(!finishGm206DrawBatch(&batch));

        for (unsigned i = 0; i < 3; ++i) {
            size_t previous = batch.used;
            state.indices = i == 1 ? &indices : NULL;
            state.array_id_base = bias[i];
            if (!appendGm206Draw(&batch, &surface, rect, &state, viewport, UINT64_C(0x110000000),
                    UINT64_C(0x1ffffffc0), 4)) {
                assert(batch.used == previous);
                break;
            }
        }

        assert(!memcmp(packet, expected, batch.used * sizeof(*packet)));
        if (capacity >= body + 7 && capacity <= GM206_GR_DMA_PUSH_WORDS) {
            assert(batch.used == body && finishGm206DrawBatch(&batch) == body + 7);
            assert(!memcmp(packet, expected, batch.used * sizeof(*packet)));
            assert(!finishGm206DrawBatch(&batch));
            assert(!appendGm206Draw(&batch, &surface, rect, &state, viewport,
                UINT64_C(0x110000000), UINT64_C(0x1ffffffc0), 4));
        } else {
            assert(batch.used < body);
        }
        for (size_t j = batch.used; j < GM206_GR_DMA_PUSH_WORDS; ++j) {
            assert(packet[j] == 0xa5a5a5a5);
        }
    }
}

static void testEightIndexed(void)
{
    uint32_t program[88], reference[GM206_GR_PUSH_WORDS], guarded[GM206_GR_PUSH_WORDS + 2];
    uint32_t single[256];
    const uint32_t guard = 0xcafefeed;
    const struct Gm206IndexBuffer index = {.address = 0x200000, .bytes = 12, .element_bytes = 2,
        .count = 6, .min_index = 0, .max_index = 3, .vertex_id_base = -2};
    struct Gm206GrState state = {.indices = &index, .program_binding = program,
        .program_words = sizeof(program) / sizeof(*program), .program_stride = 16, .primitive = 4};
    size_t body = 0;

    for (unsigned capacity = 1024; capacity <= GM206_GR_PUSH_WORDS; capacity += 1024) {
        struct Gm206DrawBatch batch = {.words = guarded + 1, .capacity = capacity,
            .fence = UINT64_C(0x310000000), .sequence = 17};
        guarded[0] = guarded[capacity + 1] = guard;
        body = 0;
        unsigned member;
        for (member = 0; member < 8; ++member) {
            for (unsigned j = 0; j < state.program_words; j += 2) {
                program[j] = binding[0];
                program[j + 1] = member * 100 + j;
            }
            size_t n = encode(&state, 4, single, sizeof(single) / sizeof(*single));
            assert(n > 7 && n <= sizeof(single) / sizeof(*single));
            bool ok = appendGm206Draw(&batch, &surface, rect, &state, viewport,
                UINT64_C(0x110000000), UINT64_C(0x1ffffffc0), 4);
            if (!ok) {
                assert(batch.used == body && capacity == 1024 && member > 0);
                break;
            }
            memcpy(reference + body, single, (n - 7) * sizeof(*single));
            body += n - 7;
            memcpy(reference + body, single + n - 7, 7 * sizeof(*single));
        }
        assert((member == 8) == (capacity == GM206_GR_PUSH_WORDS));
        assert(finishGm206DrawBatch(&batch) == body + 7);
        assert(!memcmp(reference, guarded + 1, batch.used * sizeof(*guarded)));
        assert(guarded[0] == guard && guarded[capacity + 1] == guard);
        printf("Indexed packet with %u command words accepted %u/8 members, %zu words used.\n",
            capacity, member, batch.used);
    }
}

int main(void)
{
    struct Gm206GrState state = {.program_binding = binding, .program_words = 2, .program_stride = 16};
    struct Gm206IndexBuffer b = {
        .address = UINT64_C(0x3fffffffc), .bytes = 24, .first = 1, .count = 5,
        .min_index = 7, .max_index = 10, .fetch_base = -7, .vertex_id_base = 127
    };
    struct VertexBases bases = {0};
    uint32_t packet[256], old[256];

    for (unsigned primitive = 0; primitive <= 6; ++primitive) {
        state.primitive = primitive;
        state.indices = NULL;
        size_t n = encode(&state, 4, old, 256);
        assert(n);
        checkPacket(&bases, &state, old, n, 4);
        for (unsigned width = 1; width <= 4; width *= 2) {
            state.indices = &b;
            b.element_bytes = width;
            size_t words = encode(&state, 4, packet, 256);
            assert(words == n + 16);
            checkPacket(&bases, &state, packet, words, 4);
            memset(packet, 0x5a, sizeof(packet));
            assert(!encode(&state, 4, packet, words - 1));
            for (size_t i = 0; i < 256; ++i) {
                assert(packet[i] == 0x5a5a5a5a);
            }
            assert(encode(&state, 4, packet, words) == words);
            assert(packet[words] == 0x5a5a5a5a);
        }
        state.indices = NULL;
        assert(encode(&state, 4, packet, 256) == n && !memcmp(old, packet, n * sizeof(*old)));
        checkPacket(&bases, &state, packet, n, 4);
    }

    b.element_bytes = 2;
    testMixedBatch();
    testEightIndexed();
    testBounds(&state, &b);
    state.indices = &b;
    b.address = (UINT64_C(1) << 40) - 24;
    b.fetch_base = 0;
    b.vertex_id_base = -7;
    state.program_stride = 0;
    size_t n = encode(&state, 11, packet, 256);
    assert(n);
    checkPacket(&bases, &state, packet, n, 11);

    b.address = 0;
    b.bytes = UINT64_C(1) << 32;
    b.element_bytes = 1;
    b.first = UINT32_MAX;
    b.count = 1;
    b.vertex_id_base = 0;
    n = encode(&state, 11, packet, 256);
    assert(n);
    checkPacket(&bases, &state, packet, n, 11);
    b.count = 2;
    ++b.bytes;
    assert(!encode(&state, 11, packet, 256));

    b.first = 0;
    b.count = 1;
    for (unsigned width = 1; width <= 4; width *= 2) {
        b.element_bytes = width;
        b.bytes = width;
        b.min_index = width == 1 ? UINT8_MAX : width == 2 ? UINT16_MAX : UINT32_MAX;
        b.max_index = b.min_index;
        b.fetch_base = width == 4 ? INT32_MIN : -(int32_t)b.min_index;
        unsigned rows = width == 4 ? (uint32_t)INT32_MAX + 1 : 1;
        n = encode(&state, rows, packet, 256);
        assert(n);
        checkPacket(&bases, &state, packet, n, rows);
        if (width < 4) {
            ++b.max_index;
            assert(!encode(&state, 2, packet, 256));
        }
    }
    puts("GM206 indexed packets: widths, limits, vertex bases, transitions and capacity passed");
    return 0;
}
