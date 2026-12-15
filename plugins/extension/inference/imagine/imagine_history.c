// botmanager — MIT
// The requests imagine has finished: one table row each, and the view of them.

#include "imagine_priv.h"

#include "alloc.h"
#include "bot.h"
#include "clam.h"
#include "colors.h"
#include "db.h"
#include "display.h"
#include "task.h"
#include "util.h"

#include <stdio.h>
#include <string.h>

#define IMG_H_ROWS    10
#define IMG_H_LEAD    2
#define IMG_H_WHEN    6      // "12d23h"
#define IMG_H_WHO     12
#define IMG_H_PICS    4
#define IMG_H_TOOK    6      // "failed"
#define IMG_H_MODEL   (IMG_MODEL_SZ + 8)   // the name and " +3"

// Columns of IMG_H_SELECT, in order.
enum { H_ASKED, H_WHO, H_MODELS, H_DRAWN, H_LEGS, H_SECS, H_PROMPT };

// What one caller may see: $1 the console, which sees everything; else what
// was asked aloud in their namespace ($2), and what they ($3, identified)
// asked privately in the very place they are asking from now ($4).
#define IMG_H_SELECT \
    "SELECT EXTRACT(EPOCH FROM asked)::bigint," \
    " COALESCE(NULLIF(username, ''), nick), models, drawn, legs, secs," \
    " prompt FROM imagine_history" \
    " WHERE $1::boolean OR (ns = $2::text AND (shared" \
    " OR ($3::text <> '' AND username = $3::text AND room = $4::text)))" \
    " ORDER BY id DESC LIMIT $5::int"

// Never fails the plugin: without the table !imagine still draws, and the
// failure is logged here and at every read.
bool
imagine_history_start(void)
{
  (void)db_exec(
      "CREATE TABLE IF NOT EXISTS imagine_history ("
      " id        BIGSERIAL    PRIMARY KEY,"
      " asked     TIMESTAMPTZ  NOT NULL,"
      " ns        TEXT         NOT NULL,"
      " room      TEXT         NOT NULL,"
      " shared    BOOLEAN      NOT NULL,"
      " username  TEXT         NOT NULL,"
      " nick      TEXT         NOT NULL,"
      " models    TEXT         NOT NULL,"
      " drawn     INTEGER      NOT NULL,"
      " legs      INTEGER      NOT NULL,"
      " secs      INTEGER      NOT NULL,"
      " prompt    TEXT         NOT NULL"
      ")", IMG_CMD_CTX);
  return(SUCCESS);
}

// -----------------------------------------------------------------------
// Recording
// -----------------------------------------------------------------------

void
imagine_history_who(const cmd_ctx_t *ctx, img_hist_t *h)
{
  const method_msg_t *m  = ctx->msg;
  const namespace_t  *ns = ctx->bot != NULL ? bot_get_namespace(ctx->bot)
      : ctx->ns;
  method_inst_t      *inst;

  if(ns != NULL)
    strlcpy(h->ns, ns->name, sizeof h->ns);

  if(ctx->username != NULL)
    strlcpy(h->username, ctx->username, sizeof h->username);

  if(m == NULL)
    return;

  strlcpy(h->nick, m->nickname[0] != '\0' ? m->nickname : m->sender,
      sizeof h->nick);

  // By name: a message the chat bridge kept may have outlived its instance.
  // One that is gone, or that speaks aloud, counts as private.
  inst = method_find(m->inst_name);

  if(inst == NULL)
    return;

  snprintf(h->room, sizeof(h->room), "%s/%s", method_inst_kind(inst),
      m->channel);
  h->shared = m->channel[0] != '\0'
      && (method_inst_caps(inst) & METHOD_CAP_SPOKEN) == 0;
  method_release(inst);
}

static void
imagine_history_store(task_t *t)
{
  img_hist_t  *h = t->data;
  char         asked[24];
  char         drawn[12];
  char         legs [12];
  char         secs [12];
  const char  *params[] = { asked, h->ns, h->room, h->shared ? "t" : "f",
      h->username, h->nick, h->models, drawn, legs, secs, h->prompt };
  db_result_t *res = db_result_alloc();

  snprintf(asked, sizeof(asked), "%lld", (long long)h->asked);
  snprintf(drawn, sizeof(drawn), "%u", h->drawn);
  snprintf(legs,  sizeof(legs),  "%u", h->legs);
  snprintf(secs,  sizeof(secs),  "%u", h->secs);

  if(db_query_params("INSERT INTO imagine_history (asked, ns, room, shared,"
      " username, nick, models, drawn, legs, secs, prompt) VALUES"
      " (to_timestamp($1::bigint), $2, $3, $4::boolean, $5, $6, $7, $8::int,"
      " $9::int, $10::int, $11)", params, 11, res) != SUCCESS || !res->ok)
    clam(CLAM_WARN, IMG_CMD_CTX, "history: %s", res->error);

  db_result_free(res);
  mem_free(h);
  t->state = TASK_ENDED;
}

void
imagine_history_add(const img_hist_t *h)
{
  img_hist_t *copy = mem_alloc(IMG_CMD_CTX, "history", sizeof(*copy));

  *copy = *h;

  // An IRC formatting byte in a prompt would colour the rest of its row.
  for(char *p = copy->prompt; *p != '\0'; p++)
    if((unsigned char)*p < 0x20 || *p == 0x7f)
      *p = ' ';

  if(task_add("imagine.history", TASK_THREAD, 200, imagine_history_store,
      copy) == NULL)
    mem_free(copy);
}

// -----------------------------------------------------------------------
// The view
// -----------------------------------------------------------------------

// The model that drew it, and how many more did.
static void
imagine_h_model(const db_result_t *res, uint32_t row, char *out, size_t cap)
{
  char  names[IMG_MODELS_MAX * (IMG_MODEL_SZ + 1)];
  char *rest;
  int   more = 0;

  db_result_copy(names, sizeof(names), res, row, H_MODELS);

  if(names[0] == '\0')
  {
    strlcpy(out, CLR_GRAY "—" CLR_RESET, cap);
    return;
  }

  rest = strchr(names, ',');

  for(const char *p = rest; p != NULL; p = strchr(p + 1, ','))
    more++;

  if(rest != NULL)
    *rest = '\0';

  if(more > 0)
    snprintf(out, cap, CLR_WHITE "%s" CLR_GRAY " +%d" CLR_RESET, names, more);
  else
    snprintf(out, cap, CLR_WHITE "%s" CLR_RESET, names);
}

static void
imagine_h_head(const cmd_ctx_t *ctx, int w_who, int w_model)
{
  char line[IMG_CMD_REPLY_SZ];

  // Indent first, emphasis second: cmd_reply_table_head reads the margin
  // off the head, and a leading colour marker would hide it.
  snprintf(line, sizeof(line), "%*s" CLR_BOLD, IMG_H_LEAD, "");
  imagine_cell(line, sizeof(line), "ago",   IMG_H_WHEN, true);
  imagine_cell(line, sizeof(line), "who",   w_who,      false);
  imagine_cell(line, sizeof(line), "model", w_model,    false);
  imagine_cell(line, sizeof(line), "pics",  IMG_H_PICS, true);
  imagine_cell(line, sizeof(line), "took",  IMG_H_TOOK, true);
  display_cat(line, sizeof(line), "prompt" CLR_RESET);
  cmd_reply_table_head(ctx, line);
}

static void
imagine_h_row(const cmd_ctx_t *ctx, const db_result_t *res, uint32_t row,
    time_t now, int w_who, int w_model)
{
  char    line[IMG_CMD_REPLY_SZ];
  char    cell[IMG_CELL_SZ];
  char    text[IMG_CELL_SZ];
  char    span[UTIL_DURATION_SZ];
  char    who [IMG_CELL_SZ];
  int64_t drawn = db_result_get_i64(res, row, H_DRAWN, 0);
  int64_t legs  = db_result_get_i64(res, row, H_LEGS, 1);
  int     left;

  snprintf(line, sizeof(line), "%*s", IMG_H_LEAD, "");

  util_fmt_duration(now - (time_t)db_result_get_i64(res, row, H_ASKED, now),
      span, sizeof(span));
  snprintf(cell, sizeof(cell), CLR_GRAY "%s" CLR_RESET, span);
  imagine_cell(line, sizeof(line), cell, IMG_H_WHEN, true);

  db_result_copy(text, sizeof(text), res, row, H_WHO);

  // display_fit puts its mark outside the columns it was given.
  display_fit(text, (int)display_vis_len(text) > w_who ? w_who - 1 : w_who,
      who, sizeof(who), "…");
  snprintf(cell, sizeof(cell), CLR_CYAN "%s" CLR_RESET, who);
  imagine_cell(line, sizeof(line), cell, w_who, false);

  imagine_h_model(res, row, cell, sizeof(cell));
  imagine_cell(line, sizeof(line), cell, w_model, false);

  if(drawn < legs && legs > 1)
    snprintf(cell, sizeof(cell), CLR_YELLOW "%d/%d" CLR_RESET, (int)drawn,
        (int)legs);
  else
    snprintf(cell, sizeof(cell), "%d", (int)drawn);

  imagine_cell(line, sizeof(line), cell, IMG_H_PICS, true);

  util_fmt_duration((time_t)db_result_get_i64(res, row, H_SECS, 0), span,
      sizeof(span));

  if(drawn > 0)
    snprintf(cell, sizeof(cell), CLR_GREEN "%s" CLR_RESET, span);
  else
    strlcpy(cell, CLR_RED "failed" CLR_RESET, sizeof cell);

  imagine_cell(line, sizeof(line), cell, IMG_H_TOOK, true);

  // The prompt takes what is left, one column kept for the ellipsis.
  left = DISPLAY_COLS - (int)display_vis_len(line) - 1;
  display_fit(db_result_get(res, row, H_PROMPT), left > 1 ? left : 1, cell,
      sizeof(cell), "…");
  display_cat(line, sizeof(line), cell);
  cmd_reply(ctx, line);
}

void
show_imagine_history_handler(const cmd_ctx_t *ctx)
{
  img_hist_t   me       = { 0 };
  char         rows[12];
  const char  *params[] = { ctx->bot == NULL ? "t" : "f", me.ns, me.username,
      me.room, rows };
  db_result_t *res      = db_result_alloc();
  time_t       now      = time(NULL);
  int          w_who    = 3;
  int          w_model  = 5;

  snprintf(rows, sizeof(rows), "%d", IMG_H_ROWS);
  imagine_history_who(ctx, &me);

  if(db_query_params(IMG_H_SELECT, params, 5, res) != SUCCESS || !res->ok)
  {
    clam(CLAM_WARN, IMG_CMD_CTX, "history: %s", res->error);
    cmd_reply(ctx, "imagine: the history could not be read");
    db_result_free(res);
    return;
  }

  cmd_reply(ctx, CLR_BOLD "imagine" CLR_RESET "  ·  history   " CLR_GRAY
      "the last requests finished, newest first" CLR_RESET);

  if(res->rows == 0)
  {
    cmd_reply(ctx, "  " CLR_GRAY "(nothing drawn yet)" CLR_RESET);
    db_result_free(res);
    return;
  }

  for(uint32_t i = 0; i < res->rows; i++)
  {
    char cell[IMG_H_MODEL + 8];
    int  who = (int)display_vis_len(db_result_get(res, i, H_WHO));
    int  model;

    imagine_h_model(res, i, cell, sizeof(cell));
    model = (int)display_vis_len(cell);

    if(who > w_who)
      w_who = who < IMG_H_WHO ? who : IMG_H_WHO;

    if(model > w_model)
      w_model = model;
  }

  imagine_h_head(ctx, w_who, w_model);

  for(uint32_t i = 0; i < res->rows; i++)
    imagine_h_row(ctx, res, i, now, w_who, w_model);

  db_result_free(res);
}
