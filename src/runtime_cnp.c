/* Create and Play: other players' custom racers in online lobbies, VRChat style.
 *
 * The lobby's customization message names each player's racer (DriverDonald) and the game loads it
 * from /app0/archives/<racer>.pak. src/runtime_online_mode.c's receiver (peer_customization) asks
 * runtime_cnp_peer_racer() what to show for another player's racer:
 *
 *   - one of the game's own racers (BB_KNOWN_HEROES): itself, always;
 *   - a custom racer this game has (installed, or fetched earlier by the lobby cache): itself, unless
 *     the player chose "fallback racers in public lobbies" (BB_CNP_PUBLIC_CUSTOM=fallback) and this
 *     is a public match: then its fallback;
 *   - a custom racer this game lacks: its fallback (a lobby waits forever for an archive that is not
 *     here), and its name goes to BB_CNP_MISSED: scripts/cnp_client.py `lobby --watch` looks it up
 *     on the hub and, for content the hub marks lobby-safe, downloads it for the next session.
 *
 * A racer's fallback is the one its uploader chose on the hub (BB_CNP_FALLBACKS, "racer=fallback"
 * lines written by the client, read again when they change), else BB_CNP_DEFAULT_FALLBACK, else
 * DriverCrash. A fallback is always one of the game's own racers, spelled as the game spells it. */
#define _POSIX_C_SOURCE 200809L
#include "runtime_cnp.h"
#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define CNP_MAX_RACERS 512
#define CNP_NAME 40
#define CNP_MISSED 64

struct cnp_pair { char racer[CNP_NAME], fallback[CNP_NAME]; };
static struct cnp_pair table[CNP_MAX_RACERS];
static int table_count;
static time_t table_mtime;
static long long table_size = -1;
static time_t table_checked;
static char missed[CNP_MISSED][CNP_NAME];
static int missed_count;
static char answer[CNP_NAME];
static pthread_mutex_t cnp_lock = PTHREAD_MUTEX_INITIALIZER;

static int same_name(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return 0;
    return 1;
}

/* The racer as the game spells it in a comma list ("DriverCrash,DriverCoco"), or NULL. */
static const char *in_list(const char *list, const char *name, char *out, size_t size) {
    if (!list || !name || !*name) return NULL;
    const size_t length = strlen(name);
    for (const char *at = list; *at;) {
        const char *end = strchr(at, ',');
        const size_t n = end ? (size_t)(end - at) : strlen(at);
        if (n == length && same_name(at, name, n) && n < size) {
            memcpy(out, at, n);
            out[n] = 0;
            return out;
        }
        if (!end) break;
        at = end + 1;
    }
    return NULL;
}

int runtime_cnp_stock_racer(const char *racer) {
    char spelled[CNP_NAME];
    const char *list = getenv("BB_KNOWN_HEROES");
    if (!list || !*list) return 1; /* no list (offline): every racer is the game's own */
    return in_list(list, racer, spelled, sizeof spelled) != NULL;
}

static void load_table(void) {
    const char *path = getenv("BB_CNP_FALLBACKS");
    if (!path || !*path) return;
    const time_t now = time(NULL);
    if (now == table_checked) return; /* at most once a second */
    table_checked = now;
    struct stat st;
    if (stat(path, &st) != 0) return;
    if (st.st_mtime == table_mtime && (long long)st.st_size == table_size) return;
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[128];
    int count = 0;
    while (count < CNP_MAX_RACERS && fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        char *value = eq + 1;
        value[strcspn(value, "\r\n")] = 0;
        if (!*line || !*value || strlen(line) >= CNP_NAME || strlen(value) >= CNP_NAME) continue;
        snprintf(table[count].racer, CNP_NAME, "%s", line);
        snprintf(table[count].fallback, CNP_NAME, "%s", value);
        ++count;
    }
    fclose(f);
    table_count = count;
    table_mtime = st.st_mtime;
    table_size = (long long)st.st_size;
}

/* The fallback of `racer`, spelled as the game spells it, into answer. */
static const char *fallback_of(const char *racer) {
    const char *list = getenv("BB_KNOWN_HEROES");
    load_table();
    for (int i = 0; i < table_count; ++i) {
        const size_t n = strlen(table[i].racer);
        if (n == strlen(racer) && same_name(table[i].racer, racer, n) &&
            in_list(list, table[i].fallback, answer, sizeof answer))
            return answer;
    }
    const char *chosen = getenv("BB_CNP_DEFAULT_FALLBACK");
    if (chosen && in_list(list, chosen, answer, sizeof answer)) return answer;
    return "DriverCrash";
}

static void note_missed(const char *racer) {
    for (int i = 0; i < missed_count; ++i)
        if (strlen(missed[i]) == strlen(racer) && same_name(missed[i], racer, strlen(racer))) return;
    if (missed_count == CNP_MISSED || strlen(racer) >= CNP_NAME) return;
    snprintf(missed[missed_count++], CNP_NAME, "%s", racer);
    const char *path = getenv("BB_CNP_MISSED");
    FILE *f = path && *path ? fopen(path, "a") : NULL;
    if (!f) return;
    fprintf(f, "%s\n", racer);
    fclose(f);
}

int runtime_cnp_public_fallback(void) {
    const char *mode = getenv("BB_CNP_PUBLIC_CUSTOM");
    return mode && !strcmp(mode, "fallback");
}

const char *runtime_cnp_peer_racer(const char *racer, int available, int public_match) {
    if (!racer || !*racer || runtime_cnp_stock_racer(racer)) return NULL;
    const char *shown = NULL;
    pthread_mutex_lock(&cnp_lock);
    if (!available) {
        note_missed(racer);
        shown = fallback_of(racer);
    } else if (public_match && runtime_cnp_public_fallback()) {
        shown = fallback_of(racer);
    }
    pthread_mutex_unlock(&cnp_lock);
    return shown;
}

void runtime_cnp_roster(const char names[][24], int count) {
    static char last[1024];
    char text[1024];
    size_t used = 0;
    text[0] = 0;
    for (int i = 0; i < count && used + 26 < sizeof text; ++i)
        if (names[i][0]) used += (size_t)snprintf(text + used, sizeof text - used, "%.23s\n", names[i]);
    pthread_mutex_lock(&cnp_lock);
    const int changed = strcmp(text, last) != 0;
    if (changed) snprintf(last, sizeof last, "%s", text);
    pthread_mutex_unlock(&cnp_lock);
    const char *path = getenv("BB_CNP_ROSTER");
    if (!changed || !path || !*path) return;
    FILE *f = fopen(path, "w");
    if (!f) return;
    fputs(text, f);
    fclose(f);
}
