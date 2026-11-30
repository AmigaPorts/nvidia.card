/* SPDX-License-Identifier: MIT */
/*
 * G84 vertex and fragment programs and NV8297 draw submission.
 * Command setup follows xf86-video-nouveau 1.0.18, nv50_accel.c.
 * Copyright 2008 Ben Skeggs. See COPYING.NOUVEAU (MIT).
 */
#include "render.h"

#define __NOLIBBASE__
#include <proto/exec.h>

static const ULONG vertex_program[] = {
    0x10000001, 0x0423c788, 0x10000205, 0x0423c788, 0x10000409, 0x0423c788, 0x1000060d, 0x0423c788,
    0x10000811, 0x0423c788, 0x10000a15, 0x0423c788, 0x10000c19, 0x0423c788, 0x10000e1d, 0x0423c789
};

static const ULONG fragment_program[] = {
    0x80000010, 0x90000810, 0x82010800, 0x82020804, 0x82030808, 0x8204080c, 0x1000060d, 0x0403c781
};

/* Assembled from src/shaders with envyas -m g80 -V g84 -O vp/fp -w. */
void installG84Shaders(volatile ULONG* memory)
{
    for (unsigned i = 0; i < sizeof(vertex_program) / sizeof(vertex_program[0]); ++i) {
        memory[G84_VERTEX_PROGRAM / 4 + i] = __builtin_bswap32(vertex_program[i]);
    }
    for (unsigned i = 0; i < sizeof(fragment_program) / sizeof(fragment_program[0]); ++i) {
        memory[G84_FRAGMENT_PROGRAM / 4 + i] = __builtin_bswap32(fragment_program[i]);
    }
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

static void bindTarget(struct G84Card* card, const struct G84DrawTarget* target)
{
    const struct RenderInfo* surface = target->surface;
    ULONG width = (ULONG)target->width << 16;
    ULONG height = (ULONG)target->height << 16;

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
        { 0x1360, 0 }               /* BLEND_ENABLE */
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

    set3D(card, 0, 0x80000015);                         /* NV8297 */
    set3D(card, 0x180, 0x80000014);                     /* DMA_NOTIFY */
    bindTarget(card, target);
    bindPrograms(card);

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
