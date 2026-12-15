#ifndef BM_NYLOTTERY_CMD_H
#define BM_NYLOTTERY_CMD_H

// The nylottery plugin's command surface: lotto, and its powerball /
// megamillions leaves. Pure presentation — fetching and validation stay
// in nylottery.c, the service half of the same .so, which raises and
// lowers this surface from its own lifecycle.

#include <stdbool.h>

bool nylottery_cmd_register(void);
void nylottery_cmd_unregister(void);

#ifdef NYLOTTERY_CMD_INTERNAL

#include "alloc.h"
#include "clam.h"
#include "cmd.h"
#include "colors.h"
#include "common.h"
#include "method.h"
#include "namespace.h"

#include "nylottery_api.h"

#define NYLOTTERY_CMD_CTX      NYLOTTERY_CTX ".cmd"
#define NYLOTTERY_CMD_LINE_SZ  320
#define NYLOTTERY_CMD_BALLS_SZ 96    // five balls, the special, colour codes
#define NYLOTTERY_CMD_USAGE    "lotto [powerball|megamillions]"

// One lotto ask, fanned out to every game it names and joined back so
// the lines always land in game order. `pending` counts the games still
// out; whichever completion takes it to zero renders and frees. Each
// completion writes only its own game's slots, and the acq_rel
// decrement publishes them to that last one.
typedef struct
{
  cmd_ctx_t        ctx;
  method_msg_t     msg;
  uint32_t         pending;
  bool             want[NYLOTTERY_GAME__COUNT];
  bool             have[NYLOTTERY_GAME__COUNT];
  nylottery_draw_t draw[NYLOTTERY_GAME__COUNT];
} nylottery_cmd_req_t;

// How each game is dressed on the line: the colour of its own ball, and
// what its multiplier is called.
typedef struct
{
  const char *special_color;
  const char *multiplier_name;
} nylottery_cmd_style_t;

static const nylottery_cmd_style_t nylottery_cmd_styles[NYLOTTERY_GAME__COUNT] = {
  [NYLOTTERY_POWERBALL]    = { CLR_RED,    "Power Play" },
  [NYLOTTERY_MEGAMILLIONS] = { CLR_YELLOW, "Megaplier"  },
};

static const char *const nylottery_cmd_wdays[7] = {
  "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat",
};

static const char *const nylottery_cmd_months[12] = {
  "Jan", "Feb", "Mar", "Apr", "May", "Jun",
  "Jul", "Aug", "Sep", "Oct", "Nov", "Dec",
};

static void nylottery_cmd_fmt_line(const nylottery_line_t *, const char *,
    char *, size_t);
static void nylottery_cmd_emit(const cmd_ctx_t *, nylottery_game_t,
    const nylottery_draw_t *);
static void nylottery_cmd_settle(nylottery_cmd_req_t *, nylottery_game_t,
    const nylottery_draw_t *);
static void nylottery_cmd_done(nylottery_game_t, const nylottery_draw_t *,
    void *);
static void nylottery_cmd_start(const cmd_ctx_t *, bool, bool);
static void nylottery_cmd_all(const cmd_ctx_t *);
static void nylottery_cmd_powerball(const cmd_ctx_t *);
static void nylottery_cmd_megamillions(const cmd_ctx_t *);

// ----------------------------------------------------------------------
// Registration tables
// ----------------------------------------------------------------------

static const cmd_nl_slot_t nylottery_nl_slots[] = {
  { .name = "game", .type = CMD_NL_ARG_FREE, .flags = CMD_NL_SLOT_OPTIONAL },
};

static const cmd_nl_example_t nylottery_nl_examples[] = {
  { .utterance  = "what were the powerball numbers last night",
    .invocation = "/lotto powerball" },
  { .utterance  = "did anybody hit the mega millions? what came up",
    .invocation = "/lotto megamillions" },
  { .utterance  = "what are the lottery numbers",
    .invocation = "/lotto" },
};

static const cmd_nl_t nylottery_nl = {
  .when          = "User asks for winning lottery numbers — Powerball, "
                   "Mega Millions, or the lottery in general.",
  .syntax        = "/lotto | /lotto powerball | /lotto megamillions",
  .slots         = nylottery_nl_slots,
  .slot_count    = (uint8_t)(sizeof(nylottery_nl_slots)
                             / sizeof(nylottery_nl_slots[0])),
  .examples      = nylottery_nl_examples,
  .example_count = (uint8_t)(sizeof(nylottery_nl_examples)
                             / sizeof(nylottery_nl_examples[0])),
};

static const char nylottery_help[] =
    "The most recent winning numbers, from the New York Lottery's\n"
    "open data (data.ny.gov). Both games are multi-state, so the\n"
    "numbers are the same everywhere they are sold.\n"
    "\n"
    "  lotto                    both games\n"
    "  lotto powerball    (pb)  Powerball, Power Play, Double Play\n"
    "  lotto megamillions (mm)  Mega Millions\n"
    "\n"
    "The coloured number is the game's own ball. Results usually\n"
    "appear the morning after a draw. Since April 2025 each Mega\n"
    "Millions ticket carries its own multiplier and none is drawn, so\n"
    "none is shown for it.\n"
    "\n"
    "Examples:\n"
    "  lotto\n"
    "  lotto pb";

static const cmd_decl_t nylottery_decl = {
  .module      = NYLOTTERY_CTX,
  .name        = "lotto",
  .usage       = NYLOTTERY_CMD_USAGE,
  .description = "Latest Powerball and Mega Millions winning numbers",
  .help_long   = nylottery_help,
  .group       = NAMESPACE_GROUP_EVERYONE,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = nylottery_cmd_all,
  .nl          = &nylottery_nl,
};

static const cmd_decl_t nylottery_powerball_decl = {
  .module      = NYLOTTERY_CTX,
  .name        = "powerball",
  .usage       = "lotto powerball",
  .description = "Latest Powerball numbers",
  .group       = NAMESPACE_GROUP_EVERYONE,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = nylottery_cmd_powerball,
  .parent_path = "lotto",
  .abbrev      = "pb",
};

static const cmd_decl_t nylottery_megamillions_decl = {
  .module      = NYLOTTERY_CTX,
  .name        = "megamillions",
  .usage       = "lotto megamillions",
  .description = "Latest Mega Millions numbers",
  .group       = NAMESPACE_GROUP_EVERYONE,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = nylottery_cmd_megamillions,
  .parent_path = "lotto",
  .abbrev      = "mm",
};

#endif // NYLOTTERY_CMD_INTERNAL

#endif // BM_NYLOTTERY_CMD_H
