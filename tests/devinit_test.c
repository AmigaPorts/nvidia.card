/* SPDX-License-Identifier: MPL-2.0 */
#include <assert.h>
#include "g84.h"

int main(void)
{
    uint8_t image[128] = {
        [8] = 0xff,
        0xb8,
        'B',
        'I',
        'T',
        0,
        0,
        1,
        12,
        6,
        2,
        0,
        'I',
        1,
        2,
        0,
        48,
        0,
        'M',
        1,
        5,
        0,
        56,
        0,
        [48] = 64,
        [56] = 0,
        0,
        3,
        80,
        0,
        [64] = 110,
        0,
        111,
        0,
        0,
        0,
        [81] = 2,
    };
    for (unsigned i = 8; i < 19; ++i) {
        image[19] -= image[i];
    }

    struct G84Init init;
    assert(describeG84Init(image, sizeof(image), 1, &init));
    assert(init.scripts == 2 && init.script_table == 64 && init.group == 2 && init.groups == 3);
    assert(!describeG84Init(image, sizeof(image), 16, &init));
    assert(!describeG84Init(image, 81, 1, &init));
    image[81] = 3;
    assert(!describeG84Init(image, sizeof(image), 1, &init));
    image[59] = 0;
    assert(describeG84Init(image, sizeof(image), 1, &init) && init.group == 1);
    image[48] = 126;
    image[126] = 111;
    assert(!describeG84Init(image, sizeof(image), 1, &init));
    image[126] = 128;
    assert(!describeG84Init(image, sizeof(image), 1, &init));
    image[48] = 64;
    ++image[19];
    assert(!describeG84Init(image, sizeof(image), 1, &init));
}
