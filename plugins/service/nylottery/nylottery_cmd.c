// botmanager — MIT
// nylottery command surface: lotto, the latest Powerball and Mega Millions numbers
#define NYLOTTERY_INTERNAL
#define NYLOTTERY_CMD_INTERNAL
#include "nylottery_cmd.h"

#include <stdio.h>
#include <string.h>

// ----------------------------------------------------------------------
// Rendering
// ----------------------------------------------------------------------

// "07 23 29 64 66 23", the game's own ball in its colour.
static void
nylottery_cmd_fmt_line(const nylottery_line_t *line, const char *color,
    char *buf, size_t sz)
{
  const uint8_t *w = line->white;

  snprintf(buf, sz, "%02u %02u %02u %02u %02u %s" CLR_BOLD "%02u" CLR_RESET,
      w[0], w[1], w[2], w[3], w[4], color, line->special);
}

// One line per game. `draw` NULL is a fetch that failed; why is in the
// nylottery log, and the room only needs to know there is no answer.
static void
nylottery_cmd_emit(const cmd_ctx_t *ctx, nylottery_game_t game,
    const nylottery_draw_t *draw)
{
  const nylottery_cmd_style_t *style = &nylottery_cmd_styles[game];
  char                         line[NYLOTTERY_CMD_LINE_SZ];
  char                         balls[NYLOTTERY_CMD_BALLS_SZ];
  char                         dp[NYLOTTERY_CMD_BALLS_SZ];
  char                         mult[32];
  char                         extra[NYLOTTERY_CMD_BALLS_SZ + 32];

  if(draw == NULL)
  {
    snprintf(line, sizeof(line),
        CLR_BOLD "%s" CLR_RESET ": the latest draw is unavailable right now",
        nylottery_game_name(game));
    cmd_reply(ctx, line);
    return;
  }

  nylottery_cmd_fmt_line(&draw->line, style->special_color, balls,
      sizeof(balls));

  mult[0] = '\0';

  if(draw->multiplier > 0)
    snprintf(mult, sizeof(mult), "  " CLR_GRAY "%s" CLR_RESET " %ux",
        style->multiplier_name, draw->multiplier);

  extra[0] = '\0';

  if(draw->has_double_play)
  {
    nylottery_cmd_fmt_line(&draw->double_play, style->special_color, dp,
        sizeof(dp));
    snprintf(extra, sizeof(extra), "  " CLR_GRAY "Double Play" CLR_RESET
        " %s", dp);
  }

  snprintf(line, sizeof(line),
      CLR_BOLD "%s" CLR_RESET "  " CLR_GRAY "%s %s %u" CLR_RESET "  %s%s%s",
      nylottery_game_name(game), nylottery_cmd_wdays[draw->wday],
      nylottery_cmd_months[draw->month - 1], draw->day, balls, mult, extra);
  cmd_reply(ctx, line);
}

// ----------------------------------------------------------------------
// Fan-out and join
// ----------------------------------------------------------------------

// Record one game's outcome; the last game in renders every line in
// game order and frees the ask. Reached from a curl completion, or from
// the submitting thread for a game that never got airborne.
static void
nylottery_cmd_settle(nylottery_cmd_req_t *r, nylottery_game_t game,
    const nylottery_draw_t *draw)
{
  if(draw != NULL)
  {
    r->draw[game] = *draw;
    r->have[game] = true;
  }

  if(__atomic_sub_fetch(&r->pending, 1, __ATOMIC_ACQ_REL) != 0)
    return;

  for(size_t g = 0; g < NYLOTTERY_GAME__COUNT; g++)
    if(r->want[g])
      nylottery_cmd_emit(&r->ctx, (nylottery_game_t)g,
          r->have[g] ? &r->draw[g] : NULL);

  mem_free(r);
}

static void
nylottery_cmd_done(nylottery_game_t game, const nylottery_draw_t *draw,
    void *user_data)
{
  nylottery_cmd_settle((nylottery_cmd_req_t *)user_data, game, draw);
}

// Submit every wanted game. `want` is read from the locals, never from
// `r`: once the last game is airborne its completion may already have
// freed the ask.
static void
nylottery_cmd_start(const cmd_ctx_t *ctx, bool powerball, bool megamillions)
{
  const bool           want[NYLOTTERY_GAME__COUNT] = {
    [NYLOTTERY_POWERBALL]    = powerball,
    [NYLOTTERY_MEGAMILLIONS] = megamillions,
  };
  nylottery_cmd_req_t *r;

  r = mem_alloc(NYLOTTERY_CMD_CTX, "req", sizeof(*r));
  memset(r, 0, sizeof(*r));
  r->ctx = *ctx;

  if(ctx->msg != NULL)
    r->msg = *ctx->msg;

  r->ctx.msg      = &r->msg;
  r->ctx.args     = NULL;
  r->ctx.username = NULL;
  r->ctx.parsed   = NULL;
  r->ctx.data     = NULL;
  r->pending      = (uint32_t)powerball + (uint32_t)megamillions;
  memcpy(r->want, want, sizeof(want));

  for(size_t g = 0; g < NYLOTTERY_GAME__COUNT; g++)
    if(want[g] && nylottery_latest_async((nylottery_game_t)g,
            nylottery_cmd_done, r) == ASYNC_FAILED_UNDELIVERED)
      nylottery_cmd_settle(r, (nylottery_game_t)g, NULL);
}

// ----------------------------------------------------------------------
// Command bodies
// ----------------------------------------------------------------------

// Bare lotto is both games. Anything after it that core did not resolve
// to a leaf is a game we do not carry.
static void
nylottery_cmd_all(const cmd_ctx_t *ctx)
{
  if(ctx->args != NULL && ctx->args[strspn(ctx->args, " \t")] != '\0')
  {
    cmd_result_set(ctx, CMD_RESULT_REFUSED);
    cmd_reply_usage(ctx, NYLOTTERY_CMD_USAGE);
    return;
  }

  nylottery_cmd_start(ctx, true, true);
}

static void
nylottery_cmd_powerball(const cmd_ctx_t *ctx)
{
  nylottery_cmd_start(ctx, true, false);
}

static void
nylottery_cmd_megamillions(const cmd_ctx_t *ctx)
{
  nylottery_cmd_start(ctx, false, true);
}

// ----------------------------------------------------------------------
// Registration — driven by the service half's plugin lifecycle
// ----------------------------------------------------------------------

bool
nylottery_cmd_register(void)
{
  if(cmd_register(&nylottery_decl) != SUCCESS
      || cmd_register(&nylottery_powerball_decl) != SUCCESS
      || cmd_register(&nylottery_megamillions_decl) != SUCCESS)
  {
    cmd_unregister_path("lotto");
    return(FAIL);
  }

  clam(CLAM_INFO, NYLOTTERY_CMD_CTX, "lotto registered");
  return(SUCCESS);
}

void
nylottery_cmd_unregister(void)
{
  cmd_unregister_path("lotto");
  clam(CLAM_INFO, NYLOTTERY_CMD_CTX, "lotto unregistered");
}
