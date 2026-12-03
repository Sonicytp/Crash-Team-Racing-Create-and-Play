/* Create and Play: other players' custom racers in online lobbies (src/runtime_cnp.c). */
#ifndef RUNTIME_CNP_H
#define RUNTIME_CNP_H

#ifdef __cplusplus
extern "C" {
#endif

/* What to show for another player's racer `racer`: NULL to keep it, else one of the game's own
 * racers (a pointer valid until the next call). available: its archive is in this game;
 * public_match: a public (matchmaking) lobby. */
const char *runtime_cnp_peer_racer(const char *racer, int available, int public_match);
/* 1 for one of the game's own racers (BB_KNOWN_HEROES), or for any racer when there is no list. */
int runtime_cnp_stock_racer(const char *racer);
/* 1 when custom racers show as their fallback in public lobbies (BB_CNP_PUBLIC_CUSTOM=fallback). */
int runtime_cnp_public_fallback(void);
/* The online room's players, for the lobby cache (BB_CNP_ROSTER; written only when it changes). */
void runtime_cnp_roster(const char names[][24], int count);

#ifdef __cplusplus
}
#endif
#endif
