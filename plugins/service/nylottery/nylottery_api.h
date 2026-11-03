#ifndef BM_NYLOTTERY_API_H
#define BM_NYLOTTERY_API_H

// Public mechanism API for the nylottery service plugin: the latest
// Powerball and Mega Millions draws, read from the New York State
// Gaming Commission's open-data datasets on data.ny.gov (Socrata, no
// key). Both are multi-state games, so New York's copy of the numbers
// is everybody's.
//
// ⚠ There are no dlsym shims here, on purpose: the only caller is this
// plugin's own command surface (nylottery_cmd.c), linked into the same
// .so. The first consumer in another plugin owes two things at once —
// the shims (giphy_api.h is the shape) and a plugin_unmap_notify
// listener, because a stored completion would then name the caller's
// mapping, which core's quiesce cannot see (PLUGIN.md §Lifecycle
// Contract). Until then core's range test on curl_iter_req_t.cb covers
// every airborne request, since each one names THIS mapping.

#include <stdbool.h>
#include <stdint.h>

#include "async.h"

// The plugin's name: its dlsym handle and the root of its clam contexts.
#define NYLOTTERY_CTX "nylottery"

typedef enum
{
  NYLOTTERY_POWERBALL = 0,
  NYLOTTERY_MEGAMILLIONS,
  NYLOTTERY_GAME__COUNT
} nylottery_game_t;

#define NYLOTTERY_WHITE_BALLS 5

// One played line: five white balls in draw order, plus the game's own
// ball (the Powerball, or the Mega Ball).
typedef struct
{
  uint8_t white[NYLOTTERY_WHITE_BALLS];
  uint8_t special;
} nylottery_line_t;

// One draw. Built only by the service's row parser, which is the trust
// boundary for data.ny.gov: every ball in 1..99, a real calendar date.
//
// Mega Millions has drawn no multiplier since its April 2025 redesign
// (every ticket carries its own), so `multiplier` is 0 on every recent
// Mega Millions draw — and on any Powerball row that omits it. Double
// Play is a Powerball add-on that began in 2021.
typedef struct
{
  nylottery_game_t game;
  uint16_t         year;
  uint8_t          month;           // 1..12
  uint8_t          day;             // 1..31
  uint8_t          wday;            // 0 = Sunday
  nylottery_line_t line;
  uint8_t          multiplier;      // Power Play / Megaplier; 0 = none
  bool             has_double_play;
  nylottery_line_t double_play;
} nylottery_draw_t;

// Completion. `draw` is NULL when the fetch failed for any reason —
// transport, HTTP status, an empty or malformed payload — and the
// reason is logged under NYLOTTERY_CTX; every caller handles those
// alike. `draw` is valid for the callback's duration only.
//
// Fired on the curl worker thread; must be fast and non-blocking.
typedef void (*nylottery_done_cb_t)(nylottery_game_t game,
    const nylottery_draw_t *draw, void *user_data);

#ifdef NYLOTTERY_INTERNAL

// "Powerball", "Mega Millions".
const char *nylottery_game_name(nylottery_game_t game);

// Fetch the most recent draw of `game`.
//
// returns: ASYNC_AIRBORNE once queued, or ASYNC_FAILED_UNDELIVERED —
//          never ASYNC_FAILED_DELIVERED. Every refusal is pre-flight (a
//          NULL callback, an unknown game, curl refusing the submit)
//          and fires nothing, so the caller frees its closure.
async_rc_t nylottery_latest_async(nylottery_game_t game,
    nylottery_done_cb_t cb, void *user_data);

#endif // NYLOTTERY_INTERNAL

#endif // BM_NYLOTTERY_API_H
