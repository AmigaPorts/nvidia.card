/* SPDX-License-Identifier: MIT */
/*
 * G84 vertex and fragment programs and NV8297 draw submission.
 * Command setup follows xf86-video-nouveau 1.0.18, nv50_accel.c.
 * Copyright 2008 Ben Skeggs. See COPYING.NOUVEAU (MIT).
 */
#include "render.h"
#include <stddef.h>
#include <string.h>

#define __NOLIBBASE__
#include <proto/exec.h>

static const ULONG vertex_program[] = {
    0x10000001, 0x0423c788, 0x10000205, 0x0423c788, 0x10000409, 0x0423c788, 0x1000060d, 0x0423c788,
    0x10000811, 0x0423c788, 0x10000a15, 0x0423c788, 0x10000c19, 0x0423c788, 0x10000e1d, 0x0423c789
};

static const ULONG fragment_program[] = {
    0x80000010, 0x90000810, 0x82010800, 0x82020804, 0x82030808, 0x8204080c, 0x1000060d, 0x0403c781
};

static const ULONG texture_vertex[] = {
    0x10000001, 0x0423c788, 0x10000205, 0x0423c788, 0x10000409, 0x0423c788, 0x1000060d, 0x0423c788,
    0x10000811, 0x0423c788, 0x10000a15, 0x0423c788, 0x10000c19, 0x0423c788, 0x10000e1d, 0x0423c788,
    0x10001021, 0x0423c788, 0x10001225, 0x0423c788, 0x10001429, 0x0423c788, 0x1000162d, 0x0423c789,
};

static const ULONG texture_fragment[] = {
    0x80000030, 0x90001830, 0x82011810, 0x82021814, 0x82031818, 0x8204181c, 0x82051800, 0x82061804,
    0xf6400001, 0x0000c784, 0xc0040001, 0x00000780, 0xc0050205, 0x00000780, 0xc0060409, 0x00000780,
    0xc007060d, 0x00000781,
};

static const ULONG multitexture_fragment[] = {
    0x80000030, 0x90001830, 0x82011810, 0x82021814, 0x82031818, 0x8204181c, 0x82051800, 0x82061804,
    0xf6400001, 0x0000c784, 0xc0040011, 0x00000780, 0xc0050215, 0x00000780, 0xc0060419, 0x00000780,
    0xc007061d, 0x00000780, 0x82071800, 0x82081804, 0xf6400201, 0x0000c784, 0xc0040001, 0x00000780,
    0xc0050205, 0x00000780, 0xc0060409, 0x00000780, 0xc007060d, 0x00000781,
};

/* Assembled from src/shaders with envyas -m g80 -V g84 -O vp/fp -w. */
static void uploadProgram(volatile ULONG* memory, unsigned offset, const ULONG* words, unsigned size)
{
    for (unsigned i = 0; i < size / sizeof(ULONG); ++i) {
        memory[offset / sizeof(ULONG) + i] = __builtin_bswap32(words[i]);
    }
}

void installG84Shaders(volatile ULONG* memory)
{
    uploadProgram(memory, G84_VERTEX_PROGRAM, vertex_program, sizeof(vertex_program));
    uploadProgram(memory, G84_FRAGMENT_PROGRAM, fragment_program, sizeof(fragment_program));
    uploadProgram(memory, 0x100, texture_vertex, sizeof(texture_vertex));
    uploadProgram(memory, 0x900, texture_fragment, sizeof(texture_fragment));
    uploadProgram(memory, 0xa00, multitexture_fragment, sizeof(multitexture_fragment));
}

static void method3D(struct G84Card* card, unsigned address, unsigned count)
{
    g84Method(card, (G84_3D_SUBCHANNEL << 13) | address, count);
}

static void set3D(struct G84Card* card, unsigned address, ULONG value)
{
    method3D(card, address, 1);
    g84Word(card, value);
}

static void floatWord(struct G84Card* card, FLOAT value)
{
    union { FLOAT value; ULONG bits; } word = { .value = value };
    g84Word(card, word.bits);
}

static void bindLinearTarget(struct G84Card* card, const struct G84DrawTarget* target)
{
    const struct RenderInfo* surface = target->surface;

    /* One pitch-linear color target in the board's VRAM DMA object. */
    set3D(card, 0x1c0, 0x80000013);                     /* DMA_COLOR */
    set3D(card, 0x121c, 1);                             /* RT_CONTROL */
    method3D(card, 0x200, 5);
    g84Word(card, 0);
    g84Word(card, (ULONG)surface->Memory - (ULONG)card->memory);
    g84Word(card, surface->RGBFormat == RGBFB_R5G6B5PC ? 0xe8 : 0xcf);
    g84Word(card, 0);
    g84Word(card, 0x1000);
    method3D(card, 0x1240, 2);                           /* RT_HORIZ / VERT */
    g84Word(card, 0x80000000UL | surface->BytesPerRow);
    g84Word(card, target->height);
    set3D(card, 0x1224, 1);                             /* RT_ARRAY_MODE */
}

static void bindViewport(struct G84Card* card, const struct G84DrawTarget* target)
{
    ULONG width = (ULONG)target->width << 16;
    ULONG height = (ULONG)target->height << 16;

    method3D(card, 0xff4, 2);                            /* SCREEN_SCISSOR */
    g84Word(card, width);
    g84Word(card, height);
    method3D(card, 0xe00, 3);                            /* SCISSOR_ENABLE, X, Y */
    g84Word(card, 1);
    g84Word(card, ((ULONG)(target->scissor_x + target->scissor_width) << 16) | target->scissor_x);
    g84Word(card, ((ULONG)(target->scissor_y + target->scissor_height) << 16) | target->scissor_y);

    method3D(card, 0xc00, 4);                            /* VIEWPORT_HORIZ through DEPTH_RANGE_FAR */
    g84Word(card, width);
    g84Word(card, height);
    floatWord(card, 0);
    floatWord(card, 1);
    method3D(card, 0xa00, 6);                            /* SCALE_X through TRANSLATE_Z */
    for (unsigned i = 0; i < 3; ++i) {
        floatWord(card, target->scale[i]);
    }
    for (unsigned i = 0; i < 3; ++i) {
        floatWord(card, target->translate[i]);
    }
}

static void bindPrograms(struct G84Card* card)
{
    static const struct {
        UWORD address;
        ULONG value;
    } state[] = {
        { 0x1558, 1 },              /* COND_MODE_ALWAYS */
        { 0x1400, 0xf },            /* active lanes */
        { 0x17b4, 1 },              /* RASTERIZE_ENABLE */
        { 0xf90, 1 },               /* COLOR_MASK_COMMON */
        { 0x1a00, 0x1111 },         /* write RGBA */
        { 0x194c, 0 },              /* CLIP_RECTS_EN */
        { 0x197c, 0 },              /* CLIPID_ENABLE */
        { 0x1534, 0 },              /* MULTISAMPLE_ENABLE */
        { 0x15d0, 0 },              /* MULTISAMPLE_MODE */
        { 0x13ac, 0 },              /* SCREEN_Y_CONTROL */
        { 0xdf8, 0 }, { 0xdfc, 0 }, /* WINDOW_OFFSET_X/Y */
        { 0x192c, 1 },              /* VIEWPORT_TRANSFORM_EN */
        { 0xd7c, 0 },               /* GL clip volume -w to w */
        { 0x193c, 0 },              /* VIEW_VOLUME_CLIP_CTRL */
        { 0x19e0, 0 },              /* RT_COMP_ENABLE */
        { 0x1538, 0 },              /* ZETA_ENABLE */
        { 0x1798, 0 },              /* GP_ENABLE */
        { 0x1918, 0 },              /* CULL_FACE_ENABLE */
        { 0x12cc, 0 },              /* DEPTH_TEST_ENABLE */
        { 0x1360, 0 },              /* BLEND_ENABLE */
        { 0x12ec, 0 },              /* ALPHA_TEST_ENABLE */
        { 0x0dc8, 0 }               /* POLYGON_OFFSET_FILL_ENABLE */
    };

    for (unsigned i = 0; i < sizeof(state) / sizeof(state[0]); ++i) {
        set3D(card, state[i].address, state[i].value);
    }

    method3D(card, 0xfbc, 4);                            /* MSAA_MASK */
    for (unsigned i = 0; i < 4; ++i) {
        g84Word(card, 0xffff);
    }

    set3D(card, 0x198, 0x80000016);                      /* DMA_CODE_CB */
    method3D(card, 0x1650, 2);                           /* VP_ATTR_EN: XYZW + RGBA */
    g84Word(card, 0xff);
    g84Word(card, 0);
    set3D(card, 0x16b8, 8);                             /* VP_REG_ALLOC_RESULT */
    method3D(card, 0x16ac, 2);                           /* VP_RESULT_MAP_SIZE / REG_ALLOC_TEMP */
    g84Word(card, 8);
    g84Word(card, 4);
    method3D(card, 0x16bc, 2);
    g84Word(card, 0x03020100);
    g84Word(card, 0x07060504);

    method3D(card, 0xf7c, 2);                            /* VP_ADDRESS */
    g84Word(card, 0);
    g84Word(card, G84_VERTEX_PROGRAM);
    method3D(card, 0xfa4, 2);                            /* FP_ADDRESS */
    g84Word(card, 0);
    g84Word(card, G84_FRAGMENT_PROGRAM);
    method3D(card, 0x140c, 3);                           /* VP / GP / FP entry */
    g84Word(card, 0);
    g84Word(card, 0);
    g84Word(card, 0);
    method3D(card, 0x1988, 2);                           /* FP_INTERPOLANT_CTRL / REG_ALLOC_TEMP */
    g84Word(card, 0x08040404);
    g84Word(card, 8);
    set3D(card, 0x1298, 4);                             /* FP_RESULT_COUNT */
    set3D(card, 0x19a8, 0);                             /* FP_CONTROL */
    set3D(card, 0x1440, 0);                             /* CODE_CB_FLUSH */
}

BOOL drawG84Triangles(struct G84Card* card, const struct G84DrawTarget* target,
    const struct G84ClipVertex* vertices, UWORD count)
{
    const struct RenderInfo* surface = target->surface;
    UWORD w = target->width;
    UWORD h = target->height;

    if (!vertices || !count || count > NVIDIA_TRIANGLE_BATCH_MAX || count % 3 ||
        !validG84Surface(card, surface, surface->RGBFormat, 0, 0, w, h) ||
        target->scissor_x > w || target->scissor_y > h ||
        target->scissor_width > w - target->scissor_x || target->scissor_height > h - target->scissor_y) {
        return FALSE;
    }

    struct ExecBase* SysBase = card->exec;
    Forbid();
    if (!beginG84Packet(card, 1024 + 32UL * count)) {
        Permit();
        return FALSE;
    }

    bindLinearTarget(card, target);
    bindViewport(card, target);
    bindPrograms(card);
    card->render_program = 0;

    set3D(card, 0x15dc, 4);                             /* VERTEX_BEGIN_GL: TRIANGLES */
    for (UWORD i = 0; i < count; ++i) {
        set3D(card, 0x884, vertices[i].rgba);            /* VTX_ATTR_4NUB(1) */
        method3D(card, 0x500, 4);                        /* VTX_ATTR_4F(0), emits vertex */
        floatWord(card, vertices[i].x);
        floatWord(card, vertices[i].y);
        floatWord(card, vertices[i].z);
        floatWord(card, vertices[i].w);
    }
    set3D(card, 0x15e0, 0);                             /* VERTEX_END_GL */
    set3D(card, 0x1114, 0);                             /* WRCACHE_FLUSH */
    set3D(card, 0x110, 0);                              /* SERIALIZE */

    BOOL completed = submitG84Packet(card, G84_3D_SUBCHANNEL);
    Permit();
    return completed;
}

static ULONG tileSize(UWORD width, UWORD height, unsigned bytes)
{
    ULONG pitch = ((ULONG)width * bytes + 63) & ~63UL;
    return pitch * (((ULONG)height + 3) & ~3UL);
}

static BOOL validTile(const struct G84Card* card, APTR memory, ULONG size)
{
    ULONG offset = (ULONG)memory - (ULONG)card->memory;
    ULONG limit = card->board->MemorySize;
    return !(offset & 4095) && offset < limit && size <= limit - offset;
}

static BOOL validFactor(UWORD factor)
{
    return factor <= 1 || (factor >= 0x300 && factor <= 0x308) || (factor >= 0x8001 && factor <= 0x8004);
}

static BOOL validEquation(UWORD equation)
{
    return equation >= 0x8006 && equation <= 0x800b && equation != 0x8009;
}

static ULONG blendFactor(UWORD factor)
{
    return 0x4000 | factor;
}

static void bindTiledTarget(struct G84Card* card, const struct G84RenderState* state)
{
    const struct G84DrawTarget* target = &state->target;
    const struct RenderInfo* surface = target->surface;
    UWORD w = target->width, h = target->height;
    ULONG format = surface->RGBFormat == RGBFB_R5G6B5PC ? 0xe8 : 0xcf;
    set3D(card, 0x121c, 1); /* RT_CONTROL */
    set3D(card, 0x1c0, 0x80000018);
    method3D(card, 0x200, 5);
    g84Word(card, 0);
    g84Word(card, (ULONG)state->color - (ULONG)card->memory);
    g84Word(card, format);
    g84Word(card, 0); /* one GOB per tile in each dimension */
    g84Word(card, tileSize(w, h, format == 0xe8 ? 2 : 4) >> 2);
    method3D(card, 0x1240, 2);
    g84Word(card, w);
    g84Word(card, h);
    set3D(card, 0x1224, 1);
    if (state->depth) {
        set3D(card, 0x184, 0x80000019);
        method3D(card, 0xfe0, 5);
        g84Word(card, 0);
        g84Word(card, (ULONG)state->depth - (ULONG)card->memory);
        g84Word(card, 0x0a); /* Z32_FLOAT, native to G84 */
        g84Word(card, 0);
        g84Word(card, tileSize(w, h, state->depth_bits / 8) >> 2);
        set3D(card, 0x19cc, 0); /* ZETA_COMP_ENABLE */
        method3D(card, 0x1228, 3);
        g84Word(card, w);
        g84Word(card, h);
        g84Word(card, 0x10001);
    }
    set3D(card, 0x1538, !!state->depth);
}

static void bindTests(struct G84Card* card, const struct G84RenderState* state)
{
    unsigned mask = state->color_mask;
    set3D(card, 0x1a00, (mask & 1) | ((mask & 2) << 3) | ((mask & 4) << 6) | ((mask & 8) << 9));
    set3D(card, 0xdc8, !!state->polygon_offset);
    if (state->polygon_offset) {
        method3D(card, 0x156c, 1); floatWord(card, state->offset_factor);
        method3D(card, 0x15bc, 1); floatWord(card, state->offset_units);
        set3D(card, 0x187c, 0);
    }
    set3D(card, 0x12cc, !!state->depth_func);
    set3D(card, 0x12e8, !!state->depth_write);
    if (state->depth_func) {
        set3D(card, 0x130c, state->depth_func);
    }
    set3D(card, 0x12ec, !!state->alpha_func);
    if (state->alpha_func) {
        method3D(card, 0x1310, 2);
        floatWord(card, state->alpha_ref);
        g84Word(card, state->alpha_func);
    }
    set3D(card, 0x1360, !!state->blend);
    if (state->blend) {
        set3D(card, 0x135c, 1); /* shared blend state across render targets */
        method3D(card, 0x131c, 4);
        for (unsigned i = 0; i < 4; ++i) {
            floatWord(card, state->blend_color[i]);
        }
        method3D(card, 0x133c, 6);
        g84Word(card, 1);
        g84Word(card, state->equation_rgb);
        g84Word(card, blendFactor(state->src_rgb));
        g84Word(card, blendFactor(state->dst_rgb));
        g84Word(card, state->equation_alpha);
        g84Word(card, blendFactor(state->src_alpha));
        set3D(card, 0x1358, blendFactor(state->dst_alpha));
    }
}

static void transferSurface(struct G84Card* card, const struct G84RenderState* state, BOOL store)
{
    const struct G84DrawTarget* target = &state->target;
    const struct RenderInfo* surface = target->surface;
    g84Method(card, 0x184, 2);
    g84Word(card, store ? 0x80000013 : 0x80000018);
    g84Word(card, store ? 0x80000018 : 0x80000013);
    for (unsigned input = 0; input < 2; ++input) {
        BOOL tiled = input ? store : !store;
        unsigned reg = input ? 0x230 : 0x200;
        g84Method(card, reg, 5);
        g84Word(card, surface->RGBFormat == RGBFB_R5G6B5PC ? 0xe8 : 0xcf);
        g84Word(card, !tiled);
        g84Word(card, 0);
        g84Word(card, 1);
        g84Word(card, 0);
        g84Method(card, reg + 0x14, 5);
        g84Word(card, surface->BytesPerRow);
        g84Word(card, target->width);
        g84Word(card, target->height);
        g84Word(card, 0);
        g84Word(card, (ULONG)(tiled ? state->color : surface->Memory) - (ULONG)card->memory);
    }
    g84Method(card, 0x8b0, 12);
    g84Word(card, 0); g84Word(card, 0);
    g84Word(card, target->width); g84Word(card, target->height);
    g84Word(card, 0); g84Word(card, 1);
    g84Word(card, 0); g84Word(card, 1);
    g84Word(card, 0); g84Word(card, 0);
    g84Word(card, 0); g84Word(card, 0);
    /* Restore the two pitch-linear bindings used by the P96 callbacks. */
    g84Method(card, 0x184, 2);
    g84Word(card, 0x80000013);
    g84Word(card, 0x80000013);
}

static BOOL validTexture(const struct G84Card* card, const struct G84TextureView* view)
{
    ULONG offset = (ULONG)view->rgba - (ULONG)card->memory;
    ULONG limit = card->board->MemorySize;
    return view->width && view->height && view->width <= 4096 && view->height <= 4096 &&
        view->pitch >= (ULONG)view->width * 4 && view->pitch < 0x100000 && !(view->pitch & 31) &&
        offset < limit && !(offset & 255) && view->height <= (limit - offset) / view->pitch;
}

static void bindTextureViews(struct G84Card* card, const struct G84TextureView* textures, unsigned units)
{
    volatile ULONG* desc = (volatile ULONG*)(card->memory + card->render_base + 0x13000);
    for (unsigned unit = 0; unit < units; ++unit) {
        const struct G84TextureView* tex = &textures[unit];
        const ULONG tic[8] = {
            0x2c692488, /* RGBA8 UNORM, xyzw */
            (ULONG)tex->rgba - (ULONG)card->memory,
            0xd005d000, /* normalized, pitch layout, 2D without mipmaps */
            0x00300000 | tex->pitch, tex->width, 0x10000 | tex->height, 0x03000000, 0
        };
        const ULONG tsc[8] = {
            0x24000 | (tex->clamp_s ? 2 : 0) | (tex->clamp_t ? 0x10 : 0),
            0x40 | (tex->min_linear ? 0x20 : 0x10) | (tex->mag_linear ? 2 : 1), 0, 0, 0, 0, 0, 0
        };
        for (unsigned i = 0; i < 8; ++i) {
            desc[unit * 8 + i] = __builtin_bswap32(tic[i]);
            desc[0x1000 / 4 + unit * 8 + i] = __builtin_bswap32(tsc[i]);
        }
    }
    (void)desc[0x1000 / 4 + units * 8 - 1];
    set3D(card, 0x1330, 0); /* TSC_FLUSH */
    set3D(card, 0x1334, 0); /* TIC_FLUSH */
    set3D(card, 0x1458, 1);
    if (units == 2) {
        set3D(card, 0x1458, 0x203);
    }
}

static void bindTextureProgram(struct G84Card* card, unsigned units)
{
    set3D(card, 0x19c, 0x80000017); /* DMA_TSC */
    set3D(card, 0x1a0, 0x80000017); /* DMA_TIC */
    set3D(card, 0x1a4, 0x80000013); /* DMA_TEXTURE */
    method3D(card, 0x1574, 3);
    g84Word(card, 0); g84Word(card, 0); g84Word(card, 1);
    method3D(card, 0x155c, 3);
    g84Word(card, 0); g84Word(card, 0x1000); g84Word(card, 1);
    set3D(card, 0x1234, 1); /* LINKED_TSC */
    set3D(card, 0x13bc, 0x54);
    set3D(card, 0x1650, 0xfff);
    set3D(card, 0x16b8, 12);
    set3D(card, 0x16ac, 12);
    set3D(card, 0x16c4, 0x0b0a0908);
    set3D(card, 0xf80, 0x100);
    set3D(card, 0xfa8, units == 2 ? 0xa00 : 0x900);
    set3D(card, 0x1988, 0x08080408);
    set3D(card, 0x198c, 16);
    set3D(card, 0x1440, 0);
}

static BOOL sameBytes(const void* left, const void* right, unsigned size)
{
    const UBYTE* a = left;
    const UBYTE* b = right;

    while (size--) {
        if (*a++ != *b++) {
            return FALSE;
        }
    }
    return TRUE;
}

static void bindRenderState(struct G84Card* card, const struct G84RenderState* state, BOOL draw)
{
    const struct G84DrawTarget* target = &state->target;
    struct G84RenderState* previous = &card->render_state;
    unsigned program = card->render_program ? card->render_program : 1;

    if (draw) {
        program = 1 + !!state->textures[0].rgba + !!state->textures[1].rgba;
    }

    /* Program setup also restores the initial raster and depth state. */
    BOOL program_changed = card->render_program != program;
    if (program_changed) {
        bindPrograms(card);
        if (program > 1) {
            bindTextureProgram(card, program - 1);
        }
        card->render_program = program;
    }

    if (program_changed || !sameBytes(&previous->target.width, &target->width,
        sizeof(*target) - offsetof(struct G84DrawTarget, width))) {
        bindViewport(card, target);
    }
    if (program_changed || previous->target.width != target->width || previous->target.height != target->height ||
        previous->color != state->color || previous->depth != state->depth || previous->depth_bits != state->depth_bits ||
        card->render_format != target->surface->RGBFormat) {
        bindTiledTarget(card, state);
        card->render_format = target->surface->RGBFormat;
    }
    if (program_changed || !sameBytes(&previous->color_mask, &state->color_mask,
        offsetof(struct G84RenderState, textures) - offsetof(struct G84RenderState, color_mask))) {
        bindTests(card, state);
    }
    memcpy(previous, state, offsetof(struct G84RenderState, textures));

    if (draw && program > 1) {
        unsigned units = program - 1;
        unsigned size = units * sizeof(*state->textures);

        if (program_changed || !sameBytes(previous->textures, state->textures, size)) {
            bindTextureViews(card, state->textures, units);
            memcpy(previous->textures, state->textures, size);
        }
        /* Clients may update texels while keeping the same VRAM allocation. */
        set3D(card, 0x1338, 0x20); /* TEX_CACHE_CTL */
    }
}

BOOL renderG84(struct G84Card* card, const struct G84RenderCommand* command)
{
    const struct G84RenderState* state = command->state;
    const struct G84DrawTarget* target = &state->target;
    const struct RenderInfo* surface = target->surface;
    UWORD width = target->width, height = target->height;
    if (!surface || !validG84Surface(card, surface, surface->RGBFormat, 0, 0, width, height) ||
        !validTile(card, state->color, tileSize(width, height, surface->RGBFormat == RGBFB_R5G6B5PC ? 2 : 4)) ||
        target->scissor_x > width || target->scissor_y > height ||
        target->scissor_width > width - target->scissor_x || target->scissor_height > height - target->scissor_y ||
        (state->depth && (state->depth_bits != 32 ||
            !validTile(card, state->depth, tileSize(width, height, state->depth_bits / 8)))) ||
        (state->depth_func && (!state->depth || state->depth_func < 0x200 || state->depth_func > 0x207)) ||
        (state->alpha_func && (state->alpha_func < 0x200 || state->alpha_func > 0x207)) ||
        (state->blend && (!validFactor(state->src_rgb) || !validFactor(state->src_alpha) ||
            !validFactor(state->dst_rgb) || !validFactor(state->dst_alpha) ||
            !validEquation(state->equation_rgb) || !validEquation(state->equation_alpha))) ||
        (command->operation == NVIDIA_RENDER_DRAW && (state->textures[0].rgba || state->textures[1].rgba) &&
            (!command->coordinates || !validTexture(card, &state->textures[0]) ||
             (state->textures[1].rgba && !validTexture(card, &state->textures[1])))) ||
        command->operation > NVIDIA_RENDER_STORE || command->count > NVIDIA_TRIANGLE_BATCH_MAX ||
        (command->operation == NVIDIA_RENDER_DRAW && (!command->vertices || command->count % 3 || !command->count))) {
        return FALSE;
    }
    struct ExecBase* SysBase = card->exec;
    Forbid();
    if (!beginG84Packet(card, 3072 + 52UL * command->count)) {
        Permit();
        return FALSE;
    }
    BOOL copy = command->operation == NVIDIA_RENDER_LOAD || command->operation == NVIDIA_RENDER_STORE;
    if (copy) {
        transferSurface(card, state, command->operation == NVIDIA_RENDER_STORE);
    } else {
        bindRenderState(card, state, command->operation == NVIDIA_RENDER_DRAW);
        if (command->operation == NVIDIA_RENDER_CLEAR) {
            method3D(card, 0xd80, 5);
            for (unsigned i = 0; i < 4; ++i) {
                floatWord(card, command->color_value[i]);
            }
            floatWord(card, command->depth_value);
            set3D(card, 0x19d0, ((command->clear_channels & 15) << 2) | !!(state->depth && command->clear_depth));
        } else {
            BOOL textured = state->textures[0].rgba != NULL;
            set3D(card, 0x15dc, 4);
            for (UWORD i = 0; i < command->count; ++i) {
                const struct G84ClipVertex* v = &command->vertices[i];
                if (textured) {
                    const struct G84TextureCoordinates* uv = &command->coordinates[i];
                    method3D(card, 0x520, 4);
                    floatWord(card, uv->s0); floatWord(card, uv->t0);
                    floatWord(card, uv->s1); floatWord(card, uv->t1);
                }
                set3D(card, 0x884, v->rgba);
                method3D(card, 0x500, 4);
                floatWord(card, v->x); floatWord(card, v->y); floatWord(card, v->z); floatWord(card, v->w);
            }
            set3D(card, 0x15e0, 0);
        }
        set3D(card, 0x1114, 0); /* WRCACHE_FLUSH */
        set3D(card, 0x110, 0);  /* SERIALIZE before the P96 engine reads it */
    }
    BOOL ok = submitG84Packet(card, copy ? 0 : G84_3D_SUBCHANNEL);
    Permit();
    return ok;
}
