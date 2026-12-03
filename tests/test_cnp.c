/* Create and Play's lobby racers (src/runtime_cnp.c): which racer another player's custom racer shows as. */
#define _POSIX_C_SOURCE 200809L
#include "runtime_cnp.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static char dir[] = "/tmp/cnp-test-XXXXXX";

static void write_file(const char *name, const char *text) {
    char path[256];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "w");
    assert(f);
    fputs(text, f);
    fclose(f);
}

static void read_file(const char *name, char *out, size_t size) {
    char path[256];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "r");
    out[0] = 0;
    if (!f) return;
    size_t n = fread(out, 1, size - 1, f);
    out[n] = 0;
    fclose(f);
}

static void set(const char *key, const char *name) {
    char path[256];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    setenv(key, path, 1);
}

int main(void) {
    assert(mkdtemp(dir));
    /* Offline (no racer list): nothing is changed. */
    unsetenv("BB_KNOWN_HEROES");
    assert(runtime_cnp_peer_racer("DriverDonald", 0, 0) == NULL);

    setenv("BB_KNOWN_HEROES", "DriverCoco,DriverCortex,DriverCrash,DriverSmallNorm", 1);
    set("BB_CNP_FALLBACKS", "fallbacks.txt");
    set("BB_CNP_MISSED", "missed.txt");
    set("BB_CNP_ROSTER", "roster.txt");
    write_file("fallbacks.txt", "driverdonald=drivercoco\ndrivergoofy=drivernotreal\n");
    unsetenv("BB_CNP_PUBLIC_CUSTOM");
    unsetenv("BB_CNP_DEFAULT_FALLBACK");

    /* The game's own racers always stay, whatever their spelling. */
    assert(runtime_cnp_peer_racer("DriverCrash", 1, 1) == NULL);
    assert(runtime_cnp_peer_racer("drivercoco", 0, 0) == NULL);
    /* A custom racer this game has stays in private and public lobbies by default. */
    assert(runtime_cnp_peer_racer("DriverDonald", 1, 0) == NULL);
    assert(runtime_cnp_peer_racer("DriverDonald", 1, 1) == NULL);
    /* One it lacks: the uploader's fallback, spelled as the game spells it; noted once. */
    assert(!strcmp(runtime_cnp_peer_racer("DriverDonald", 0, 0), "DriverCoco"));
    assert(!strcmp(runtime_cnp_peer_racer("DRIVERDONALD", 0, 1), "DriverCoco"));
    /* A fallback that is not one of the game's racers, or no entry: the default, then Crash. */
    assert(!strcmp(runtime_cnp_peer_racer("DriverGoofy", 0, 0), "DriverCrash"));
    setenv("BB_CNP_DEFAULT_FALLBACK", "drivercortex", 1);
    assert(!strcmp(runtime_cnp_peer_racer("DriverMickey", 0, 0), "DriverCortex"));
    setenv("BB_CNP_DEFAULT_FALLBACK", "DriverMickey", 1); /* not the game's: ignored */
    assert(!strcmp(runtime_cnp_peer_racer("DriverMickey", 0, 0), "DriverCrash"));
    char text[512];
    read_file("missed.txt", text, sizeof text);
    assert(!strcmp(text, "DriverDonald\nDriverGoofy\nDriverMickey\n"));

    /* "Fallback racers in public lobbies": custom racers this game has change in public lobbies only. */
    setenv("BB_CNP_PUBLIC_CUSTOM", "fallback", 1);
    assert(runtime_cnp_public_fallback());
    assert(!strcmp(runtime_cnp_peer_racer("DriverDonald", 1, 1), "DriverCoco"));
    assert(runtime_cnp_peer_racer("DriverDonald", 1, 0) == NULL);
    assert(runtime_cnp_peer_racer("DriverCrash", 1, 1) == NULL);

    /* The table is read again when the client changes it. */
    sleep(1);
    write_file("fallbacks.txt", "driverdonald=drivercortex\n");
    sleep(1);
    assert(!strcmp(runtime_cnp_peer_racer("DriverDonald", 1, 1), "DriverCortex"));

    /* The room's roster, written only when it changes. */
    const char names[3][24] = {"player_1", "", "friend_2"};
    runtime_cnp_roster(names, 3);
    read_file("roster.txt", text, sizeof text);
    assert(!strcmp(text, "player_1\nfriend_2\n"));
    puts("cnp: ok");
    return 0;
}
