/* SPDX-License-Identifier: MPL-2.0 */
#include "gm206_texture.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void writeWord(void* data, uint32_t offset, uint32_t word)
{
    uint32_t* words = data;
    assert(!(offset & 3) && offset < 1280);
    words[offset / 4] = word;
}

static void testDescriptors(void)
{
    struct Gm206Texture view = { UINT64_C(0x1ffffff00), 512, 64, 15, 8, true, false, false, true };
    struct Gm206TextureDescriptor descriptor;
    assert(describeGm206Texture(&view, &descriptor));

    const uint32_t image[] = {0x58d24908, 0xffffff00, 0x00400001, 0x10002, 0xe380000e, 0x80000007, 0, 0};
    const uint32_t sampler[] = {2, 0x52, 0, 0, 0, 0, 0, 0};
    assert(!memcmp(image, descriptor.image, sizeof(image)));
    assert(!memcmp(sampler, descriptor.sampler, sizeof(sampler)));

    view.bytes--;
    assert(!describeGm206Texture(&view, &descriptor));
    view.address = (UINT64_C(1) << 40) - 32;
    view.bytes++;
    assert(!describeGm206Texture(&view, &descriptor));
    assert(!memcmp(image, descriptor.image, sizeof(image)));
}

static void testInput(unsigned units)
{
    struct Gm206TextureBindings bindings = {UINT64_C(0x220000000), UINT64_C(0x220001000), UINT64_C(0x220002000), units};
    const uint64_t programs = UINT64_C(0x130000000);
    const uint64_t vertices = UINT64_C(0x1ffffffc0);
    uint32_t storage[1280 / 4];
    struct Gm206Memory mem = { .bar1 = { .context = storage, .size = sizeof(storage) }, .write32 = writeWord };
    memset(storage, 0x55, sizeof(storage));
    assert(!uploadGm206TexturePrograms(&mem, 256) && storage[0x130 / 4] == 0x55555555);
    assert(uploadGm206TexturePrograms(&mem, 0));

    uint32_t packet[64];
    memset(packet, 0x55, sizeof(packet));
    size_t count = encodeGm206TexturedInput(&bindings, programs, vertices, 3, packet, 64);
    assert(count > 0 && count < 64 && packet[count] == 0x55555555);
    unsigned seen = 0;
    for (size_t i = 0; i < count;) {
        uint32_t header = packet[i++];
        unsigned n = (header >> 16) & 0x1fff;
        const uint32_t* args = packet + i;
        assert(header >> 29 == 1 && n && n <= count - i);
        switch ((header & 0x1fff) * 4) {
            case 0x1574:
            case 0x155c: {
                uint64_t addr = ((uint64_t)args[0] << 32) | args[1];
                assert(n == 3 && args[2] == 15);
                assert(addr == (((header & 0x1fff) * 4 == 0x1574) ? bindings.images : bindings.samplers));
                ++seen;
                break;
            }
            case 0x2380:
                assert(n == 6 && args[0] == 256 && (((uint64_t)args[1] << 32) | args[2]) == bindings.handles);
                assert(args[3] == 0 && args[4] == 0 && args[5] == 1);
                ++seen;
                break;
            case 0x2040:
            case 0x2140: {
                bool vp = args[0] == 0x11;
                assert(n == 4 && (vp || args[0] == 0x51));
                assert(args[1] == (vp ? 0x30u : units == 1 ? 0x130u : 0x330u));
                assert((args[1] + 80) % 128 == 0 && storage[args[1] / 4 + 20] != 0x55555555);
                assert(storage[args[1] / 4] == (vp ? 0x02000461 : 0x00001462));
                ++seen;
                break;
            }
            case 0x1160:
                assert(n == 3 && args[2] == 0x38200a00);
                ++seen;
                break;
            case 0x1c00:
                assert(n == 3 && args[0] == (0x1000 | 36));
                assert((((uint64_t)args[1] << 32) | args[2]) == vertices);
                ++seen;
                break;
            case 0x1f00:
                assert(n == 2 && (((uint64_t)args[0] << 32) | args[1]) == vertices + 3 * 36 - 1);
                ++seen;
                break;
        }
        i += n;
    }
    assert(seen == 8);
    packet[0] = 0x55555555;
    assert(!encodeGm206TexturedInput(&bindings, programs, vertices, 3, packet, count - 1));
    assert(!encodeGm206TexturedInput(&bindings, programs, (UINT64_C(1) << 40) - 100, 3, packet, 64));
    bindings.images++;
    assert(!encodeGm206TexturedInput(&bindings, programs, vertices, 3, packet, 64));
    assert(packet[0] == 0x55555555);
}

static void testCompressedMipmaps(void)
{
    struct Gm206MipLayout layout;
    assert(!layoutGm206MipChain(0x83f4, 8, 8, 1, &layout));
    for (unsigned format = GM206_DXT1_RGB; format <= GM206_DXT5_RGBA; ++format) {
        unsigned block = format <= GM206_DXT1_RGBA ? 8 : 16;
        assert(layoutGm206MipChain(format, 37, 33, 6, &layout));
        assert(layout.levels[0].row_bytes == 10 * block && layout.levels[0].rows == 9);
        assert(layout.levels[1].offset == 16 * layout.levels[0].pitch);
        assert(layout.levels[5].row_bytes == block && layout.levels[5].rows == 1);

        struct Gm206Texture view = {0x4000, layout.bytes, layout.levels[0].pitch, 37, 33, false, false, true, true};
        struct Gm206TextureDescriptor descriptor;
        assert(describeGm206MipChain(format, &view, 6, true, &descriptor));
        assert((descriptor.image[0] & 127) == (block == 8 ? 0x24 : format == GM206_DXT3_RGBA ? 0x25 : 0x26));
        assert((descriptor.image[0] >> 28) == (format == GM206_DXT1_RGB ? 7 : 5));
        assert((descriptor.image[4] & 0xffff) == 36 && (descriptor.image[5] & 0xffff) == 32);
        --view.bytes;
        assert(!describeGm206MipChain(format, &view, 6, true, &descriptor));
    }
}

static void testDepth(void)
{
    struct Gm206MipLayout layout;
    assert(layoutGm206MipChain(GM206_DEPTH16, 37, 33, 1, &layout));
    assert(layout.levels[0].row_bytes == 74 && layout.levels[0].pitch == 128);
    assert(layout.bytes == 128 * 40);

    struct Gm206Texture view = {GM206_Z16_VA, layout.bytes, 128, 37, 33, false, false, false, false};
    struct Gm206TextureDescriptor descriptor;
    assert(describeGm206MipChain(GM206_DEPTH16, &view, 1, false, &descriptor));
    assert((descriptor.image[0] & 127) == 0x3a);
    assert((descriptor.image[0] >> 19) == (2 | (2 << 3) | (2 << 6) | (7 << 9)));
    assert((descriptor.image[2] & 255) == GM206_Z16_VA >> 32);
}

static void testMipmaps(void)
{
    struct Gm206MipLayout layout;
    assert(!layoutGm206MipChain(GM206_RGBA8, 0, 1, 1, &layout));
    assert(!layoutGm206MipChain(GM206_RGBA8, 1, 16385, 1, &layout));
    assert(layoutGm206MipChain(GM206_RGBA8, 16384, 16384, 15, &layout) && layout.count == 15);
    assert(layoutGm206MipChain(GM206_RGBA8, 3, 17, 5, &layout) && layout.count == 5 && layout.bytes == 3584);
    assert(layout.levels[1].width == 1 && layout.levels[1].height == 8);

    static const unsigned offsets[] = {0, 16384, 20480, 21504, 22016, 22528, 23040};
    assert(layoutGm206MipChain(GM206_RGBA8, 64, 64, 7, &layout) && layout.count == 7 && layout.bytes == 23552);
    for (unsigned i = 0; i < layout.count; ++i) {
        assert(layout.levels[i].offset == offsets[i]);
        assert(layout.levels[i].width == (64u >> i) && layout.levels[i].height == (64u >> i));
    }

    struct Gm206Texture view = { UINT64_C(0x200000200), layout.bytes, 256, 64, 64, false, false, true, true };
    struct Gm206TextureDescriptor descriptor;
    assert(describeGm206MipChain(GM206_RGBA8, &view, 7, false, &descriptor));
    assert(descriptor.image[1] == 512 && descriptor.image[2] == 0x00600002);
    assert(descriptor.image[3] == 0x60010000 && descriptor.image[4] == 0xe080003f);
    assert(descriptor.image[5] == 0x8000003f && descriptor.image[7] == 0x60);
    assert(descriptor.sampler[1] == 0xa2 && descriptor.sampler[2] == 0x600000);
    assert(describeGm206MipChain(GM206_RGBA8, &view, 7, true, &descriptor) && descriptor.sampler[1] == 0xe2);
    view.bytes *= 6;
    assert(describeGm206CubeMap(GM206_RGBA8, &view, 7, true, true, &descriptor));
    assert(descriptor.image[4] == 0xe180003f && descriptor.image[7] == 0x60);
    assert(descriptor.sampler[2] == 0x600000);
    assert(describeGm206CubeMap(GM206_RGBA8, &view, 7, false, false, &descriptor));
    assert(descriptor.sampler[2] == 0 && descriptor.image[3] == 0x60010000);
    --view.bytes;
    assert(!describeGm206CubeMap(GM206_RGBA8, &view, 7, true, true, &descriptor));
    view.height = 32;
    assert(!describeGm206CubeMap(GM206_RGBA8, &view, 6, true, true, &descriptor));
    view.height = 64;

    // A view whose maximum level is below 1x1 needs storage only through that level.
    assert(layoutGm206MipChain(GM206_RGBA8, 64, 64, 3, &layout) && layout.count == 3 && layout.bytes == offsets[3]);
    view.bytes = layout.bytes;
    assert(describeGm206MipChain(GM206_RGBA8, &view, 3, true, &descriptor));
    assert(descriptor.image[3] == 0x20010000 && descriptor.image[7] == 0x20 && descriptor.sampler[2] == 0x200000);
    assert(!describeGm206MipChain(GM206_RGBA8, &view, 4, true, &descriptor));
    assert(!layoutGm206MipChain(GM206_RGBA8, 1, 17, 0, &layout));
    assert(!layoutGm206MipChain(GM206_RGBA8, 1, 17, 6, &layout));
    assert(!layoutGm206MipChain(GM206_RGBA8, 16384, 16384, 16, &layout));
    assert(layoutGm206MipChain(GM206_RGBA8, 17, 1, 5, &layout) && layout.levels[4].width == 1 && layout.levels[4].height == 1);

    assert(layoutGm206MipChain(GM206_RGBA8, 64, 64, 7, &layout));
    view.bytes = layout.bytes;
    --view.bytes;
    assert(!describeGm206MipChain(GM206_RGBA8, &view, 7, true, &descriptor));
    ++view.bytes;
    view.address += 256;
    assert(!describeGm206MipChain(GM206_RGBA8, &view, 7, false, &descriptor));
}

int main(void)
{
    testDescriptors();
    testDepth();
    testMipmaps();
    testCompressedMipmaps();
    testInput(1);
    testInput(2);
    puts("GM206 texture descriptors, shaders and vertex input passed");
    return 0;
}
