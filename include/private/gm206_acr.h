/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include "gm206_gr_firmware.h"
#include "gm206_vm.h"
#include "gm206_vram.h"

struct Gm206AcrSize {
    uint32_t vram, staging;
};

enum Gm206AcrStage {
    GM206_ACR_IDLE, GM206_ACR_PMU_RESET, GM206_ACR_PMU_CONFIG,
    GM206_ACR_INSTANCE_BIND, GM206_ACR_INSTANCE_ACK, GM206_ACR_PMU_BOOT,
    GM206_ACR_PMU_REPLY, GM206_ACR_REGION_CHECK
};

struct Gm206Acr {
    const struct Gm206Preos* preos;
    struct Gm206Bootloader boot;
    struct Gm206Vm vm;
    uint64_t physical_end;
    uint32_t instance, wpr, wpr_size, mailbox, mailbox1;
    enum Gm206AcrStage stage;
    uint32_t load[19], unload[19];
    bool owned, active, preos_running;
};

bool sizeGm206Acr(const struct Gm206Blob files[GM206_GR_FILE_COUNT], struct Gm206AcrSize* size);

// The card's exclusive owner supplies a separate, 256 KiB aligned BAR1 range
// in normal VRAM and a stopped PMU, or its own PRE_OS saved at cold POST.
// Keep the PRE_OS image and the ACR bootloader bytes available
// until close. Serialize open/close with PMU operations and WPR inspection.
bool openGm206Acr(struct Gm206Acr* acr, const struct Gm206HdmiIo* io, const struct Gm206Memory* memory,
    struct Gm206VramRange owned, const struct Gm206Blob files[GM206_GR_FILE_COUNT], uint8_t* staging, uint32_t capacity);

// Stop graphics clients before unload. If owned remains set after any failure,
// retain the allocation, mappings and firmware for a later close.
bool closeGm206Acr(struct Gm206Acr* acr, const struct Gm206HdmiIo* io);
