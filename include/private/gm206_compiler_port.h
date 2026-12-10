/* SPDX-License-Identifier: MIT */
#ifndef GM206_COMPILER_PORT_H
#define GM206_COMPILER_PORT_H

#include <exec/ports.h>
#include <exec/types.h>

enum {
    GM206_COMPILE = 1,
    GM206_QUIT
};

struct Gm206CompilerMessage {
    struct Message message;
    ULONG operation;
    LONG result;

    /* Synchronous COMPILE borrows the CLI argument vector, including argv[0],
     * and the absolute diagnostic path until ReplyMsg. A one-way QUIT is a
     * complete message allocated with AllocVec and transferred to the worker. */
    ULONG argc;
    const char *args[6];
    const char *log_path;
};

#endif
