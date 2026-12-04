/* The reload after new content (src/runtime_quick_start.c): Cross only on the legal and title screens, never
 * once the main menu has the focus, and nothing at all on an ordinary start. SPDX-License-Identifier: GPL-2.0-or-later */
#define _POSIX_C_SOURCE 200809L
#include "runtime_quick_start.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static int failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static void wait_ms(long ms) {
    struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&t, NULL);
}

/* Cross pressed at some point within ms, sampled every 10 ms as a game reads its pad. */
static int pressed_within(long ms) {
    int pressed = 0;
    for (long t = 0; t < ms; t += 10) {
        if (runtime_quick_start_buttons() & 0x4000u) pressed = 1;
        wait_ms(10);
    }
    return pressed;
}

int main(void) {
    setenv("BB_QUICK_START", "1", 1);
    CHECK(runtime_quick_start());
    CHECK(!pressed_within(300));                                   /* nothing before a known screen */
    runtime_quick_start_focus("Scripts.Graph.Legal_Root");
    CHECK(!pressed_within(1300));                                  /* the legal screen's first moment */
    CHECK(pressed_within(500));                                    /* then a press (1.5 s) */
    runtime_quick_start_focus("Scripts.Graph.LoadingScreen_Octane_Idle");
    runtime_quick_start_focus("Scripts.Graph.Octane_Subtitles_Root");
    runtime_quick_start_focus("Scripts.Graph.Octane_StartScreen_Menu_Root");
    runtime_quick_start_focus("Scripts.Graph.Octane_StartScreen_Menu_PressStart_Root"); /* longer than the log shows */
    CHECK(!pressed_within(900));                                   /* the title screen's first moment */
    CHECK(pressed_within(400));                                    /* then a press (1 s) */
    CHECK(!pressed_within(3000));                                  /* the next only 4 s later */
    runtime_quick_start_focus("Scripts.Graph.Octane_Some_Other_Screen");   /* unexpected: no more presses */
    CHECK(!pressed_within(500));
    runtime_quick_start_focus("Scripts.Graph.common_Menu_RightBackground"); /* the main menu, from any state */
    CHECK(!pressed_within(2000));                                  /* never again */
    runtime_quick_start_focus("Scripts.Graph.Octane_StartScreen_Menu_PressStart");
    CHECK(!pressed_within(1500));                                  /* even back on the title screen */
    if (failures) return 1;
    puts("quick start: ok");
    return 0;
}
