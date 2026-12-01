/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "gm206.h"
#include "gm206_firmware.h"
#include "gm206_gr_firmware.h"

struct Gm206Gr {
    uint32_t context_bytes, zcull_bytes, perfmon_bytes;
    uint8_t gpcs, tpcs[2], total_tpcs, row_offset, tiles[8];
    bool powered;
};

// Exclusive owner only. The device must be a cold, unclaimed GM206 GR engine.
bool prepareGm206Gr(struct Gm206Gr* gr, const struct Gm206HdmiIo* io, const struct Gm206Blob* nonctx,
    const struct Gm206GrConfig* config, const uint8_t* rom);

// The signed ACR loader must have bootstrapped FECS and GPCCS before this call.
bool startGm206GrContextControl(struct Gm206Gr* gr, const struct Gm206HdmiIo* io);

// First stop all channels and unload the protected firmware.
bool powerDownGm206Gr(struct Gm206Gr* gr, const struct Gm206HdmiIo* io);
