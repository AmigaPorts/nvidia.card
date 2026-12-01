/* SPDX-License-Identifier: MPL-2.0 */
#include "gm206_program_layout.h"
#include <assert.h>
#include <stddef.h>

static unsigned value(const uint32_t* words, unsigned count, unsigned method)
{
    for (unsigned i = 0; i < count;) {
        uint32_t header = words[i++];
        unsigned start = 4 * (header & 0x1fff);
        unsigned length = (header >> 16) & 0x1fff;
        assert(length <= count - i);
        if (method >= start && (method - start) / 4 < length)
            return words[i + (method - start) / 4];
        i += length;
    }
    assert(0);
    return 0;
}

int main(void)
{
    uint32_t words[48] = {0};
    const uint64_t image = UINT64_C(0x2312345000), sampler = UINT64_C(0x3234576400);
    unsigned n = encodeGm206SamplerPools(image, sampler, words, 48);
    assert(n && value(words, n, 0x1574) == 0x23 && value(words, n, 0x1578) == 0x12345000);
    assert(value(words, n, 0x155c) == 0x32 && value(words, n, 0x1560) == 0x34576400);
    assert(value(words, n, 0x157c) == 31 && value(words, n, 0x1564) == 31);
    assert(value(words, n, 0x2608) == 1 && value(words, n, 0x1234) == 1);
    assert(!encodeGm206SamplerPools(image + 1, sampler, words, 48));
    assert(!encodeGm206SamplerPools(image, (UINT64_C(1) << 40) - 512, words, 48));
    assert(!encodeGm206SamplerPools(image, sampler, words, n - 1));

    const struct Gm206ProgramLayout program = {0x30, 0x130, 0x200};
    const struct Gm206UniformBinding handles[2] = {
        {0x1800, 256, 1, GM206_VERTEX_STAGE}, {0x1900, 256, 1, GM206_FRAGMENT_STAGE}
    };
    n = encodeGm206ProgramBinding(&program, 0, 16, 16, handles, 2, words, 48);
    assert(n && value(words, n, 0x2410) == 0x11 && value(words, n, 0x2490) == 0x11);
    return 0;
}
