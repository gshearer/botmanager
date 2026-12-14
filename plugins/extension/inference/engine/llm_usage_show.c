// botmanager — MIT
// The /show llm usage views: what every service used and cost, over time.

#define LLM_USAGE_INTERNAL
#include "llm_priv.h"
#include "llm_usage_priv.h"
#include "show_priv.h"

#include "colors.h"
#include "db.h"
#include "display.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define USAGE_ROWS        40
#define USAGE_TOP         4       // names on one summary line
#define USAGE_DAYS        30      // a view's window unless one is given
#define USAGE_DAYS_MAX    3650
#define USAGE_NAME_MAX    24

#define USAGE_W_REQ       9
#define USAGE_W_AVG       7
#define USAGE_W_TOKENS    13
#define USAGE_W_CACHED    6
#define USAGE_W_COST      10

typedef struct
{
  char            name[64];
  llm_usage_sum_t sum;
} usage_row_t;

typedef struct
{
  uint32_t    n;
  bool        cut;               // the table holds more rows than fit
  usage_row_t rows[USAGE_ROWS];
} usage_rows_t;

// One way of grouping the table. `expr` and `order` are SQL from this file.
typedef struct
{
  const char *word;              // as typed, and as titled
  const char *head;              // the first column's header
  const char *expr;
  const char *order;
  const char *colour;
} usage_view_t;

#define USAGE_BY_COST  "sum(cost_nano) DESC, sum(tokens_in + tokens_out) DESC," \
                       " sum(requests) DESC"

static const usage_view_t usage_views[] = {
  { "models",   "model",   "model",   USAGE_BY_COST, CLR_WHITE  },
  { "services", "service", "service", USAGE_BY_COST, CLR_CYAN   },
  { "uses",     "use",     "purpose", USAGE_BY_COST, CLR_GREEN  },
  { "days",     "day",     "to_char(day, 'YYYY-MM-DD Dy')",
    "min(day) DESC", CLR_WHITE },
};

enum { USAGE_N_VIEWS = sizeof usage_views / sizeof usage_views[0] };

#define USAGE_SUMS \
  " sum(requests)::bigint, sum(errors)::bigint, sum(tokens_in)::bigint," \
  " sum(tokens_cached)::bigint, sum(tokens_out)::bigint," \
  " sum(ok_ms)::bigint, sum(cost_nano)::bigint, sum(billed_nano)::bigint," \
  " sum(unpriced)::bigint"

static uint64_t
usage_cell(const db_result_t *res, uint32_t row, uint32_t col)
{
  return((uint64_t)db_result_get_i64(res, row, col, 0));
}

// The nine USAGE_SUMS columns, starting at column 1.
static void
usage_sums_read(const db_result_t *res, uint32_t row, llm_usage_sum_t *out)
{
  out->requests      = usage_cell(res, row, 1);
  out->errors        = usage_cell(res, row, 2);
  out->tokens_in     = usage_cell(res, row, 3);
  out->tokens_cached = usage_cell(res, row, 4);
  out->tokens_out    = usage_cell(res, row, 5);
  out->ok_ms         = usage_cell(res, row, 6);
  out->cost_nano     = usage_cell(res, row, 7);
  out->billed_nano   = usage_cell(res, row, 8);
  out->unpriced      = usage_cell(res, row, 9);
}

// Rows are stamped with the daemon's own date, so a window is counted back
// from that and not from the database server's idea of today.
static void
usage_today(char *out, size_t cap)
{
  time_t    now = time(NULL);
  struct tm tm;

  localtime_r(&now, &tm);
  strftime(out, cap, "%Y-%m-%d", &tm);
}

static bool
usage_load(const usage_view_t *view, uint32_t days, usage_rows_t *out)
{
  char         sql[1024];
  char         today[LLM_USAGE_DAY_SZ];
  char         back[16];
  const char  *params[] = { today, back };
  db_result_t *res      = db_result_alloc();
  bool         ok;

  usage_today(today, sizeof today);
  snprintf(back, sizeof back, "%u", days - 1);
  snprintf(sql, sizeof sql, "SELECT %s," USAGE_SUMS " FROM llm_usage"
      " WHERE day >= $1::date - $2::int GROUP BY 1 ORDER BY %s LIMIT %d",
      view->expr, view->order, USAGE_ROWS + 1);

  out->n = 0;
  ok     = db_query_params(sql, params, 2, res) == SUCCESS && res->ok;

  for(uint32_t r = 0; ok && r < res->rows && out->n < USAGE_ROWS; r++)
  {
    usage_row_t *row = &out->rows[out->n++];

    db_result_copy(row->name, sizeof row->name, res, r, 0);
    usage_sums_read(res, r, &row->sum);
  }

  out->cut = ok && res->rows > USAGE_ROWS;
  db_result_free(res);
  return(ok ? SUCCESS : FAIL);
}

// "$12.34", "$0.0123". Four places below a dollar, where one reply lives.
static void
usage_money(uint64_t nano, char *out, size_t cap)
{
  double usd = (double)nano / (double)LLM_USD_NANO;

  if(nano > 0 && usd < 0.0001)
    strlcpy(out, "<$0.0001", cap);

  else
    snprintf(out, cap, usd < 1.0 ? "$%.4f" : "$%.2f", usd);
}

// A "~" says some of it is our estimate. "free" is a price of zero and a
// dash is no price at all, which is every server of our own.
static void
usage_cost_cell(const llm_usage_sum_t *s, char *out, size_t cap)
{
  char money[24];

  if(s->cost_nano > 0)
  {
    usage_money(s->cost_nano, money, sizeof money);
    snprintf(out, cap, "%s" CLR_BOLD "%s" CLR_RESET,
        s->billed_nano < s->cost_nano ? CLR_GRAY "~" CLR_RESET : "", money);
  }

  else if(s->requests > s->errors && s->unpriced == 0)
    strlcpy(out, CLR_GREEN "free" CLR_RESET, cap);

  else
    strlcpy(out, CLR_GRAY "—" CLR_RESET, cap);
}

static void
usage_tokens_cell(char *line, size_t cap, uint64_t n)
{
  char cell[48];

  if(n > 0)
    inf_show_num(n, cell, sizeof cell);

  else
    strlcpy(cell, CLR_GRAY "—" CLR_RESET, sizeof cell);

  inf_show_cell(line, cap, cell, USAGE_W_TOKENS, true);
}

static void
usage_head(const cmd_ctx_t *ctx, const char *first, int w_name)
{
  char line[INF_SHOW_LINE];
  char cell[32];

  strlcpy(line, "  " CLR_BOLD, sizeof line);
  inf_show_cell(line, sizeof(line), first,        w_name,         false);
  inf_show_cell(line, sizeof(line), "requests",   USAGE_W_REQ,    true);
  inf_show_cell(line, sizeof(line), "avg",        USAGE_W_AVG,    true);
  inf_show_cell(line, sizeof(line), "tokens in",  USAGE_W_TOKENS, true);
  inf_show_cell(line, sizeof(line), "cached",     USAGE_W_CACHED, true);
  inf_show_cell(line, sizeof(line), "tokens out", USAGE_W_TOKENS, true);
  strlcpy(cell, "cost", sizeof cell);
  display_align_right(cell, sizeof cell, USAGE_W_COST);
  display_cat(line, sizeof(line), cell);
  display_cat(line, sizeof(line), CLR_RESET);
  cmd_reply_table_head(ctx, line);
}

static void
usage_line(const cmd_ctx_t *ctx, const char *name, const char *colour,
    int w_name, const llm_usage_sum_t *s)
{
  char line[INF_SHOW_LINE];
  char cell[128];
  char fit[96];

  strlcpy(line, "  ", sizeof line);

  if((int)display_vis_len(name) > w_name)
    display_fit(name, w_name - 1, fit, sizeof fit, "…");

  else
    strlcpy(fit, name, sizeof fit);

  snprintf(cell, sizeof(cell), "%s%s" CLR_RESET, colour, fit);
  inf_show_cell(line, sizeof(line), cell, w_name, false);

  inf_show_num(s->requests, cell, sizeof cell);
  inf_show_cell(line, sizeof(line), cell, USAGE_W_REQ, true);

  if(s->requests > s->errors)
    inf_show_ms(s->ok_ms / (s->requests - s->errors), cell, sizeof cell);

  else
    strlcpy(cell, CLR_GRAY "—" CLR_RESET, sizeof cell);

  inf_show_cell(line, sizeof(line), cell, USAGE_W_AVG, true);
  usage_tokens_cell(line, sizeof line, s->tokens_in);

  if(s->tokens_cached > 0)
    snprintf(cell, sizeof(cell), "%.0f%%",
        100.0 * (double)s->tokens_cached / (double)s->tokens_in);

  else
    strlcpy(cell, CLR_GRAY "—" CLR_RESET, sizeof cell);

  inf_show_cell(line, sizeof(line), cell, USAGE_W_CACHED, true);
  usage_tokens_cell(line, sizeof line, s->tokens_out);

  usage_cost_cell(s, cell, sizeof cell);
  display_align_right(cell, sizeof cell, USAGE_W_COST);
  display_cat(line, sizeof(line), cell);
  cmd_reply(ctx, line);
}

static void
usage_sum_add(llm_usage_sum_t *to, const llm_usage_sum_t *s)
{
  to->requests      += s->requests;
  to->errors        += s->errors;
  to->tokens_in     += s->tokens_in;
  to->tokens_cached += s->tokens_cached;
  to->tokens_out    += s->tokens_out;
  to->ok_ms         += s->ok_ms;
  to->cost_nano     += s->cost_nano;
  to->billed_nano   += s->billed_nano;
  to->unpriced      += s->unpriced;
}

// Say which numbers are ours, and name any model that answered on a paid
// service without a price: its cost is missing from every total, and
// nothing else on the view would show it.
static void
usage_foot(const cmd_ctx_t *ctx, const usage_rows_t *models,
    bool estimated)
{
  char line[INF_SHOW_LINE];
  bool first = true;

  if(estimated)
    cmd_reply(ctx, "  " CLR_GRAY "~ estimated from list prices, not from a"
        " bill" CLR_RESET);

  strlcpy(line, "  " CLR_YELLOW "⚠" CLR_RESET " no price set, so not in the"
      " cost: ", sizeof line);

  for(uint32_t i = 0; i < models->n; i++)
  {
    llm_model_t m;
    const char *creds;
    char        key[LLM_KV_KEY_SZ];

    if(models->rows[i].sum.unpriced == 0
        || llm_models_snapshot(models->rows[i].name, &m) != SUCCESS)
      continue;

    snprintf(key, sizeof(key), "llm.service.%s.creds.apikey",
        m.service_name);
    creds = kv_get_creds(key);

    if(creds != NULL && creds[0] != '\0')
      inf_show_join(line, sizeof(line), &first, ", ", m.name);
  }

  if(!first)
    cmd_reply(ctx, line);
}

static void
usage_title(const cmd_ctx_t *ctx, const char *what, const char *right)
{
  char left[96];

  snprintf(left, sizeof(left), CLR_BOLD "llm" CLR_RESET "  ·  %s", what);
  inf_show_title(ctx, left, right);
}

// -----------------------------------------------------------------------
// show llm usage
// -----------------------------------------------------------------------

// Today, a week, a month and all of it, as four rows of one query.
static bool
usage_load_periods(usage_rows_t *out, char *since, size_t since_sz)
{
  static const char sql[] =
      "SELECT p.name," USAGE_SUMS ", (SELECT min(day) FROM llm_usage)"
      " FROM (VALUES (1, 'today', 0), (2, '7 days', 6), (3, '30 days', 29),"
      " (4, 'all time', NULL)) AS p(pos, name, back)"
      " LEFT JOIN llm_usage"
      " ON p.back IS NULL OR day >= $1::date - p.back"
      " GROUP BY p.pos, p.name ORDER BY p.pos";
  char         today[LLM_USAGE_DAY_SZ];
  const char  *params[] = { today };
  db_result_t *res      = db_result_alloc();
  bool         ok;

  usage_today(today, sizeof today);
  ok = db_query_params(sql, params, 1, res) == SUCCESS && res->ok;

  out->n   = 0;
  out->cut = false;

  for(uint32_t r = 0; ok && r < res->rows && out->n < USAGE_ROWS; r++)
  {
    usage_row_t *row = &out->rows[out->n++];

    db_result_copy(row->name, sizeof row->name, res, r, 0);
    usage_sums_read(res, r, &row->sum);
    db_result_copy(since, since_sz, res, r, 10);
  }

  db_result_free(res);
  return(ok ? SUCCESS : FAIL);
}

// "claude $1.20 · grok $0.30"
static void
usage_top_spend(const cmd_ctx_t *ctx, const usage_rows_t *rows)
{
  char val[INF_SHOW_LINE] = "";
  char cell[64];
  char part[160];
  bool first = true;

  for(uint32_t i = 0; i < rows->n && i < USAGE_TOP; i++)
  {
    if(rows->rows[i].sum.cost_nano == 0)
      break;

    usage_cost_cell(&rows->rows[i].sum, cell, sizeof cell);
    snprintf(part, sizeof(part), CLR_CYAN "%s" CLR_RESET " %s",
        rows->rows[i].name, cell);
    inf_show_join(val, sizeof(val), &first, " · ", part);
  }

  inf_show_kv(ctx, "spend", first ? CLR_GRAY "nothing" CLR_RESET : val);
}

// "reply 62% · facts 20%", each a share of every token in the window.
static void
usage_top_tokens(const cmd_ctx_t *ctx, const char *label, const char *colour,
    const usage_rows_t *rows, uint64_t total)
{
  char val[INF_SHOW_LINE] = "";
  char part[160];
  bool first = true;

  if(total == 0)
    return;

  for(uint32_t i = 0; i < rows->n && i < USAGE_TOP; i++)
  {
    const llm_usage_sum_t *s = &rows->rows[i].sum;
    double pct = 100.0 * (double)(s->tokens_in + s->tokens_out)
        / (double)total;

    if(pct < 0.5)
      break;

    snprintf(part, sizeof(part), "%s%s" CLR_RESET " %.0f%%", colour,
        rows->rows[i].name, pct);
    inf_show_join(val, sizeof(val), &first, " · ", part);
  }

  inf_show_kv(ctx, label, val);
}

static void
usage_summary(const cmd_ctx_t *ctx)
{
  static const usage_view_t by_model = { .expr = "model",
      .order = "sum(tokens_in + tokens_out) DESC" };
  static const usage_view_t by_use   = { .expr = "purpose",
      .order = "sum(tokens_in + tokens_out) DESC" };
  static const usage_view_t by_spend = { .expr = "service",
      .order = "sum(cost_nano) DESC" };

  usage_rows_t           periods;
  usage_rows_t           rows;
  const llm_usage_sum_t *month;
  char                   since[24] = "";
  char                   right[48];
  uint64_t               tokens;

  if(usage_load_periods(&periods, since, sizeof since) != SUCCESS
      || periods.n != 4)
  {
    cmd_reply(ctx, "error: database unavailable");
    return;
  }

  snprintf(right, sizeof right, "recorded since %s", since);
  usage_title(ctx, "usage", since[0] != '\0' ? right : "");

  if(periods.rows[3].sum.requests == 0)
  {
    cmd_reply(ctx, "  " CLR_GRAY "nothing recorded yet" CLR_RESET);
    return;
  }

  usage_head(ctx, "period", (int)strlen("all time"));

  for(uint32_t i = 0; i < periods.n; i++)
    usage_line(ctx, periods.rows[i].name, CLR_WHITE, (int)strlen("all time"),
        &periods.rows[i].sum);

  month  = &periods.rows[2].sum;
  tokens = month->tokens_in + month->tokens_out;

  if(month->requests > 0)
  {
    cmd_reply(ctx, "  " CLR_BOLD "last 30 days" CLR_RESET);

    if(usage_load(&by_spend, USAGE_DAYS, &rows) == SUCCESS)
      usage_top_spend(ctx, &rows);

    if(usage_load(&by_use, USAGE_DAYS, &rows) == SUCCESS)
      usage_top_tokens(ctx, "used for", CLR_GREEN, &rows, tokens);

    if(usage_load(&by_model, USAGE_DAYS, &rows) == SUCCESS)
    {
      usage_top_tokens(ctx, "tokens", CLR_WHITE, &rows, tokens);
      usage_foot(ctx, &rows, periods.rows[3].sum.billed_nano
          < periods.rows[3].sum.cost_nano);
    }
  }

  cmd_reply(ctx, "  " CLR_GRAY "more: show llm usage"
      " <models|services|uses|days> [days]" CLR_RESET);
}

// -----------------------------------------------------------------------
// show llm usage <view> [days]
// -----------------------------------------------------------------------

static void
usage_table(const cmd_ctx_t *ctx, const usage_view_t *view, uint32_t days)
{
  static const usage_view_t by_model = { .expr = "model",
      .order = USAGE_BY_COST };

  usage_rows_t    rows;
  usage_rows_t    models;
  llm_usage_sum_t total  = { 0 };
  int             w_name = (int)strlen("service");
  char            what[48];
  char            right[32];

  if(usage_load(view, days, &rows) != SUCCESS
      || usage_load(&by_model, days, &models) != SUCCESS)
  {
    cmd_reply(ctx, "error: database unavailable");
    return;
  }

  snprintf(what, sizeof what, "usage by %s", view->head);

  if(days == 1)
    strlcpy(right, "today", sizeof right);

  else
    snprintf(right, sizeof right, "last %u days", days);

  usage_title(ctx, what, right);

  if(rows.n == 0)
  {
    cmd_reply(ctx, "  " CLR_GRAY "nothing recorded" CLR_RESET);
    return;
  }

  for(uint32_t i = 0; i < rows.n; i++)
  {
    if((int)display_vis_len(rows.rows[i].name) > w_name)
      w_name = (int)display_vis_len(rows.rows[i].name);

    usage_sum_add(&total, &rows.rows[i].sum);
  }

  if(w_name > USAGE_NAME_MAX)
    w_name = USAGE_NAME_MAX;

  usage_head(ctx, view->head, w_name);

  for(uint32_t i = 0; i < rows.n; i++)
    usage_line(ctx, rows.rows[i].name, view->colour, w_name,
        &rows.rows[i].sum);

  if(rows.cut)
    cmd_reply(ctx, "  " CLR_GRAY "… more rows than fit; ask for fewer days"
        CLR_RESET);

  else if(rows.n > 1)
    usage_line(ctx, "total", CLR_BOLD, w_name, &total);

  usage_foot(ctx, &models, total.billed_nano < total.cost_nano);
}

static bool
usage_days_arg(const char *arg, uint32_t *out)
{
  char *end;
  long  v;

  errno = 0;
  v     = strtol(arg, &end, 10);

  if(errno != 0 || end == arg || *end != '\0' || v < 1 || v > USAGE_DAYS_MAX)
    return(FAIL);

  *out = (uint32_t)v;
  return(SUCCESS);
}

void
cmd_show_llm_usage(const cmd_ctx_t *ctx)
{
  const usage_view_t *view = NULL;
  uint32_t            days = USAGE_DAYS;
  uint32_t            argc = ctx->parsed != NULL ? ctx->parsed->argc : 0;

  if(argc > 0)
  {
    for(size_t i = 0; i < USAGE_N_VIEWS; i++)
      if(strcmp(ctx->parsed->argv[0], usage_views[i].word) == 0)
        view = &usage_views[i];

    if(view == NULL)
    {
      cmd_reply(ctx, "error: view must be models, services, uses or days");
      return;
    }
  }

  if(argc > 1 && usage_days_arg(ctx->parsed->argv[1], &days) != SUCCESS)
  {
    cmd_reply(ctx, "error: days must be a number from 1 to 3650");
    return;
  }

  // Show what finished a moment ago too, not only what the clock wrote.
  llm_usage_flush();

  if(view != NULL)
    usage_table(ctx, view, days);

  else
    usage_summary(ctx);
}
