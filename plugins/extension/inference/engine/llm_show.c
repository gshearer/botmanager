// botmanager — MIT
// The /show llm surfaces: the subsystem summary, the model table, one
// model's card, the service table, one service's card and its /models list.

#include "llm_priv.h"

#include "cmd.h"
#include "colors.h"
#include "db.h"
#include "display.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

// Every view here draws to DISPLAY_COLS. Column widths are measured from the
// rows about to be drawn rather than fixed: the registry's names are the
// operator's to choose, and a fixed width was what let one long name push
// every column after it out of line.

#define LLM_SHOW_ROWS      64     // the registry is ~15; a cut is announced
#define LLM_SHOW_LABEL     9      // "max reply", the widest card label
#define LLM_SHOW_NUM       10     // "99,999,999" — a token column
#define LLM_SHOW_LINE      1024

// One registered model, copied out of the registry walk.
typedef struct
{
  char       name[LLM_MODEL_NAME_SZ];
  char       service[LLM_MODEL_NAME_SZ];
  char       model_id[LLM_MODEL_ID_SZ];
  llm_kind_t kind;
  uint32_t   embed_dim;
  uint32_t   max_context;
  float      temp;
  bool       enabled;
  char       effort[24];    // llm.model.<name>.reasoning_effort, "" = unset
  uint32_t   max_tokens;    // llm.model.<name>.max_tokens, 0 = unset
} llm_show_model_t;

typedef struct
{
  uint32_t         count;                 // matched, including rows not kept
  uint32_t         n;
  llm_show_model_t rows[LLM_SHOW_ROWS];
} llm_show_models_t;

// -----------------------------------------------------------------------
// Shared pieces
// -----------------------------------------------------------------------

// Snapshot only: llm_model_iterate holds the registry's read lock, and the
// stats and KV reads every view does next take locks of their own
// (inference.h, llm_model_iter_cb_t).
static void
llm_show_models_cb(const char *name, llm_kind_t kind,
    const char *service_name, const char *model_id, uint32_t embed_dim,
    uint32_t max_context, float default_temp, bool enabled, void *user)
{
  llm_show_models_t *st = user;
  llm_show_model_t  *m;

  st->count++;

  if(st->n >= LLM_SHOW_ROWS)
    return;

  m = &st->rows[st->n++];

  strlcpy(m->name,     name,         sizeof m->name);
  strlcpy(m->service,  service_name, sizeof m->service);
  strlcpy(m->model_id, model_id,     sizeof m->model_id);

  m->kind        = kind;
  m->embed_dim   = embed_dim;
  m->max_context = max_context;
  m->temp        = default_temp;
  m->enabled     = enabled;
}

// Kind first, in llm_kind_t's order, then service, then name: the table
// reads as groups, and a service's models sit together within each.
static int
llm_show_model_cmp(const void *a, const void *b)
{
  const llm_show_model_t *x = a;
  const llm_show_model_t *y = b;
  int                     c;

  if(x->kind != y->kind)
    return(x->kind < y->kind ? -1 : 1);

  c = strcmp(x->service, y->service);

  return(c != 0 ? c : strcmp(x->name, y->name));
}

static void
llm_show_models_snapshot(llm_show_models_t *st)
{
  memset(st, 0, sizeof(*st));
  llm_model_iterate(llm_show_models_cb, st);
  qsort(st->rows, st->n, sizeof st->rows[0], llm_show_model_cmp);

  // The per-model defaults are KVs, read here rather than in the walk
  // callback: that runs under the registry lock, and a KV read is not
  // ours to nest inside it. Only chat models carry the keys; every other
  // kind reads NULL / 0.
  for(uint32_t i = 0; i < st->n; i++)
  {
    llm_show_model_t *m = &st->rows[i];
    char              key[LLM_KV_KEY_SZ];
    const char       *v;

    snprintf(key, sizeof(key), "llm.model.%s.reasoning_effort", m->name);
    v = kv_get_str(key);
    strlcpy(m->effort, v != NULL ? v : "", sizeof m->effort);

    snprintf(key, sizeof(key), "llm.model.%s.max_tokens", m->name);
    m->max_tokens = (uint32_t)kv_get_uint(key);
  }
}

static const char *
llm_show_kind_clr(llm_kind_t k)
{
  switch(k)
  {
    case LLM_KIND_CHAT:  return(CLR_GREEN);
    case LLM_KIND_EMBED: return(CLR_PURPLE);
    case LLM_KIND_IMAGE: return(CLR_ORANGE);
    case LLM_KIND_STT:   return(CLR_BLUE);
    case LLM_KIND_TTS:   return(CLR_YELLOW);
  }

  return("");
}

// 1234567 → "1,234,567".
static void
llm_show_num(uint64_t v, char *out, size_t cap)
{
  char   raw[24];
  size_t len;
  size_t o = 0;

  snprintf(raw, sizeof(raw), "%" PRIu64, v);
  len = strlen(raw);

  for(size_t i = 0; i < len && o + 1 < cap; i++)
  {
    if(i > 0 && (len - i) % 3 == 0 && o + 2 < cap)
      out[o++] = ',';

    out[o++] = raw[i];
  }

  out[o] = '\0';
}

// Milliseconds below a second — an embed round trip is tens of them — and
// one decimal of seconds above.
static void
llm_show_ms(uint64_t ms, char *out, size_t cap)
{
  if(ms < 1000)
    snprintf(out, cap, "%" PRIu64 "ms", ms);
  else
    snprintf(out, cap, "%.1fs", (double)ms / 1000.0);
}

// The counter window. Every number on these views is process state that a
// /plugin reload inference zeroes, so each title says where it starts; a
// window that began on another day says which.
static void
llm_show_since(time_t since, char *out, size_t cap)
{
  struct tm tm;
  struct tm now_tm;
  time_t    now = time(NULL);

  out[0] = '\0';

  if(since <= 0 || localtime_r(&since, &tm) == NULL
      || localtime_r(&now, &now_tm) == NULL)
    return;

  if(tm.tm_yday == now_tm.tm_yday && tm.tm_year == now_tm.tm_year)
    strftime(out, cap, "counters since %H:%M", &tm);
  else
    strftime(out, cap, "counters since %b %d %H:%M", &tm);
}

// `left` in bold-led title form, `right` in gray against the right margin.
static void
llm_show_title(const cmd_ctx_t *ctx, const char *left, const char *right)
{
  char   line[LLM_SHOW_LINE];
  size_t used = display_vis_len(left);
  size_t rlen = display_vis_len(right);
  int    pad  = 1;

  if(right[0] == '\0')
  {
    cmd_reply(ctx, left);
    return;
  }

  if(used + rlen + 1 < DISPLAY_COLS)
    pad = (int)(DISPLAY_COLS - used - rlen);

  snprintf(line, sizeof(line), "%s%*s" CLR_GRAY "%s" CLR_RESET,
      left, pad, "", right);
  cmd_reply(ctx, line);
}

// One card line: "  label      : value". The value arrives coloured.
static void
llm_show_kv(const cmd_ctx_t *ctx, const char *label, const char *value)
{
  char line[LLM_SHOW_LINE];

  // An empty label continues the line above, under its value.
  snprintf(line, sizeof(line), "  %-*s %s ", LLM_SHOW_LABEL, label,
      label[0] != '\0' ? ":" : " ");
  display_cat(line, sizeof(line), value);
  cmd_reply(ctx, line);
}

// One fixed-width cell plus the grid's two-space separator. Colour markers
// count no columns, so the padding sees through them (include/display.h).
static void
llm_show_cell(char *line, size_t cap, const char *text, int width,
    bool right)
{
  char cell[512];

  strlcpy(cell, text, sizeof cell);

  if(right)
    display_align_right(cell, sizeof cell, width);
  else
    display_align_left(cell, sizeof cell, width);

  display_cat(line, cap, cell);
  display_cat(line, cap, "  ");
}

// A table's last, elastic cell: whatever DISPLAY_COLS leaves, in `clr`.
// One column off the budget for the ellipsis display_fit may add
// (include/display.h).
static void
llm_show_tail(char *line, size_t cap, const char *text, const char *clr)
{
  char cell[512];
  int  left = DISPLAY_COLS - (int)display_vis_len(line) - 1;

  display_fit(text, left > 1 ? left : 1, cell, sizeof(cell), "…");
  display_cat(line, cap, clr);
  display_cat(line, cap, cell);
  display_cat(line, cap, CLR_RESET);
}

// "170 requests · 9 errors (5.3%) · avg 21.3s" for one stats row. The mean
// excludes failures — a failure's elapsed time is a timeout, not a speed —
// which is also the guard for a model that has only ever failed.
static void
llm_show_traffic(const llm_model_stats_t *s, char *out, size_t cap)
{
  char req[32];
  char err[96];
  char avg[48];

  llm_show_num(s->requests, req, sizeof req);

  if(s->errors > 0)
    snprintf(err, sizeof(err), " · " CLR_RED "%" PRIu64 " error%s"
        CLR_RESET " (%.1f%%)", s->errors, s->errors == 1 ? "" : "s",
        100.0 * (double)s->errors / (double)s->requests);
  else
    strlcpy(err, " · 0 errors", sizeof err);

  avg[0] = '\0';

  if(s->requests > s->errors)
  {
    char ms[24];

    llm_show_ms(s->ok_latency_ms / (s->requests - s->errors), ms, sizeof ms);
    snprintf(avg, sizeof(avg), " · avg %s", ms);
  }

  snprintf(out, cap, "%s request%s%s%s", req, s->requests == 1 ? "" : "s",
      err, avg);
}

static void
llm_show_tokens(uint64_t in, uint64_t out_n, char *out, size_t cap)
{
  char a[32];
  char b[32];
  char t[32];

  llm_show_num(in,         a, sizeof a);
  llm_show_num(out_n,      b, sizeof b);
  llm_show_num(in + out_n, t, sizeof t);

  snprintf(out, cap, "%s in · %s out · " CLR_BOLD "%s" CLR_RESET " total",
      a, b, t);
}

// Append "<sep><text>" to a list being built in `line`.
static void
llm_show_join(char *line, size_t cap, bool *first, const char *sep,
    const char *text)
{
  if(!*first)
    display_cat(line, cap, sep);

  display_cat(line, cap, text);
  *first = false;
}

// The engine's own default for a kind, or NULL. Only chat and embed have
// one; every consumer above resolves its own chain before it falls back.
static const char *
llm_show_default_for(llm_kind_t k)
{
  if(k == LLM_KIND_CHAT)
    return(kv_get_str("llm.default_chat_model"));

  if(k == LLM_KIND_EMBED)
    return(kv_get_str("llm.default_embed_model"));

  return(NULL);
}

// -----------------------------------------------------------------------
// show llm
// -----------------------------------------------------------------------

static void
llm_show_active_cb(const char *model_name, llm_kind_t kind, bool streaming,
    uint32_t elapsed_secs, void *data)
{
  const cmd_ctx_t *ctx = data;
  char             val[256];

  snprintf(val, sizeof(val), CLR_WHITE "%s" CLR_RESET "  %s%s" CLR_RESET
      "  %s  %us", model_name, llm_show_kind_clr(kind),
      llm_kind_to_str(kind), streaming ? "streaming" : "buffered",
      elapsed_secs);
  llm_show_kv(ctx, "in flight", val);
}

static uint32_t
llm_show_service_count(void)
{
  uint32_t n = 0;

  pthread_rwlock_rdlock(&llm_services_lock);

  for(const llm_service_t *s = llm_services_head; s != NULL; s = s->next)
    n++;

  pthread_rwlock_unlock(&llm_services_lock);

  return(n);
}

void
cmd_show_llm(const cmd_ctx_t *ctx)
{
  static const llm_kind_t kinds[] = {
    LLM_KIND_CHAT, LLM_KIND_EMBED, LLM_KIND_IMAGE, LLM_KIND_STT, LLM_KIND_TTS
  };
  enum { N_KINDS = sizeof kinds / sizeof kinds[0] };

  llm_show_models_t st;
  llm_stats_t       s;
  uint32_t          per_kind[N_KINDS] = { 0 };
  uint64_t          req_kind[N_KINDS] = { 0 };
  uint32_t          top[3]            = { 0 };
  uint64_t          top_req[3]        = { 0 };
  uint32_t          n_top             = 0;
  char              left[256];
  char              when[48];
  char              val[LLM_SHOW_LINE];
  char              part[160];
  bool              first;

  llm_show_models_snapshot(&st);
  llm_get_stats(&s);

  for(uint32_t i = 0; i < st.n; i++)
  {
    llm_model_stats_t ms;

    for(uint32_t k = 0; k < N_KINDS; k++)
    {
      if(st.rows[i].kind != kinds[k])
        continue;

      per_kind[k]++;

      if(llm_model_stats(st.rows[i].name, &ms) == SUCCESS)
        req_kind[k] += ms.requests;
    }

    // The three busiest models, by requests; an insertion into three slots.
    if(llm_model_stats(st.rows[i].name, &ms) != SUCCESS || ms.requests == 0)
      continue;

    for(uint32_t t = 0; t < 3; t++)
    {
      if(t < n_top && ms.requests <= top_req[t])
        continue;

      for(uint32_t u = 2; u > t; u--)
      {
        top[u]     = top[u - 1];
        top_req[u] = top_req[u - 1];
      }

      top[t]     = i;
      top_req[t] = ms.requests;

      if(n_top < 3)
        n_top++;

      break;
    }
  }

  snprintf(left, sizeof(left), CLR_BOLD "llm" CLR_RESET "  ·  %u services"
      " · %u models", llm_show_service_count(), st.count);
  llm_show_since(s.since, when, sizeof when);
  llm_show_title(ctx, left, when);

  // models : 8 chat · 1 embed · 4 image · …
  val[0] = '\0';
  first  = true;

  for(uint32_t k = 0; k < N_KINDS; k++)
  {
    if(per_kind[k] == 0)
      continue;

    snprintf(part, sizeof(part), "%u %s%s" CLR_RESET, per_kind[k],
        llm_show_kind_clr(kinds[k]), llm_kind_to_str(kinds[k]));
    llm_show_join(val, sizeof(val), &first, " · ", part);
  }

  llm_show_kv(ctx, "models", first ? CLR_GRAY "none registered" CLR_RESET
      : val);

  // defaults : chat q38q4 · embed qwen3
  val[0] = '\0';
  first  = true;

  for(uint32_t k = 0; k < 2; k++)
  {
    const char *d = llm_show_default_for(kinds[k]);

    if(d == NULL || d[0] == '\0')
      continue;

    snprintf(part, sizeof(part), "%s%s" CLR_RESET " " CLR_WHITE "%s"
        CLR_RESET, llm_show_kind_clr(kinds[k]), llm_kind_to_str(kinds[k]), d);
    llm_show_join(val, sizeof(val), &first, " · ", part);
  }

  if(!first)
    llm_show_kv(ctx, "defaults", val);

  if(s.total_requests == 0)
  {
    llm_show_kv(ctx, "requests", CLR_GRAY "none yet" CLR_RESET);
  }

  else
  {
    char req[32];
    char avg[24];

    // The global mean is over every delivery, failures included — the
    // engine keeps no ok-only total — so it is drawn here, not by
    // llm_show_traffic, which would take it for an ok-only sum.
    llm_show_num(s.total_requests, req, sizeof req);
    llm_show_ms(s.total_latency_ms / s.total_requests, avg, sizeof avg);

    if(s.total_errors > 0)
      snprintf(part, sizeof(part), CLR_RED "%" PRIu64 " error%s" CLR_RESET
          " (%.1f%%)", s.total_errors, s.total_errors == 1 ? "" : "s",
          100.0 * (double)s.total_errors / (double)s.total_requests);
    else
      strlcpy(part, "0 errors", sizeof part);

    snprintf(val, sizeof(val), "%s · %s · %" PRIu64 " retries · avg %s"
        " · %u in flight", req, part, s.total_retries, avg, s.active);
    llm_show_kv(ctx, "requests", val);

    // by kind : chat 174 · embed 150 · image 2
    val[0] = '\0';
    first  = true;

    for(uint32_t k = 0; k < N_KINDS; k++)
    {
      char n[32];

      if(req_kind[k] == 0)
        continue;

      llm_show_num(req_kind[k], n, sizeof n);
      snprintf(part, sizeof(part), "%s%s" CLR_RESET " %s",
          llm_show_kind_clr(kinds[k]), llm_kind_to_str(kinds[k]), n);
      llm_show_join(val, sizeof(val), &first, " · ", part);
    }

    if(!first)
      llm_show_kv(ctx, "by kind", val);

    // busiest : q38q4 170 · qwen3 150 · ds41 4
    val[0] = '\0';
    first  = true;

    for(uint32_t t = 0; t < n_top; t++)
    {
      char n[32];

      llm_show_num(top_req[t], n, sizeof n);
      snprintf(part, sizeof(part), CLR_WHITE "%s" CLR_RESET " %s",
          st.rows[top[t]].name, n);
      llm_show_join(val, sizeof(val), &first, " · ", part);
    }

    if(!first)
      llm_show_kv(ctx, "busiest", val);

    llm_show_tokens(s.total_prompt_tokens, s.total_completion_tokens,
        val, sizeof val);
    llm_show_kv(ctx, "tokens", val);
  }

  if(s.active > 0)
    llm_iterate_active(llm_show_active_cb, (void *)ctx);
}

// -----------------------------------------------------------------------
// show llm models [kind]
// -----------------------------------------------------------------------

// The kind argument, forgiving a plural: `images` is how people say it.
static bool
llm_show_kind_arg(const char *arg, llm_kind_t *out)
{
  char   word[16];
  size_t n;

  if(llm_kind_from_str(arg, out) == SUCCESS)
    return(SUCCESS);

  n = strlcpy(word, arg, sizeof word);

  if(n < 2 || n >= sizeof word || (word[n - 1] != 's' && word[n - 1] != 'S'))
    return(FAIL);

  word[n - 1] = '\0';
  return(llm_kind_from_str(word, out));
}

void
cmd_show_llm_models(const cmd_ctx_t *ctx)
{
  llm_show_models_t st;
  llm_kind_t        want     = LLM_KIND_CHAT;
  bool              filtered = false;
  int               w_name   = (int)strlen("model");
  int               w_svc    = (int)strlen("service");
  int               w_kind   = (int)strlen("kind");
  int               w_eff    = (int)strlen("effort");
  uint32_t          shown    = 0;
  const llm_show_model_t *first = NULL;
  bool              col_eff  = false;
  bool              col_cap  = false;
  char              left[128];
  char              right[48];
  char              line[LLM_SHOW_LINE];
  char              cell[256];

  if(ctx->parsed != NULL && ctx->parsed->argc > 0)
  {
    if(llm_show_kind_arg(ctx->parsed->argv[0], &want) != SUCCESS)
    {
      cmd_reply(ctx, "error: kind must be chat, embed, image, stt or tts");
      return;
    }

    filtered = true;
  }

  llm_show_models_snapshot(&st);

  for(uint32_t i = 0; i < st.n; i++)
  {
    const llm_show_model_t *m = &st.rows[i];
    int                     k = (int)strlen(llm_kind_to_str(m->kind));

    if(filtered && m->kind != want)
      continue;

    shown++;

    if((int)strlen(m->name) > w_name)
      w_name = (int)strlen(m->name);

    if((int)strlen(m->service) > w_svc)
      w_svc = (int)strlen(m->service);

    if(k > w_kind)
      w_kind = k;

    if((int)strlen(m->effort) > w_eff)
      w_eff = (int)strlen(m->effort);

    // A column whose value is the same on every row says nothing a row
    // needs: it is dropped, as `kind` is under a filter.
    if(first == NULL)
      first = m;

    else
    {
      if(strcmp(m->effort, first->effort) != 0)
        col_eff = true;

      if(m->max_tokens != first->max_tokens)
        col_cap = true;
    }
  }

  // The defaults are chat settings: in a mixed table every other kind
  // would carry a dash there, and the columns would cost the model id its
  // width. They show on `models chat` and on each model's card.
  if(!filtered || want != LLM_KIND_CHAT)
    col_eff = col_cap = false;

  if(filtered)
    snprintf(left, sizeof(left), CLR_BOLD "llm" CLR_RESET "  ·  %s%s"
        CLR_RESET " models", llm_show_kind_clr(want), llm_kind_to_str(want));
  else
    strlcpy(left, CLR_BOLD "llm" CLR_RESET "  ·  models", sizeof left);

  snprintf(right, sizeof(right), "%u registered", shown);
  llm_show_title(ctx, left, right);

  if(shown == 0)
  {
    cmd_reply(ctx, "  " CLR_GRAY "none registered" CLR_RESET);
    return;
  }

  // Indent first, emphasis second: cmd_reply_table_head reads the margin
  // off the head with strspn, and a leading marker would hide it. The
  // two-column margin is the gutter a disabled row's ✗ sits in.
  strlcpy(line, "  " CLR_BOLD, sizeof line);
  llm_show_cell(line, sizeof(line), "model",   w_name, false);
  llm_show_cell(line, sizeof(line), "service", w_svc,  false);

  // A filtered table drops `kind`: every row would say the same thing,
  // and the title already does.
  if(!filtered)
    llm_show_cell(line, sizeof(line), "kind", w_kind, false);

  if(col_eff)
    llm_show_cell(line, sizeof(line), "effort", w_eff, false);

  if(col_cap)
    llm_show_cell(line, sizeof(line), "max reply", 9, true);

  if(col_cap)
    display_cat(line, sizeof(line), "  ");

  display_cat(line, sizeof(line), "model id" CLR_RESET);
  cmd_reply_table_head(ctx, line);

  for(uint32_t i = 0; i < st.n; i++)
  {
    const llm_show_model_t *m = &st.rows[i];

    if(filtered && m->kind != want)
      continue;

    strlcpy(line, m->enabled ? "  " : CLR_RED "✗" CLR_RESET " ",
        sizeof line);

    snprintf(cell, sizeof(cell), "%s%s" CLR_RESET,
        m->enabled ? CLR_WHITE : CLR_RED, m->name);
    llm_show_cell(line, sizeof(line), cell, w_name, false);

    snprintf(cell, sizeof(cell), CLR_CYAN "%s" CLR_RESET, m->service);
    llm_show_cell(line, sizeof(line), cell, w_svc, false);

    if(!filtered)
    {
      snprintf(cell, sizeof(cell), "%s%s" CLR_RESET,
          llm_show_kind_clr(m->kind), llm_kind_to_str(m->kind));
      llm_show_cell(line, sizeof(line), cell, w_kind, false);
    }

    if(col_eff)
    {
      snprintf(cell, sizeof(cell), "%s%s" CLR_RESET,
          m->effort[0] != '\0' ? CLR_WHITE : CLR_GRAY,
          m->effort[0] != '\0' ? m->effort : "—");
      llm_show_cell(line, sizeof(line), cell, w_eff, false);
    }

    if(col_cap)
    {
      if(m->max_tokens > 0)
        llm_show_num(m->max_tokens, cell, sizeof cell);
      else
        strlcpy(cell, CLR_GRAY "—" CLR_RESET, sizeof cell);

      llm_show_cell(line, sizeof(line), cell, 9, true);
      display_cat(line, sizeof(line), "  ");
    }

    llm_show_tail(line, sizeof(line), m->model_id, CLR_GRAY);
    cmd_reply(ctx, line);
  }

  // ⛔ Never silently: a cut-off table reads as "that is all of them".
  if(st.count > st.n)
  {
    snprintf(line, sizeof(line), "  … +%u not shown", st.count - st.n);
    cmd_reply(ctx, line);
  }
}

// -----------------------------------------------------------------------
// show llm model <name>
// -----------------------------------------------------------------------

// What a chat request to this model sends for effort when its consumer
// sets none, and what the model is declared to accept.
static void
llm_show_model_effort(const cmd_ctx_t *ctx, const llm_show_model_t *m)
{
  char        key[LLM_KV_KEY_SZ];
  char        set[128];
  char        val[LLM_SHOW_LINE];
  const char *eff = m->effort;
  const char *csv;
  llm_effort_t e;

  snprintf(key, sizeof(key), "llm.model.%s.efforts", m->name);
  csv = kv_get_str(key);

  if(csv != NULL && csv[0] != '\0')
  {
    strlcpy(set, csv, sizeof set);

    for(char *p = set; *p != '\0'; p++)
      if(*p == ',')
        *p = ' ';
  }

  snprintf(val, sizeof(val), "%s%s" CLR_RESET "%s  ·  accepts %s%s" CLR_RESET,
      eff[0] != '\0' ? CLR_WHITE : CLR_GRAY,
      eff[0] != '\0' ? eff : "not sent",
      eff[0] != '\0' ? " (unless the caller sets one)" : "",
      csv != NULL && csv[0] != '\0' ? "" : CLR_GRAY,
      csv != NULL && csv[0] != '\0' ? set : "anything (undeclared)");
  llm_show_kv(ctx, "effort", val);

  // The default is sent on every request that names none, so one the
  // model refuses — or that is no effort at all — fails all of them.
  if(eff[0] != '\0' && (llm_effort_from_str(eff, &e) != SUCCESS
      || (csv != NULL && csv[0] != '\0' && !llm_effort_set_admits(csv, e))))
    llm_show_kv(ctx, "", CLR_RED "✗ the default is not one this model"
        " accepts: a request that relies on it is refused" CLR_RESET);

  // An empty set says nothing about `none`; a populated one that refuses
  // it means omitting the field gets the 200-with-empty-content answer.
  if(csv != NULL && csv[0] != '\0'
      && !llm_effort_set_admits(csv, LLM_EFFORT_NONE))
    llm_show_kv(ctx, "", CLR_YELLOW "⚠ thinking-only: a reply that omits"
        " effort comes back empty" CLR_RESET);
}

static void
llm_show_model_dialect(const cmd_ctx_t *ctx, const llm_show_model_t *m)
{
  llm_directive_t d[LLM_MAX_DIRECTIVES];
  uint32_t        n;
  char            val[LLM_SHOW_LINE];
  char            part[2 * LLM_DIR_FIELD_SZ + 64];
  bool            first = true;

  n = llm_model_params_lookup(m->service, m->model_id, d,
      LLM_MAX_DIRECTIVES);

  if(n == 0)
  {
    llm_show_kv(ctx, "dialect", CLR_GRAY "standard — nothing learned"
        CLR_RESET);
    return;
  }

  val[0] = '\0';

  for(uint32_t i = 0; i < n; i++)
  {
    if(d[i].action == LLM_DIR_RENAME)
      snprintf(part, sizeof(part), "sends " CLR_WHITE "%.*s" CLR_RESET " as "
          CLR_WHITE "%.*s" CLR_RESET, LLM_DIR_FIELD_SZ - 1, d[i].field,
          LLM_DIR_FIELD_SZ - 1, d[i].replacement);
    else if(d[i].action == LLM_DIR_DROP)
      snprintf(part, sizeof(part), "omits " CLR_WHITE "%.*s" CLR_RESET,
          LLM_DIR_FIELD_SZ - 1, d[i].field);
    else
      continue;

    llm_show_join(val, sizeof(val), &first, " · ", part);
  }

  llm_show_kv(ctx, "dialect", val);
}

void
cmd_show_llm_model(const cmd_ctx_t *ctx)
{
  llm_show_models_t       st;
  const llm_show_model_t *m = NULL;
  llm_model_stats_t       s;
  bool                    has_stats;
  const char             *def;
  const char             *name = ctx->parsed->argv[0];
  char                    left[256];
  char                    when[48];
  char                    val[LLM_SHOW_LINE];
  char                    num[32];
  llm_api_t               api = LLM_API_OPENAI;

  llm_show_models_snapshot(&st);

  for(uint32_t i = 0; i < st.n && m == NULL; i++)
    if(strcasecmp(st.rows[i].name, name) == 0)
      m = &st.rows[i];

  if(m == NULL)
  {
    snprintf(val, sizeof(val), "error: no model named '%s' — see show llm"
        " models", name);
    cmd_reply(ctx, val);
    return;
  }

  has_stats = llm_model_stats(m->name, &s) == SUCCESS;

  snprintf(left, sizeof(left), CLR_BOLD "%s" CLR_RESET "  ·  %s%s" CLR_RESET
      " model", m->name, llm_show_kind_clr(m->kind), llm_kind_to_str(m->kind));
  llm_show_since(s.since, when, sizeof when);
  llm_show_title(ctx, left, when);

  llm_show_kv(ctx, "model id", m->model_id);

  // The protocol is shown only when it is not the house default.
  llm_service_api(m->service, &api);
  snprintf(val, sizeof(val), CLR_CYAN "%s" CLR_RESET "%s%s", m->service,
      api != LLM_API_OPENAI ? " · " : "",
      api != LLM_API_OPENAI ? llm_api_to_str(api) : "");
  llm_show_kv(ctx, "service", val);

  def = llm_show_default_for(m->kind);
  snprintf(val, sizeof(val), "%s%s",
      m->enabled ? CLR_GREEN "enabled" CLR_RESET : CLR_RED "disabled"
      CLR_RESET,
      def != NULL && strcmp(def, m->name) == 0
      ? " · " CLR_YELLOW "★" CLR_RESET " the engine's default for its kind"
      : "");
  llm_show_kv(ctx, "status", val);

  if(m->kind == LLM_KIND_CHAT)
  {
    llm_show_num(m->max_context, num, sizeof num);
    snprintf(val, sizeof(val), "%s tokens", num);
    llm_show_kv(ctx, "context", val);

    if(m->max_tokens > 0)
    {
      llm_show_num(m->max_tokens, num, sizeof num);
      snprintf(val, sizeof(val), "%s tokens (unless the caller sets one)",
          num);
    }

    // The Messages API refuses a request without max_tokens, so the
    // engine sends its own floor there (llm_anthropic.c); it also refuses
    // temperature, which that dialect never sends.
    else if(api == LLM_API_ANTHROPIC)
    {
      llm_show_num(LLM_ANTH_MAX_TOKENS, num, sizeof num);
      snprintf(val, sizeof(val), "%s tokens (the engine's floor — the"
          " protocol requires one)", num);
    }

    else
      strlcpy(val, CLR_GRAY "the provider's default" CLR_RESET, sizeof val);

    llm_show_kv(ctx, "max reply", val);

    if(api == LLM_API_ANTHROPIC)
      strlcpy(val, CLR_GRAY "not sent — the protocol refuses it" CLR_RESET,
          sizeof val);
    else
      snprintf(val, sizeof(val), "%.2g", (double)m->temp);

    llm_show_kv(ctx, "temp", val);

    llm_show_model_effort(ctx, m);
  }

  else if(m->kind == LLM_KIND_EMBED)
  {
    snprintf(val, sizeof(val), "%u dimensions", m->embed_dim);
    llm_show_kv(ctx, "vector", val);
  }

  // The limit !imagine holds renders of this model to (llm.c registers
  // the key for image models only).
  else if(m->kind == LLM_KIND_IMAGE)
  {
    char key[LLM_KV_KEY_SZ];

    snprintf(key, sizeof(key), "llm.model.%s.max_running", m->name);

    if(kv_get_uint(key) > 0)
      snprintf(val, sizeof(val), "%" PRIu64 " render%s at a time" CLR_GRAY
          "  ·  the rest wait in imagine's queue" CLR_RESET,
          kv_get_uint(key), kv_get_uint(key) == 1 ? "" : "s");
    else
      strlcpy(val, CLR_GRAY "no limit of its own" CLR_RESET, sizeof val);

    llm_show_kv(ctx, "at once", val);
  }

  llm_show_model_dialect(ctx, m);

  if(!has_stats || s.requests == 0)
  {
    llm_show_kv(ctx, "traffic", CLR_GRAY "no requests yet" CLR_RESET);
    return;
  }

  llm_show_traffic(&s, val, sizeof val);
  llm_show_kv(ctx, "traffic", val);

  if(s.prompt_tokens + s.completion_tokens > 0)
  {
    llm_show_tokens(s.prompt_tokens, s.completion_tokens, val, sizeof val);
    llm_show_kv(ctx, "tokens", val);
  }
}

// -----------------------------------------------------------------------
// show llm service [<name> [models]]
// -----------------------------------------------------------------------

// One llm_services row with the two counts beside it.
typedef struct
{
  char     name[LLM_MODEL_NAME_SZ];
  char     base_url[LLM_ENDPOINT_SZ];
  char     refreshed[24];         // "YYYY-MM-DD HH:MM", or "" for never
  char     api[16];
  uint32_t offered;               // rows in the /models cache
  uint32_t defined;               // registered models naming it
  long     probe;                 // last /models HTTP status; -1 never
} llm_show_svc_t;

typedef struct
{
  uint32_t       n;
  llm_show_svc_t rows[LLM_SHOW_ROWS];
} llm_show_svcs_t;

// Read every service, or the one named. FAIL on a database error.
static bool
llm_show_svcs_load(const char *only, llm_show_svcs_t *out)
{
  static const char sql_all[] =
      "SELECT s.name, s.base_url, to_char(s.refreshed, 'YYYY-MM-DD HH24:MI'),"
      " (SELECT count(*) FROM llm_service_models c"
      "  WHERE c.service_name = s.name),"
      " (SELECT count(*) FROM llm_models m WHERE m.service_name = s.name),"
      " s.probe_http, s.api FROM llm_services s";
  char         sql[sizeof sql_all + 64];
  const char  *params[1] = { only };
  db_result_t *res       = db_result_alloc();
  bool         ok;

  memset(out, 0, sizeof(*out));

  snprintf(sql, sizeof(sql), "%s%s ORDER BY s.name", sql_all,
      only != NULL ? " WHERE s.name = $1" : "");

  ok = db_query_params(sql, params, only != NULL ? 1 : 0, res) == SUCCESS
      && res->ok;

  for(uint32_t r = 0; ok && r < res->rows && out->n < LLM_SHOW_ROWS; r++)
  {
    llm_show_svc_t *s = &out->rows[out->n++];
    const char     *v;

    strlcpy(s->name, db_result_get(res, r, 0), sizeof s->name);

    if((v = db_result_get(res, r, 1)) != NULL)
      strlcpy(s->base_url, v, sizeof s->base_url);

    if((v = db_result_get(res, r, 2)) != NULL)
      strlcpy(s->refreshed, v, sizeof s->refreshed);

    if((v = db_result_get(res, r, 3)) != NULL)
      s->offered = (uint32_t)strtoul(v, NULL, 10);

    if((v = db_result_get(res, r, 4)) != NULL)
      s->defined = (uint32_t)strtoul(v, NULL, 10);

    v        = db_result_get(res, r, 5);
    s->probe = v != NULL && v[0] != '\0' ? strtol(v, NULL, 10) : -1;

    if((v = db_result_get(res, r, 6)) != NULL)
      strlcpy(s->api, v, sizeof s->api);
  }

  db_result_free(res);
  return(ok ? SUCCESS : FAIL);
}

// A probe that says the service cannot be listed at all: an auth wall or no
// answer. 404 is not one — a server with no /models (whisper, kokoro) is
// working as built.
static bool
llm_show_probe_bad(long probe)
{
  return(probe == 0 || probe == 401 || probe == 403);
}

static void
llm_show_service_table(const cmd_ctx_t *ctx)
{
  llm_show_svcs_t   sv;
  llm_stats_t       g;
  int               w_name = (int)strlen("service");
  char              when[48];
  char              line[LLM_SHOW_LINE];
  char              cell[192];
  char              left[128];

  if(llm_show_svcs_load(NULL, &sv) != SUCCESS)
  {
    cmd_reply(ctx, "error: database unavailable");
    return;
  }

  for(uint32_t i = 0; i < sv.n; i++)
    if((int)strlen(sv.rows[i].name) > w_name)
      w_name = (int)strlen(sv.rows[i].name);

  llm_get_stats(&g);
  llm_show_since(g.since, when, sizeof when);
  snprintf(left, sizeof(left), CLR_BOLD "llm" CLR_RESET "  ·  services");
  llm_show_title(ctx, left, when);

  if(sv.n == 0)
  {
    cmd_reply(ctx, "  " CLR_GRAY "none — add one with llm add service"
        CLR_RESET);
    return;
  }

  strlcpy(line, "  " CLR_BOLD, sizeof line);
  llm_show_cell(line, sizeof(line), "service",    w_name,       false);
  llm_show_cell(line, sizeof(line), "offered",    7,            true);
  llm_show_cell(line, sizeof(line), "defined",    7,            true);
  llm_show_cell(line, sizeof(line), "tokens in",  LLM_SHOW_NUM, true);
  llm_show_cell(line, sizeof(line), "tokens out", LLM_SHOW_NUM, true);
  strlcpy(cell, "total", sizeof cell);
  display_align_right(cell, sizeof cell, LLM_SHOW_NUM);
  display_cat(line, sizeof(line), cell);
  display_cat(line, sizeof(line), CLR_RESET);
  cmd_reply_table_head(ctx, line);

  for(uint32_t i = 0; i < sv.n; i++)
  {
    const llm_show_svc_t *s   = &sv.rows[i];
    llm_model_stats_t     st;
    bool                  has = llm_service_stats(s->name, &st) == SUCCESS;

    // The gutter carries one mark: a service whose listing cannot be read.
    strlcpy(line, llm_show_probe_bad(s->probe)
        ? CLR_YELLOW "⚠" CLR_RESET " " : "  ", sizeof line);

    snprintf(cell, sizeof(cell), CLR_CYAN "%s" CLR_RESET, s->name);
    llm_show_cell(line, sizeof(line), cell, w_name, false);

    if(s->offered > 0)
      snprintf(cell, sizeof(cell), "%u", s->offered);
    else
      strlcpy(cell, CLR_GRAY "—" CLR_RESET, sizeof cell);

    llm_show_cell(line, sizeof(line), cell, 7, true);

    snprintf(cell, sizeof(cell), "%u", s->defined);
    llm_show_cell(line, sizeof(line), cell, 7, true);

    if(has && st.prompt_tokens + st.completion_tokens > 0)
    {
      llm_show_num(st.prompt_tokens, cell, sizeof cell);
      llm_show_cell(line, sizeof(line), cell, LLM_SHOW_NUM, true);

      llm_show_num(st.completion_tokens, cell, sizeof cell);
      llm_show_cell(line, sizeof(line), cell, LLM_SHOW_NUM, true);

      llm_show_num(st.prompt_tokens + st.completion_tokens, left,
          sizeof left);
      snprintf(cell, sizeof(cell), CLR_BOLD "%s" CLR_RESET, left);
    }

    else
    {
      llm_show_cell(line, sizeof(line), CLR_GRAY "—" CLR_RESET,
          LLM_SHOW_NUM, true);
      llm_show_cell(line, sizeof(line), CLR_GRAY "—" CLR_RESET,
          LLM_SHOW_NUM, true);
      strlcpy(cell, CLR_GRAY "—" CLR_RESET, sizeof cell);
    }

    display_align_right(cell, sizeof cell, LLM_SHOW_NUM);
    display_cat(line, sizeof(line), cell);
    cmd_reply(ctx, line);
  }
}

static void
llm_show_service_card(const cmd_ctx_t *ctx, const char *name)
{
  llm_show_svcs_t   sv;
  llm_show_models_t st;
  llm_model_stats_t s;
  llm_stats_t       g;
  const llm_show_svc_t *svc;
  const char       *token;
  char              key[LLM_KV_KEY_SZ];
  char              left[256];
  char              when[48];
  char              val[LLM_SHOW_LINE];
  char              part[160];
  bool              first = true;
  int64_t           prio;

  if(llm_show_svcs_load(name, &sv) != SUCCESS)
  {
    cmd_reply(ctx, "error: database unavailable");
    return;
  }

  if(sv.n == 0)
  {
    snprintf(val, sizeof(val), "error: no service named '%s' — see show llm"
        " service", name);
    cmd_reply(ctx, val);
    return;
  }

  svc = &sv.rows[0];

  llm_get_stats(&g);
  llm_show_since(g.since, when, sizeof when);
  snprintf(left, sizeof(left), CLR_BOLD "%s" CLR_RESET "  ·  service",
      svc->name);
  llm_show_title(ctx, left, when);

  llm_show_kv(ctx, "url", svc->base_url);

  snprintf(val, sizeof(val), "%s", svc->api[0] != '\0' ? svc->api : "openai");
  llm_show_kv(ctx, "protocol", val);

  // Presence only. The value is never read into anything that prints.
  snprintf(key, sizeof(key), "llm.service.%s.creds.apikey", svc->name);
  token = kv_get_str(key);
  llm_show_kv(ctx, "api key", token != NULL && token[0] != '\0'
      ? CLR_GREEN "set" CLR_RESET : CLR_GRAY "not set" CLR_RESET);

  // Absent is 0 and means "no opinion"; only a set value is worth a line.
  snprintf(key, sizeof(key), "llm.service.%s.priority", svc->name);
  prio = kv_get_int(key);

  if(prio != 0)
  {
    snprintf(val, sizeof(val), "%" PRId64 " (lower is served first)", prio);
    llm_show_kv(ctx, "priority", val);
  }

  // models : 67 offered · defined gemini-neon, gemini-nano-banana-pro
  llm_show_models_snapshot(&st);
  snprintf(val, sizeof(val), "%u offered · %u defined", svc->offered,
      svc->defined);

  for(uint32_t i = 0; i < st.n; i++)
  {
    if(strcmp(st.rows[i].service, svc->name) != 0)
      continue;

    snprintf(part, sizeof(part), CLR_WHITE "%s" CLR_RESET, st.rows[i].name);

    if(first)
      display_cat(val, sizeof(val), ": ");

    llm_show_join(val, sizeof(val), &first, ", ", part);
  }

  llm_show_kv(ctx, "models", val);

  if(svc->refreshed[0] == '\0')
    strlcpy(val, CLR_GRAY "never listed" CLR_RESET, sizeof val);
  else
    snprintf(val, sizeof(val), "listed %s", svc->refreshed);

  if(svc->probe == 200)
    display_cat(val, sizeof(val), " · " CLR_GREEN "ok" CLR_RESET);

  else if(svc->probe == 404)
    display_cat(val, sizeof(val), " · " CLR_GRAY "no /models endpoint"
        CLR_RESET);

  else if(svc->probe == 401 || svc->probe == 403)
    display_cat(val, sizeof(val), " · " CLR_RED "refused: needs an api key"
        CLR_RESET);

  else if(svc->probe == 0)
    display_cat(val, sizeof(val), " · " CLR_RED "unreachable" CLR_RESET);

  else if(svc->probe > 0)
  {
    snprintf(part, sizeof(part), " · " CLR_RED "http %ld" CLR_RESET,
        svc->probe);
    display_cat(val, sizeof(val), part);
  }

  llm_show_kv(ctx, "listing", val);

  if(llm_service_stats(svc->name, &s) != SUCCESS || s.requests == 0)
  {
    llm_show_kv(ctx, "traffic", CLR_GRAY "no requests yet" CLR_RESET);
    return;
  }

  llm_show_traffic(&s, val, sizeof val);
  llm_show_kv(ctx, "traffic", val);

  if(s.prompt_tokens + s.completion_tokens > 0)
  {
    llm_show_tokens(s.prompt_tokens, s.completion_tokens, val, sizeof val);
    llm_show_kv(ctx, "tokens", val);
  }
}

// One cached /models row.
typedef struct
{
  char model_id[LLM_MODEL_ID_SZ];
  char ctx[16];
  char output[16];
  char created[11];
  char retires[11];
  char defined[LLM_MODEL_NAME_SZ * 2];   // registered names using this id
} llm_show_offer_t;

// `match` keeps only the ids containing it, in any case; "" keeps all.
static void
llm_show_service_models(const cmd_ctx_t *ctx, const char *name,
    const char *match)
{
  static const llm_show_offer_t zero;

  llm_show_models_t st;
  llm_show_offer_t *rows;
  db_result_t      *res;
  const char       *params[2] = { name, match };
  uint32_t          n         = 0;
  uint32_t          total     = 0;
  bool              has_ctx   = false;
  bool              has_out   = false;
  bool              has_made  = false;
  bool              has_ret   = false;
  int               w_id      = (int)strlen("model id");
  int               fixed;
  char              left[256];
  char              line[LLM_SHOW_LINE];
  char              cell[256];

  res = db_result_alloc();

  if(db_query_params("SELECT model_id, max_model_len, max_output,"
      " to_char(created, 'YYYY-MM-DD'), to_char(retires, 'YYYY-MM-DD'),"
      " strpos(lower(model_id), lower($2)) > 0"
      " FROM llm_service_models WHERE service_name = $1 ORDER BY model_id",
      params, 2, res) != SUCCESS || !res->ok)
  {
    db_result_free(res);
    cmd_reply(ctx, "error: database unavailable");
    return;
  }

  total = res->rows;
  rows  = mem_alloc("llm", "show_offers",
      sizeof(*rows) * (total > 0 ? total : 1));
  llm_show_models_snapshot(&st);

  for(uint32_t r = 0; r < total; r++)
  {
    llm_show_offer_t *o;
    const char       *v     = db_result_get(res, r, 5);
    bool              first = true;

    if(v == NULL || v[0] != 't')
      continue;

    o  = &rows[n++];
    *o = zero;
    strlcpy(o->model_id, db_result_get(res, r, 0), sizeof o->model_id);

    if((v = db_result_get(res, r, 1)) != NULL && v[0] != '\0')
    {
      llm_show_num(strtoull(v, NULL, 10), o->ctx, sizeof o->ctx);
      has_ctx = true;
    }

    if((v = db_result_get(res, r, 2)) != NULL && v[0] != '\0')
    {
      llm_show_num(strtoull(v, NULL, 10), o->output, sizeof o->output);
      has_out = true;
    }

    if((v = db_result_get(res, r, 3)) != NULL && v[0] != '\0')
    {
      strlcpy(o->created, v, sizeof o->created);
      has_made = true;
    }

    if((v = db_result_get(res, r, 4)) != NULL && v[0] != '\0')
    {
      strlcpy(o->retires, v, sizeof o->retires);
      has_ret = true;
    }

    for(uint32_t i = 0; i < st.n; i++)
      if(strcmp(st.rows[i].service, name) == 0
          && strcmp(st.rows[i].model_id, o->model_id) == 0)
        llm_show_join(o->defined, sizeof o->defined, &first, ", ",
            st.rows[i].name);

    if((int)display_vis_len(o->model_id) > w_id)
      w_id = (int)display_vis_len(o->model_id);
  }

  db_result_free(res);

  snprintf(left, sizeof(left), CLR_BOLD "%s" CLR_RESET "  ·  models offered",
      name);

  if(match[0] != '\0')
    snprintf(cell, sizeof(cell), "%u of %u listed", n, total);
  else
    snprintf(cell, sizeof(cell), "%u listed", total);

  llm_show_title(ctx, left, cell);

  if(total > 0 && n == 0)
  {
    snprintf(line, sizeof(line), "  " CLR_GRAY "no model id contains"
        CLR_RESET " %s", match);
    cmd_reply(ctx, line);
    mem_free(rows);
    return;
  }

  if(n == 0)
  {
    snprintf(line, sizeof(line), "  " CLR_GRAY "nothing cached — run llm"
        " service %s refresh" CLR_RESET, name);
    cmd_reply(ctx, line);
    mem_free(rows);
    return;
  }

  // A column only where this provider publishes the field: the same rule
  // the model table drops `kind` by — a column of blanks says nothing.
  // The id leads, as wide as the longest one when that fits; what the
  // fixed columns and a "defined as" header leave is its ceiling.
  fixed = 2 + (has_ctx ? 11 : 0) + (has_out ? 9 : 0) + (has_made ? 12 : 0)
      + (has_ret ? 12 : 0) + (int)strlen("defined as");

  if(w_id > DISPLAY_COLS - fixed - 2)
    w_id = DISPLAY_COLS - fixed - 2;

  strlcpy(line, "  " CLR_BOLD, sizeof line);
  llm_show_cell(line, sizeof(line), "model id", w_id, false);

  if(has_ctx)
    llm_show_cell(line, sizeof(line), "context", 9, true);

  if(has_out)
    llm_show_cell(line, sizeof(line), "output", 7, true);

  if(has_made)
    llm_show_cell(line, sizeof(line), "created", 10, false);

  if(has_ret)
    llm_show_cell(line, sizeof(line), "retires", 10, false);

  display_cat(line, sizeof(line), "defined as" CLR_RESET);
  cmd_reply_table_head(ctx, line);

  for(uint32_t i = 0; i < n; i++)
  {
    const llm_show_offer_t *o       = &rows[i];
    bool                    defined = o->defined[0] != '\0';
    char                    id[LLM_MODEL_ID_SZ + 8];

    strlcpy(line, "  ", sizeof line);

    // One column off for the ellipsis display_fit adds past the budget.
    if((int)display_vis_len(o->model_id) > w_id)
      display_fit(o->model_id, w_id - 1, id, sizeof id, "…");
    else
      strlcpy(id, o->model_id, sizeof id);

    snprintf(cell, sizeof(cell), "%s%s" CLR_RESET,
        defined ? CLR_CYAN : CLR_GRAY, id);
    llm_show_cell(line, sizeof(line), cell, w_id, false);

    if(has_ctx)
      llm_show_cell(line, sizeof(line), o->ctx, 9, true);

    if(has_out)
      llm_show_cell(line, sizeof(line), o->output, 7, true);

    if(has_made)
      llm_show_cell(line, sizeof(line), o->created, 10, false);

    if(has_ret)
    {
      snprintf(cell, sizeof(cell), CLR_YELLOW "%s" CLR_RESET, o->retires);
      llm_show_cell(line, sizeof(line), cell, 10, false);
    }

    if(defined)
      llm_show_tail(line, sizeof(line), o->defined, CLR_WHITE);

    cmd_reply(ctx, line);
  }

  // The colours carry the table's main answer — which of these we use — so
  // they are spelled out rather than left for the reader to infer.
  snprintf(line, sizeof(line), "  " CLR_CYAN "cyan" CLR_RESET CLR_GRAY
      " = defined here  ·  gray = offered, unused%s" CLR_RESET,
      has_ret ? "  ·  retires = provider's shutdown date" : "");
  cmd_reply(ctx, line);

  mem_free(rows);
}

void
cmd_show_llm_service(const cmd_ctx_t *ctx)
{
  if(ctx->parsed == NULL || ctx->parsed->argc < 1)
  {
    llm_show_service_table(ctx);
    return;
  }

  if(ctx->parsed->argc >= 2)
  {
    if(strcmp(ctx->parsed->argv[1], "models") != 0)
    {
      cmd_reply(ctx, "usage: show llm service [<name> [models [text]]]");
      return;
    }

    llm_show_service_models(ctx, ctx->parsed->argv[0],
        ctx->parsed->argc >= 3 ? ctx->parsed->argv[2] : "");
    return;
  }

  llm_show_service_card(ctx, ctx->parsed->argv[0]);
}
