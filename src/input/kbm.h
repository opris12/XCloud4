/* SPDX-License-Identifier: GPL-3.0-only */
#pragma once
#include "gamepad.h"

/* USB keyboard and mouse translated into the virtual Xbox pad.
 * Poll once per main loop (also outside a match, so stale motion is drained),
 * then apply to the frame that is about to be sent to the game. */
void x4_kbm_poll(uint64_t now_us);
void x4_kbm_apply(X4GamepadFrame *frame);
