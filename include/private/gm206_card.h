/* SPDX-License-Identifier: MPL-2.0 */
#pragma once

#include <exec/lists.h>
#include <exec/types.h>

#define GM206_BOARD_NAME "GTX 960"

struct Gm206Card;
struct BoardInfo;
struct ExecBase;

struct Gm206Card* findGm206Board(struct List* boards, struct BoardInfo* board);
BOOL findGm206Card(struct List* boards, struct BoardInfo* board, struct ExecBase* SysBase);
unsigned gm206ClockCount(const struct Gm206Card* card);
BOOL initGm206Card(struct Gm206Card* card);
BOOL releaseGm206Cards(struct List* boards, struct ExecBase* SysBase);
