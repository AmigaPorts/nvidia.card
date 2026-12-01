/* SPDX-License-Identifier: MPL-2.0 */
#include "gm206_2d.h"
#include <assert.h>
#include <limits.h>
#include <string.h>

// Decode the GPU's incrementing packet format independently of the encoder.
static void decode(const uint32_t* words, unsigned count, uint32_t* state)
{
    while (count != 0) {
        uint32_t packet = *words++;
        unsigned address = (packet & 0x1fff) * 4;
        unsigned parameters = (packet >> 16) & 0x1fff;

        assert((packet >> 29) == 1);
        assert(((packet >> 13) & 7) == 3);
        assert(parameters && parameters < count);
        assert(address + parameters * 4 <= 0x900);
        count -= parameters + 1;

        for (unsigned i = 0; i < parameters; i++) {
            state[address / 4 + i] = *words++;
        }
    }
}

static void testFill(enum Gm206PixelFormat format, uint32_t expected)
{
    struct Gm206Surface surface = {UINT64_C(0xfe12345000), 128 * 16, 128, 32, 16, format};
    struct Gm206Rect rect = {8, 7, 24, 9};
    uint32_t words[GM206_2D_FILL_WORDS + 1] = {0};
    uint32_t state[0x900 / 4];

    memset(state, 0xff, sizeof(state));
    assert(encodeGm206Fill(&surface, rect, 0x12345678, words, GM206_2D_FILL_WORDS));
    assert(!words[GM206_2D_FILL_WORDS]);
    decode(words, GM206_2D_FILL_WORDS, state);
    assert(state[0x200 / 4] == (uint32_t)format && state[0x204 / 4] == 1);
    assert(state[0x214 / 4] == 128 && state[0x218 / 4] == 32 && state[0x21c / 4] == 16);
    assert(state[0x220 / 4] == 0xfe && state[0x224 / 4] == 0x12345000);
    assert(state[0x580 / 4] == 4 && state[0x584 / 4] == (uint32_t)format && state[0x588 / 4] == expected);
    assert(state[0x600 / 4] == 8 && state[0x604 / 4] == 7 && state[0x608 / 4] == 32 && state[0x60c / 4] == 16);
}

// Apply the encoded traversal to a numbered bitmap, comparing it with a
// reference copy from an immutable snapshot. The test only models SRCCOPY.
static void testOverlap(unsigned dx, unsigned dy)
{
    struct Gm206Surface surface = {0x83000000, 4096, 64, 16, 16, GM206_A8R8G8B8};
    struct Gm206Rect rect = {4, 4, 8, 8};
    uint32_t words[GM206_2D_COPY_WORDS];
    uint32_t state[0x900 / 4];
    unsigned pixels[16][16], original[16][16];

    memset(state, 0xff, sizeof(state));
    assert(encodeGm206Copy(&surface, &surface, rect, dx, dy, words, GM206_2D_COPY_WORDS));
    decode(words, GM206_2D_COPY_WORDS, state);
    assert(state[0x110 / 4] == 0);
    assert(state[0x230 / 4] == state[0x200 / 4] && state[0x254 / 4] == state[0x224 / 4]);
    assert(state[0x8b0 / 4] == dx && state[0x8b4 / 4] == dy && state[0x8b8 / 4] == 8 && state[0x8bc / 4] == 8);
    assert(!state[0x8c0 / 4] && state[0x8c4 / 4] == 1 && !state[0x8c8 / 4] && state[0x8cc / 4] == 1);
    assert(!state[0x8d0 / 4] && state[0x8d4 / 4] == 4 && !state[0x8d8 / 4] && state[0x8dc / 4] == 4);

    for (unsigned y = 0; y < 16; y++) {
        for (unsigned x = 0; x < 16; x++) {
            pixels[y][x] = original[y][x] = 16 * y + x;
        }
    }

    unsigned direction = state[0x2e0 / 4];
    for (unsigned row = 0; row < 8; row++) {
        unsigned y = (direction >> 4) == 2 ? 7 - row : row;

        for (unsigned column = 0; column < 8; column++) {
            unsigned x = (direction & 3) == 2 ? 7 - column : column;
            pixels[dy + y][dx + x] = pixels[4 + y][4 + x];
        }
    }

    for (unsigned y = 0; y < 16; y++) {
        for (unsigned x = 0; x < 16; x++) {
            bool copied = x >= dx && x < dx + 8 && y >= dy && y < dy + 8;
            assert(pixels[y][x] == (copied ? original[y - dy + 4][x - dx + 4] : original[y][x]));
        }
    }
}

static void testBounds(void)
{
    struct Gm206Surface src = {(UINT64_C(1) << 40) - 1024, 1024, 64, 16, 16, GM206_A8R8G8B8};
    struct Gm206Surface dst = src;
    struct Gm206Rect rect = {0, 0, 16, 16};
    uint32_t words[GM206_2D_COPY_WORDS], saved[GM206_2D_COPY_WORDS];
    uint32_t state[0x900 / 4] = {0};

    dst.address = 0x12345000;
    assert(encodeGm206Copy(&src, &dst, rect, 0, 0, words, GM206_2D_COPY_WORDS));
    decode(words, GM206_2D_COPY_WORDS, state);
    assert(state[0x250 / 4] == 0xff && state[0x254 / 4] == 0xfffffc00);
    assert(!state[0x220 / 4] && state[0x224 / 4] == dst.address && !state[0x2e0 / 4]);

    memcpy(saved, words, sizeof(saved));
    assert(!encodeGm2062dInit(words, GM206_2D_INIT_WORDS - 1));
    assert(!encodeGm206Fill(&src, rect, 0, words, GM206_2D_FILL_WORDS - 1));
    assert(!encodeGm206Copy(&src, &dst, rect, 0, 0, words, GM206_2D_COPY_WORDS - 1));
    assert(!encodeGm206Copy(&src, &dst, rect, UINT_MAX, 0, words, GM206_2D_COPY_WORDS));

    dst.format = GM206_R5G6B5;
    assert(!encodeGm206Copy(&src, &dst, rect, 0, 0, words, GM206_2D_COPY_WORDS));
    src.address += 256;
    assert(!encodeGm206Fill(&src, rect, 0, words, GM206_2D_FILL_WORDS));

    src = dst;
    src.address += 256;
    assert(!encodeGm206Copy(&src, &dst, rect, 0, 0, words, GM206_2D_COPY_WORDS));
    src.address++;
    assert(!encodeGm206Fill(&src, rect, 0, words, GM206_2D_FILL_WORDS));
    src = dst;
    src.bytes--;
    assert(!encodeGm206Fill(&src, rect, 0, words, GM206_2D_FILL_WORDS));
    assert(memcmp(words, saved, sizeof(words)) == 0);
}

int main(void)
{
    uint32_t words[GM206_2D_INIT_WORDS], state[0x900 / 4];
    memset(state, 0xff, sizeof(state));
    assert(encodeGm2062dInit(words, GM206_2D_INIT_WORDS));
    decode(words, GM206_2D_INIT_WORDS, state);
    assert(state[0] == 0x902d && state[0x2ac / 4] == 3 && !state[0x290 / 4] && !state[0x29c / 4]);
    assert(state[0x884 / 4] == 0x3f && state[0x888 / 4] == 1 && !state[0x88c / 4]);

    testFill(GM206_R5G6B5, 0x7856);
    testFill(GM206_A8R8G8B8, 0x78563412);
    for (unsigned y = 0; y <= 8; y++) {
        for (unsigned x = 0; x <= 8; x++) {
            testOverlap(x, y);
        }
    }
    testBounds();
    return 0;
}
