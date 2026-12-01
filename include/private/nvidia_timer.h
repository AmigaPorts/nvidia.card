/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <devices/timer.h>

struct NvidiaTimer {
    struct timerequest request;
    ULONG frequency;
};

void delayNvidiaUs(void* context, unsigned us);
