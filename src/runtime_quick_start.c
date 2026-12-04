/* Create and Play's reload after new content: the game comes back on the main menu by itself.
 *
 * Leaving the Custom Content screen after installing something restarts the game (gpu/shim/cnp_content.cpp),
 * run.py prepares the launch again with the new content and sets BB_QUICK_START=1 on it. On that launch:
 *   - the two logo videos are skipped, as with bbport.ini skip_intro=1 (src/runtime_file.c);
 *   - on the legal screen and on the title screen ("Press X"), Cross is pressed for the player on the first
 *     controller: a short press once the screen has been up for a moment, again every few seconds while it
 *     stays (the title screen takes a press only once the save is read), a few times at most. The title
 *     screen's presses are 4 s apart: its way to the main menu took under 2 s, so a second press never
 *     lands as the main menu comes.
 * The screens are told apart by the focus of the game's menus: the VSC graph of each placeable that gains it
 * (src/runtime_public_itemless.c). As the log shows them at start (04/12): Legal_Root, LoadingScreen_Octane_Idle,
 * Octane_Subtitles_Root, Octane_StartScreen_Menu_Root, Octane_StartScreen_Menu_PressStart, then the main menu's
 * (common_Menu_RightBackground...). Once anything else gains the focus after the title screen, or after two
 * minutes, nothing more is pressed: Cross on the main menu would open Adventure.
 * SPDX-License-Identifier: GPL-2.0-or-later */
#define _POSIX_C_SOURCE 200809L
#include "runtime_quick_start.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define BTN_CROSS 0x4000u
#define GIVE_UP_MS 120000u /* from the first controller read */
#define HOLD_MS 120u
#define PRESSES 6

enum { WAITING, LEGAL, TITLE, DONE };
static int screen = WAITING;     /* the screen being pressed through */
static uint64_t screen_at;       /* ms when it gained the focus */
static uint64_t first_read;      /* ms of the first controller read */
static int pressed_count = -1;   /* the presses told in the log on this screen */

static uint64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}

int runtime_quick_start(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("BB_QUICK_START");
        v = e && e[0] == '1';
        if (v) puts("Quick start: new content was added; going straight to the main menu");
    }
    return v;
}

/* Graphs the game shows between the legal screen and the title screen: they leave the state as it is. */
static int on_the_way(const char *graph) {
    static const char *const names[] = {"Scripts.Graph.LoadingScreen_", "Scripts.Graph.Octane_Subtitles_Root",
                                        "Scripts.Graph.Octane_StartScreen_Menu_Root"};
    for (size_t i = 0; i < sizeof names / sizeof *names; ++i)
        if (!strncmp(graph, names[i], strlen(names[i]))) return 1;
    return 0;
}

static void set_screen(int next) {
    int current = __atomic_load_n(&screen, __ATOMIC_ACQUIRE);
    if (current == next || current == DONE) return;
    __atomic_store_n(&screen_at, now_ms(), __ATOMIC_RELEASE);
    __atomic_store_n(&pressed_count, -1, __ATOMIC_RELEASE);
    __atomic_store_n(&screen, next, __ATOMIC_RELEASE);
    if (next == DONE) puts("Quick start: on the main menu; the controller is the player's again");
}

static int starts(const char *graph, const char *prefix) { return !strncmp(graph, prefix, strlen(prefix)); }

/* The title screen's graph by the start of its name: the log prints only 48 characters of it, and an exact
 * match missed it (04/12: no press there, and the main menu waited out the two minutes). */
void runtime_quick_start_focus(const char *graph) {
    if (!graph || !runtime_quick_start() || __atomic_load_n(&screen, __ATOMIC_ACQUIRE) == DONE) return;
    if (starts(graph, "Scripts.Graph.Legal_Root")) set_screen(LEGAL);
    else if (starts(graph, "Scripts.Graph.Octane_StartScreen_Menu_PressStart")) set_screen(TITLE);
    else if (starts(graph, "Scripts.Graph.common_octane_main_menu") ||
             starts(graph, "Scripts.Graph.common_Menu_RightBackground")) set_screen(DONE); /* the main menu */
    else if (on_the_way(graph)) return;
    else if (__atomic_load_n(&screen, __ATOMIC_ACQUIRE) == TITLE) set_screen(DONE); /* past the title screen */
    else set_screen(WAITING); /* something unexpected before it: wait for the title screen */
}

uint32_t runtime_quick_start_buttons(void) {
    if (!runtime_quick_start()) return 0;
    const int current = __atomic_load_n(&screen, __ATOMIC_ACQUIRE);
    if (current == DONE) return 0;
    const uint64_t now = now_ms();
    uint64_t first = __atomic_load_n(&first_read, __ATOMIC_ACQUIRE);
    if (!first) {
        __atomic_store_n(&first_read, now, __ATOMIC_RELEASE);
        first = now;
    }
    if (now - first > GIVE_UP_MS) {
        puts("Quick start: the main menu did not come within two minutes; the controller is the player's again");
        set_screen(DONE);
        return 0;
    }
    if (current != LEGAL && current != TITLE) return 0;
    const uint64_t delay = current == LEGAL ? 1500u : 1000u, period = current == LEGAL ? 2500u : 4000u;
    const uint64_t since = now - __atomic_load_n(&screen_at, __ATOMIC_ACQUIRE);
    if (since < delay) return 0;
    const uint64_t n = (since - delay) / period;
    if (n >= PRESSES || (since - delay) % period >= HOLD_MS) return 0;
    if (__atomic_exchange_n(&pressed_count, (int)n, __ATOMIC_ACQ_REL) != (int)n)
        printf("Quick start: Cross pressed on the %s screen (%d)\n", current == LEGAL ? "legal" : "title", (int)n + 1);
    return BTN_CROSS;
}
