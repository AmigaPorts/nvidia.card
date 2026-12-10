/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

// Mapped push buffers need neither private VRAM push space nor CPU shadows.
enum { GM206_GR_DMA_PUSH_WORDS = 8192, GM206_RTG_DRAW_BATCH_MAX = 24 };
