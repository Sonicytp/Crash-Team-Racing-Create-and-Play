/* Create and Play's reload after new content: the start that follows goes straight to the main menu
 * (src/runtime_quick_start.c). SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <stdint.h>

/* 1 on the launch that follows the Custom Content screen's reload (BB_QUICK_START=1 from run.py). */
int runtime_quick_start(void);
/* The VSC graph of a menu placeable that gained the focus (src/runtime_public_itemless.c). */
void runtime_quick_start_focus(const char *graph);
/* Buttons (scePadReadState bits) to add to the first controller's sample now: Cross while a press is due. */
uint32_t runtime_quick_start_buttons(void);
