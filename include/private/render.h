/* SPDX-License-Identifier: MPL-2.0 */
#ifndef NVIDIA_RENDER_H
#define NVIDIA_RENDER_H

#include "scanout.h"
#include <nvidia/draw.h>
#include <boardinfo.h>

enum {
    G84_CONTEXT_BYTES = 0x60000,
    G84_CONTEXT_WORDS = 512,
    G84_VERTEX_PROGRAM = 0,
    G84_FRAGMENT_PROGRAM = 0x800,
    G84_3D_SUBCHANNEL = 1
};

unsigned generateG84Context(ULONG units, volatile ULONG* values, ULONG* program);
void installG84Shaders(volatile ULONG* memory);
BOOL drawG84Triangles(struct G84Card* card, const struct G84DrawTarget* target,
    const struct G84ClipVertex* vertices, UWORD count);
BOOL renderG84(struct G84Card* card, const struct G84RenderCommand* command);
BOOL beginG84Packet(struct G84Card* card, ULONG bytes);
void g84Word(struct G84Card* card, ULONG value);
void g84Method(struct G84Card* card, ULONG address, unsigned count);
BOOL submitG84Packet(struct G84Card* card, unsigned subchannel);
BOOL validG84Surface(struct G84Card* card, const struct RenderInfo* info, RGBFTYPE format,
    WORD x, WORD y, WORD width, WORD height);

#endif
