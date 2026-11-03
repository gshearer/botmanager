#ifndef BM_NYLOTTERY_H
#define BM_NYLOTTERY_H

// Internal header for the nylottery service plugin, consumed by
// nylottery.c alone. The public surface is nylottery_api.h.

#ifdef NYLOTTERY_INTERNAL

#include "nylottery_api.h"

#include "alloc.h"
#include "clam.h"
#include "common.h"
#include "curl.h"
#include "json.h"
#include "kv.h"
#include "plugin.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define NYLOTTERY_KV_BASE_URL  "plugin.nylottery.base_url"
#define NYLOTTERY_KV_TIMEOUT   "plugin.nylottery.timeout_secs"

// The base URL is a KV_STR, so this always holds it plus the dataset path.
#define NYLOTTERY_URL_SZ       (KV_STR_SZ + 64)
#define NYLOTTERY_FIELD_SZ     64    // widest field read: a ball list
#define NYLOTTERY_BALL_MAX     99    // the trust bound, not a game matrix

// How each game's dataset spells its row. The two disagree on where the
// game's own ball lives: Powerball appends it to `winning_numbers` as a
// sixth number, Mega Millions carries it in a column of its own.
typedef struct
{
  const char *name;
  const char *dataset;       // Socrata four-by-four id on data.ny.gov
  const char *special_key;   // NULL = sixth number of winning_numbers
  bool        double_play;   // row carries double_play_winning_numbers
} nylottery_game_spec_t;

static const nylottery_game_spec_t nylottery_games[NYLOTTERY_GAME__COUNT] = {
  [NYLOTTERY_POWERBALL] = {
    .name        = "Powerball",
    .dataset     = "d6yy-54nr",
    .special_key = NULL,
    .double_play = true,
  },
  [NYLOTTERY_MEGAMILLIONS] = {
    .name        = "Mega Millions",
    .dataset     = "5xaw-6ayf",
    .special_key = "mega_ball",
    .double_play = false,
  },
};

static const plugin_kv_entry_t nylottery_kv_schema[] = {
  { NYLOTTERY_KV_BASE_URL, KV_STR,    "https://data.ny.gov/resource",
    "Socrata resource root the draw datasets are read from" },
  { NYLOTTERY_KV_TIMEOUT,  KV_UINT32, "10",
    "Per-request timeout in seconds" },
};

// Per-request state bridging the curl completion back to the caller.
typedef struct
{
  nylottery_done_cb_t cb;
  void               *user_data;
  nylottery_game_t    game;
} nylottery_req_t;

static bool nylottery_parse_balls(const char *, uint8_t *, size_t);
static bool nylottery_parse_date(const char *, nylottery_draw_t *);
static bool nylottery_parse_line(struct json_object *, const char *,
    const char *, nylottery_line_t *);
static bool nylottery_parse_row(struct json_object *, nylottery_game_t,
    nylottery_draw_t *);
static bool nylottery_read_draw(const curl_response_t *, nylottery_game_t,
    nylottery_draw_t *);
static void nylottery_curl_done(const curl_response_t *);
static bool nylottery_init(void);
static void nylottery_deinit(void);

#endif // NYLOTTERY_INTERNAL

#endif // BM_NYLOTTERY_H
