/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "gm206_gr.h"
#include "gm206_vm.h"
#include "gm206_vram.h"

enum { GM206_ASYNC_SLOTS = 8, GM206_WIDE_SLOT_BYTES = 320 * 1024 };

struct Gm206GrContext {
    struct Gm206Vm vm;
    uint32_t instance, queue, tables, image, patches, scratch;
    uint64_t image_va, entries_va, scratch_va;
    uint32_t upload_queue;
    uint64_t upload_entries_va;
    uint32_t patch_count;
    bool bound, ready;
    uint16_t legacy_front_face;
};

// Includes the firmware-sized image, global graphics buffers, one private
// channel, and its offscreen working memory. Zero means unsupported geometry.
uint32_t sizeGm206GrContext(const struct Gm206Gr* gr, unsigned big_page_shift, struct Gm206VramRange pixels);

// The card owner supplies an unoccupied BAR1 range and exclusive FECS access.
// On a bind or save timeout keep the range pinned until GR is quiesced.
bool buildGm206GrContext(struct Gm206GrContext* context, const struct Gm206Gr* gr,
    const struct Gm206HdmiIo* io, const struct Gm206Memory* memory, struct Gm206VramRange owned, struct Gm206VramRange pixels,
    const struct Gm206Blob files[GM206_GR_FILE_COUNT]);
