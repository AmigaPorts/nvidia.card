/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <exec/lists.h>
#include <exec/types.h>

#define GM206_BOARD_NAME "GTX 960"

struct NvidiaDisplayCheck;
LONG readGm206Status(struct List* boards, APTR device, struct NvidiaDisplayCheck* sample, BOOL check_lut);

struct Gm206Card;
struct BoardInfo;
struct ExecBase;
struct Library;
struct RenderInfo;
struct G84DrawTarget;
struct G84ClipVertex;
struct G84RenderCommand;
struct NvidiaStencilState;

struct Gm206Card* findGm206Board(struct List* boards, struct BoardInfo* board);
// Takes over the open PCI reference, closing it when no card is acquired.
BOOL findGm206Card(struct List* boards, struct BoardInfo* board, struct ExecBase* SysBase, struct Library* PCIEBase);
unsigned gm206ClockCount(const struct Gm206Card* card);
BOOL initGm206Card(struct Gm206Card* card);
BOOL releaseGm206Cards(struct List* boards, struct ExecBase* SysBase);


struct BoardInfo* gm206DrawingBoard(struct List* boards, const struct RenderInfo* surface);
BOOL drawGm206Triangles(struct List* boards, const struct G84DrawTarget* target,
    const struct G84ClipVertex* vertices, UWORD count);
BOOL renderGm206(struct List* boards, const struct G84RenderCommand* command,
    const struct NvidiaStencilState* stencil);

struct NvidiaProgramDraw;
struct NvidiaProgramBatchDraw;
LONG drawGm206ProgramBatch(struct List* boards, const struct NvidiaProgramBatchDraw* draws, ULONG count);
struct NvidiaProgramHandle;
struct NvidiaProgramSamplers;

ULONG programTargetGm206(struct List* boards, const struct RenderInfo* surface);
struct NvidiaProgramHandle* createGm206Program(struct List* boards, const struct RenderInfo* surface,
    const void* data, ULONG bytes);
void deleteGm206Program(struct List* boards, struct NvidiaProgramHandle* program);
BOOL drawGm206Program(struct List* boards, const struct NvidiaProgramDraw* draw,
    const struct NvidiaProgramSamplers* samplers, const struct NvidiaStencilState* stencil);

struct NvidiaMipImage;
const struct NvidiaMipImage* createGm206MipImage(struct List* boards, struct BoardInfo* board,
    UWORD width, UWORD height, UWORD levels);
BOOL uploadGm206MipLevel(struct List* boards, const struct NvidiaMipImage* image, UWORD level,
    const void* rgba, ULONG pitch);
void deleteGm206MipImage(struct List* boards, const struct NvidiaMipImage* image);

struct NvidiaVertexStream;
struct NvidiaStreamBatchDraw;
struct NvidiaVertexStream* createGm206VertexStream(struct List* boards, const struct RenderInfo* surface,
    const FLOAT* attributes, ULONG rows);
void deleteGm206VertexStream(struct List* boards, const struct NvidiaVertexStream* stream);
LONG drawGm206StreamBatch(struct List* boards, const struct NvidiaStreamBatchDraw* draws, ULONG count);

struct NvidiaBatchFence;
LONG queueGm206StreamBatch(struct List* boards, const struct NvidiaStreamBatchDraw* draws, ULONG count,
    struct NvidiaBatchFence* fence);
LONG getGm206Fence(struct List* boards, const struct NvidiaBatchFence* fence, BOOL wait);
LONG queueGm206Clear(struct List* boards, const struct G84RenderCommand* clear,
    const struct NvidiaStencilState* stencil, struct NvidiaBatchFence* fence);
LONG queueGm206Store(struct List *boards, const struct G84RenderCommand *command, struct NvidiaBatchFence *fence);
struct NvidiaRasterState;
LONG drawGm206RasterBatch(struct List* boards, const struct NvidiaStreamBatchDraw* draws, ULONG count,
    const struct NvidiaRasterState* const* raster, struct NvidiaBatchFence* fence);
