// botmanager — MIT
// The /show acquire surfaces: the engine's summary card, the topic table,
// the feed table and the hosts acquisition cannot read.

#include "acquire_priv.h"
#include "llm_priv.h"
#include "show_priv.h"

#include "colors.h"
#include "db.h"
#include "display.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// Every view draws to DISPLAY_COLS, its columns measured from the rows
// about to be drawn (show_priv.h). Two clocks run under them, and each
// title says which one its numbers are on: the engine's counters and a
// feed's are process state that a reload of the plugin zeroes, while a
// topic's totals are rows in acquire_topic_stats and outlive it.

#define ACQ_SHOW_BOTS      16     // bots drawn on the summary
#define ACQ_SHOW_ROWS      64     // topics, feeds or hosts in one table
#define ACQ_SHOW_NUM       7      // "999,999" — the summary's figure column

// A feed's address and the operator's rule are drawn whole, past the
// right margin if need be: the address is what `acquire source trigger`
// is typed with, and half a pattern is not a pattern. This is the bound
// that keeps either inside one IRC line.
#define ACQ_SHOW_WIDE_COLS 200

#define ACQ_SHOW_NONE      CLR_GRAY "—" CLR_RESET

#define ACQ_SHOW_STR_(x)   #x
#define ACQ_SHOW_STR(x)    ACQ_SHOW_STR_(x)

// -----------------------------------------------------------------------
// Shared pieces
// -----------------------------------------------------------------------

// The optional [bot] argument; NULL asks for every bot.
static const char *
acq_show_bot_arg(const cmd_ctx_t *ctx)
{
  if(ctx->parsed == NULL || ctx->parsed->argc == 0)
    return(NULL);

  return(ctx->parsed->argv[0]);
}

static void
acq_show_no_bot(const cmd_ctx_t *ctx, const char *bot)
{
  char line[160 + ACQUIRE_BOT_NAME_SZ];

  snprintf(line, sizeof(line), "no bot named '%s' is registered with"
      " acquisition — show acquire lists the ones that are", bot);
  cmd_reply(ctx, line);
}

// "6 topics on hedgehogg" / "9 topics on 2 bots", then what the numbers
// under the title are counted from.
static void
acq_show_scope(size_t n, const char *noun, size_t bots, const char *bot,
    const char *window, char *out, size_t cap)
{
  char where[ACQUIRE_BOT_NAME_SZ + 16];

  if(bots == 1)
    snprintf(where, sizeof(where), "on %s", bot);
  else
    snprintf(where, sizeof(where), "on %zu bots", bots);

  snprintf(out, cap, "%zu %s%s %s%s%s", n, noun, n == 1 ? "" : "s", where,
      window[0] != '\0' ? " · " : "", window);
}

// A count as a table cell: the number, or a dash where there is nothing
// to count yet.
static void
acq_show_count_cell(uint64_t v, bool known, char *out, size_t cap)
{
  if(known)
    inf_show_num(v, out, cap);
  else
    strlcpy(out, ACQ_SHOW_NONE, cap);
}

// A bot's name on a line of its own, heading that bot's rows in a table
// that spans several. Under one bot the title has already named it.
static void
acq_show_group(const cmd_ctx_t *ctx, const char *bot)
{
  char line[ACQUIRE_BOT_NAME_SZ + 16];

  snprintf(line, sizeof(line), "  " CLR_CYAN "%s" CLR_RESET, bot);
  cmd_reply(ctx, line);
}

// ⛔ Never silently: a cut-off table reads as "that is all of them".
static void
acq_show_cut(const cmd_ctx_t *ctx, size_t count, size_t shown)
{
  char line[64];

  if(count <= shown)
    return;

  snprintf(line, sizeof(line), "  … +%zu not shown", count - shown);
  cmd_reply(ctx, line);
}

// -----------------------------------------------------------------------
// show acquire
// -----------------------------------------------------------------------

typedef struct
{
  char     name  [ACQUIRE_BOT_NAME_SZ];
  char     corpus[ACQUIRE_CORPUS_NAME_SZ];
  size_t   n_topics;
  size_t   n_feeds;
  bool     known;       // the database answered for its corpus
  uint64_t pages;       // digests the corpus holds
  uint64_t bytes;       // their text, which is what the size cap measures
} acq_show_bot_t;

typedef struct
{
  size_t         count;       // registered, including bots not kept
  size_t         n;
  size_t         topics;
  size_t         feeds;
  size_t         own_pages;   // topics that set their own page limit
  uint32_t       waiting;     // mentions queued and not yet looked up
  acq_show_bot_t rows[ACQ_SHOW_BOTS];
} acq_show_bots_t;

static int
acq_show_bot_cmp(const void *a, const void *b)
{
  const acq_show_bot_t *x = a;
  const acq_show_bot_t *y = b;

  return(strcmp(x->name, y->name));
}

// A topic's own page limit replaces the engine's, up or down
// (acq_reactive_submit), so `pages` is not one number for every search.
static void
acq_show_bots_snapshot(acq_show_bots_t *st, uint32_t pages)
{
  memset(st, 0, sizeof(*st));

  pthread_rwlock_rdlock(&acquire_entries_lock);

  for(acquire_bot_entry_t *e = acquire_entries; e != NULL; e = e->next)
  {
    acq_show_bot_t *b;

    if(!e->active)
      continue;

    pthread_mutex_lock(&e->ring_mutex);
    st->waiting += e->ring_count;
    pthread_mutex_unlock(&e->ring_mutex);

    st->count++;
    st->topics += e->n_topics;
    st->feeds  += e->n_feeds_total;

    for(size_t i = 0; i < e->n_topics; i++)
      st->own_pages += e->topics[i].max_sources > 0
          && e->topics[i].max_sources != pages;

    if(st->n >= ACQ_SHOW_BOTS)
      continue;

    b = &st->rows[st->n++];

    strlcpy(b->name,   e->name,        sizeof b->name);
    strlcpy(b->corpus, e->dest_corpus, sizeof b->corpus);

    b->n_topics = e->n_topics;
    b->n_feeds  = e->n_feeds_total;
  }

  pthread_rwlock_unlock(&acquire_entries_lock);

  qsort(st->rows, st->n, sizeof st->rows[0], acq_show_bot_cmp);
}

// What each bot's corpus holds now. One query for all of them, so a
// database that has gone quiet costs the card one timeout and not one a
// bot.
static void
acq_show_bots_holdings(acq_show_bots_t *st)
{
  const char  *params[ACQ_SHOW_BOTS];
  char         sql[256 + ACQ_SHOW_BOTS * 16];
  db_result_t *res;
  size_t       o;

  if(st->n == 0)
    return;

  o = strlcpy(sql, "SELECT corpus, COUNT(*),"
      " COALESCE(SUM(octet_length(text)), 0)"
      " FROM knowledge_chunks WHERE corpus IN (", sizeof sql);

  for(size_t i = 0; i < st->n; i++)
  {
    params[i] = st->rows[i].corpus;
    o += (size_t)snprintf(sql + o, sizeof(sql) - o, "%s$%zu::text",
        i > 0 ? ", " : "", i + 1);
  }

  strlcpy(sql + o, ") GROUP BY corpus", sizeof(sql) - o);

  res = db_result_alloc();

  if(db_query_params(sql, params, (uint16_t)st->n, res) == SUCCESS && res->ok)
  {
    // Every corpus was asked about, so one with no row back is empty.
    // Two bots may share a corpus, and then share its row.
    for(size_t i = 0; i < st->n; i++)
    {
      acq_show_bot_t *b = &st->rows[i];

      b->known = true;

      for(uint32_t r = 0; r < res->rows; r++)
      {
        char corpus[ACQUIRE_CORPUS_NAME_SZ];

        db_result_copy(corpus, sizeof(corpus), res, r, 0);

        if(strcmp(corpus, b->corpus) != 0)
          continue;

        b->pages = (uint64_t)db_result_get_i64(res, r, 1, 0);
        b->bytes = (uint64_t)db_result_get_i64(res, r, 2, 0);
        break;
      }
    }
  }

  db_result_free(res);
}

static void
acq_show_status(const cmd_ctx_t *ctx, const acquire_cfg_t *cfg,
    const acquire_stats_t *s)
{
  char val[INF_SHOW_LINE];
  char every[24];
  char passes[32];

  if(!cfg->enabled)
  {
    inf_show_kv(ctx, "status", CLR_RED "off" CLR_RESET CLR_GRAY
        " · acquire.enabled is false: nothing is searched, read or stored"
        CLR_RESET);
    return;
  }

  inf_show_span(cfg->tick_cadence_secs, every, sizeof every);
  inf_show_num(s->total_ticks, passes, sizeof passes);

  snprintf(val, sizeof(val), CLR_GREEN "running" CLR_RESET
      " · one pass per bot every %s · %s so far", every, passes);
  inf_show_kv(ctx, "status", val);
}

// The one model a digest is sent to, and the key that named it — which
// is the engine's default chat model until somebody gives acquisition
// its own.
static void
acq_show_digest(const cmd_ctx_t *ctx)
{
  const char *key;
  const char *model  = acquire_digest_model(&key);
  const char *effort = kv_get_str("acquire.digest_reasoning_effort");
  uint64_t    cap    = kv_get_uint("acquire.digest_max_tokens");
  char        val[INF_SHOW_LINE];
  char        part[96];

  if(model[0] == '\0' || !llm_model_exists(model))
  {
    inf_show_kv(ctx, "digest", CLR_RED "no model" CLR_RESET CLR_GRAY
        " · neither acquire.digest_model nor llm.default_chat_model names"
        " one" CLR_RESET);
    return;
  }

  snprintf(val, sizeof(val), CLR_WHITE "%s" CLR_RESET, model);

  if(effort[0] != '\0')
  {
    snprintf(part, sizeof(part), " · effort %s", effort);
    display_cat(val, sizeof(val), part);
  }

  if(cap > 0)
  {
    char n[32];

    inf_show_num(cap, n, sizeof n);
    snprintf(part, sizeof(part), " · %s tokens a digest", n);
    display_cat(val, sizeof(val), part);
  }

  snprintf(part, sizeof(part), CLR_GRAY " · from %s" CLR_RESET, key);
  display_cat(val, sizeof(val), part);

  inf_show_kv(ctx, "digest", val);
}

// The two gates between a page and a corpus.
static void
acq_show_keeps(const cmd_ctx_t *ctx, const acquire_cfg_t *cfg)
{
  char val[INF_SHOW_LINE];

  if(cfg->max_age_days > 0)
    snprintf(val, sizeof(val), "relevance %u of 100 and up · published"
        " in the last %u days", cfg->relevance_threshold, cfg->max_age_days);
  else
    snprintf(val, sizeof(val), "relevance %u of 100 and up · of any age",
        cfg->relevance_threshold);

  inf_show_kv(ctx, "keeps", val);
}

// One line of the pipeline: a right-aligned figure, then what qualifies
// it. A zero is drawn dim, so the eye lands on the stages that moved.
static void
acq_show_count(const cmd_ctx_t *ctx, const char *label, uint64_t v,
    const char *clr, const char *note)
{
  char num[32];
  char val[INF_SHOW_LINE];

  inf_show_num(v, num, sizeof num);
  display_align_right(num, sizeof num, ACQ_SHOW_NUM);

  if(v == 0)
    clr = CLR_GRAY;

  snprintf(val, sizeof(val), "%s%s%s", clr, num,
      clr[0] != '\0' ? CLR_RESET : "");

  if(note[0] != '\0')
  {
    display_cat(val, sizeof(val), "   " CLR_GRAY);
    display_cat(val, sizeof(val), note);
    display_cat(val, sizeof(val), CLR_RESET);
  }

  inf_show_kv(ctx, label, val);
}

// "3 errors" inside a gray note: red when there are any, and back to the
// note's gray afterwards.
static void
acq_show_trouble(uint64_t v, const char *noun, char *out, size_t cap)
{
  char n[32];

  inf_show_num(v, n, sizeof n);

  if(v > 0)
    snprintf(out, cap, CLR_RED "%s %s" CLR_GRAY, n, noun);
  else
    snprintf(out, cap, "%s %s", n, noun);
}

static void
acq_show_pipeline(const cmd_ctx_t *ctx, const acquire_cfg_t *cfg,
    const acquire_stats_t *s, const acq_show_bots_t *st)
{
  char note[INF_SHOW_LINE];
  char a[32];
  char b[32];
  char c[32];
  char d[64];
  char bad[64];

  snprintf(note, sizeof(note), "up to %u pages each",
      cfg->max_sources_per_query);

  if(st->own_pages > 0)
  {
    snprintf(d, sizeof(d), " · %zu topic%s", st->own_pages,
        st->own_pages == 1 ? " sets its own" : "s set their own");
    display_cat(note, sizeof(note), d);
  }

  acq_show_count(ctx, "searches", s->total_queries, "", note);

  inf_show_num(s->total_reactive_drained,     a, sizeof a);
  inf_show_num(s->total_reactive_dedup_drops, b, sizeof b);
  inf_show_num(s->total_reactive_rate_drops,  c, sizeof c);
  snprintf(note, sizeof(note), "%s looked up · %s repeats · %s over %u an"
      " hour", a, b, c, cfg->max_reactive_per_hour);

  if(st->waiting > 0)
  {
    snprintf(d, sizeof(d), " · " CLR_ORANGE "%u waiting" CLR_GRAY,
        st->waiting);
    display_cat(note, sizeof(note), d);
  }

  acq_show_count(ctx, "mentions", s->total_reactive_enqueued, "", note);

  if(cfg->sources_enabled)
  {
    inf_show_num(s->total_feed_304,       a, sizeof a);
    inf_show_num(s->total_feed_new_items, b, sizeof b);
    acq_show_trouble(s->total_feed_errors, "errors", bad, sizeof bad);
    snprintf(note, sizeof(note), "%s unchanged · %s new items · %s", a, b,
        bad);
  }

  else
    strlcpy(note, CLR_RED "off" CLR_GRAY " · acquire.sources_enabled is"
        " false", sizeof note);

  acq_show_count(ctx, "feeds", s->total_feed_fetches, "", note);

  inf_show_num(s->total_skip_stored,  a, sizeof a);
  inf_show_num(s->total_skip_rule,    b, sizeof b);
  inf_show_num(s->total_skip_learned, c, sizeof c);
  inf_show_num(s->total_skip_stale,   d, sizeof d);
  snprintf(note, sizeof(note), "%s already stored · %s by rule · %s on a"
      " skipped host · %s too old", a, b, c, d);
  acq_show_count(ctx, "skipped", s->total_skip_stored + s->total_skip_rule
      + s->total_skip_learned + s->total_skip_stale, "", note);

  snprintf(note, sizeof(note), "refused, or nothing to read · %zu hosts"
      " skipped", acq_skip_armed_count());
  acq_show_count(ctx, "blocked", s->total_fetch_unusable, "", note);

  acq_show_trouble(s->total_summaries_fail, "failed", bad, sizeof bad);
  inf_show_num(s->total_low_relevance, a, sizeof a);
  snprintf(note, sizeof(note), "%s · %s scored too low", bad, a);
  acq_show_count(ctx, "digests",
      s->total_summaries_ok + s->total_summaries_fail, "", note);

  acq_show_count(ctx, "stored", s->total_ingested, CLR_BOLD, "");
}

// Each bot, where its digests go, and how full that is.
static void
acq_show_bots(const cmd_ctx_t *ctx, const acq_show_bots_t *st)
{
  int  w_bot    = (int)strlen("bot");
  int  w_corpus = (int)strlen("corpus");
  char line[INF_SHOW_LINE];
  char cell[256];

  if(st->n == 0)
  {
    inf_show_kv(ctx, "bots", CLR_GRAY "none — a bot joins by declaring"
        " interests: and setting bot.<name>.acquired_corpus" CLR_RESET);
    return;
  }

  for(size_t i = 0; i < st->n; i++)
  {
    if((int)strlen(st->rows[i].name) > w_bot)
      w_bot = (int)strlen(st->rows[i].name);

    if((int)strlen(st->rows[i].corpus) > w_corpus)
      w_corpus = (int)strlen(st->rows[i].corpus);
  }

  strlcpy(line, "  " CLR_BOLD, sizeof line);
  inf_show_cell(line, sizeof(line), "bot",    w_bot,        false);
  inf_show_cell(line, sizeof(line), "corpus", w_corpus,     false);
  inf_show_cell(line, sizeof(line), "topics", 6,            true);
  inf_show_cell(line, sizeof(line), "feeds",  5,            true);
  inf_show_cell(line, sizeof(line), "pages",  ACQ_SHOW_NUM, true);
  display_cat(line, sizeof(line), "holds" CLR_RESET);
  cmd_reply_table_head(ctx, line);

  for(size_t i = 0; i < st->n; i++)
  {
    const acq_show_bot_t *b      = &st->rows[i];
    uint32_t              max_mb = (uint32_t)kv_get_bot_uint_or_default(
        b->name, "acquired_corpus_max_mb");
    uint32_t              ttl    = (uint32_t)kv_get_bot_uint(b->name,
        "acquired_corpus_ttl_days");

    strlcpy(line, "  ", sizeof line);

    snprintf(cell, sizeof(cell), CLR_WHITE "%s" CLR_RESET, b->name);
    inf_show_cell(line, sizeof(line), cell, w_bot, false);

    snprintf(cell, sizeof(cell), CLR_CYAN "%s" CLR_RESET, b->corpus);
    inf_show_cell(line, sizeof(line), cell, w_corpus, false);

    acq_show_count_cell(b->n_topics, true, cell, sizeof cell);
    inf_show_cell(line, sizeof(line), cell, 6, true);

    acq_show_count_cell(b->n_feeds, b->n_feeds > 0, cell, sizeof cell);
    inf_show_cell(line, sizeof(line), cell, 5, true);

    acq_show_count_cell(b->pages, b->known, cell, sizeof cell);
    inf_show_cell(line, sizeof(line), cell, ACQ_SHOW_NUM, true);

    if(b->known)
      snprintf(cell, sizeof(cell), "%.1f of %u MB",
          (double)b->bytes / (1024.0 * 1024.0), max_mb);
    else
      strlcpy(cell, CLR_GRAY "database did not answer" CLR_RESET,
          sizeof cell);

    display_cat(line, sizeof(line), cell);

    if(ttl > 0)
    {
      snprintf(cell, sizeof(cell), CLR_GRAY " · kept %u days" CLR_RESET,
          ttl);
      display_cat(line, sizeof(line), cell);
    }

    cmd_reply(ctx, line);
  }

  acq_show_cut(ctx, st->count, st->n);
}

void
cmd_show_acquire(const cmd_ctx_t *ctx)
{
  acquire_stats_t s;
  acquire_cfg_t   cfg;
  acq_show_bots_t st;
  char            left[160];
  char            when[48];

  acquire_get_stats(&s);

  pthread_mutex_lock(&acquire_cfg_mutex);
  cfg = acquire_cfg;
  pthread_mutex_unlock(&acquire_cfg_mutex);

  acq_show_bots_snapshot(&st, cfg.max_sources_per_query);
  acq_show_bots_holdings(&st);

  snprintf(left, sizeof(left), CLR_BOLD "acquire" CLR_RESET "  ·  %zu bot%s"
      " · %zu topic%s · %zu feed%s",
      st.count,  st.count  == 1 ? "" : "s",
      st.topics, st.topics == 1 ? "" : "s",
      st.feeds,  st.feeds  == 1 ? "" : "s");
  inf_show_since(s.since, when, sizeof when);
  inf_show_title(ctx, left, when);

  acq_show_status(ctx, &cfg, &s);
  acq_show_digest(ctx);
  acq_show_keeps(ctx, &cfg);
  acq_show_pipeline(ctx, &cfg, &s, &st);
  acq_show_bots(ctx, &st);

  inf_show_kv(ctx, "others", CLR_CYAN "show acquire topics  ·  show acquire"
      " feeds  ·  show acquire hosts" CLR_RESET);
}

// -----------------------------------------------------------------------
// show acquire topics [bot]
// -----------------------------------------------------------------------

typedef struct
{
  char     bot   [ACQUIRE_BOT_NAME_SZ];
  char     name  [ACQUIRE_TOPIC_NAME_SZ];
  char     source[ACQUIRE_TOPIC_CATEGORY_SZ + 8];
  uint32_t order;           // as the personality declared them
  uint32_t attention;
  uint32_t pages;           // the most one of its searches reads
  size_t   n_feeds;
  bool     counted;         // it has a row in acquire_topic_stats
  uint64_t searches;
  uint64_t stored;
  time_t   searched;        // its own last search, 0 = never
  time_t   mentioned;       // the last lookup a chat line started
} acq_show_topic_t;

typedef struct
{
  size_t           matched; // bots the [bot] argument selected
  size_t           bots;    // of those, the ones with a topic to draw
  size_t           count;   // topics matched, including rows not kept
  size_t           n;
  bool             own_pages; // some topic sets its own page limit
  acq_show_topic_t rows[ACQ_SHOW_ROWS];
} acq_show_topics_t;

static int
acq_show_topic_cmp(const void *a, const void *b)
{
  const acq_show_topic_t *x = a;
  const acq_show_topic_t *y = b;
  int                     c = strcmp(x->bot, y->bot);

  if(c != 0)
    return(c);

  return(x->order < y->order ? -1 : x->order > y->order);
}

// Where a topic's own searches look: the search category it names, behind
// Wikipedia when it asks for the encyclopedia first.
static void
acq_show_topic_source(const acquire_topic_t *t, char *out, size_t cap)
{
  sxng_category_t cat  = sxng_category_from_name(t->category);
  const char     *base = cat == SXNG_CAT_GENERAL ? "web"
                                                 : sxng_category_name(cat);

  snprintf(out, cap, "%s%s", t->encyclopedic ? "wiki, " : "", base);
}

static void
acq_show_topics_snapshot(const char *only, acq_show_topics_t *st)
{
  uint32_t pages;

  memset(st, 0, sizeof(*st));

  pthread_mutex_lock(&acquire_cfg_mutex);
  pages = acquire_cfg.max_sources_per_query;
  pthread_mutex_unlock(&acquire_cfg_mutex);

  pthread_rwlock_rdlock(&acquire_entries_lock);

  for(const acquire_bot_entry_t *e = acquire_entries; e != NULL; e = e->next)
  {
    if(!e->active || (only != NULL && strcmp(e->name, only) != 0))
      continue;

    st->matched++;
    st->bots += e->n_topics > 0;

    for(size_t i = 0; i < e->n_topics; i++)
    {
      const acquire_topic_t *t = &e->topics[i];
      acq_show_topic_t      *r;

      st->count++;

      if(st->n >= ACQ_SHOW_ROWS)
        continue;

      r = &st->rows[st->n++];

      strlcpy(r->bot,  e->name, sizeof r->bot);
      strlcpy(r->name, t->name, sizeof r->name);
      acq_show_topic_source(t, r->source, sizeof r->source);

      r->order     = (uint32_t)i;
      r->attention = t->proactive_weight;
      r->pages     = t->max_sources > 0 ? t->max_sources : pages;
      r->n_feeds   = t->n_feeds;

      st->own_pages = st->own_pages || r->pages != pages;
    }
  }

  pthread_rwlock_unlock(&acquire_entries_lock);

  qsort(st->rows, st->n, sizeof st->rows[0], acq_show_topic_cmp);
}

// Lay each topic's lifetime totals over its row. A topic that has never
// run has no row in the table, and keeps its dashes.
static void
acq_show_topics_totals(acq_show_topics_t *st)
{
  db_result_t *res = db_result_alloc();

  if(db_query(
      "SELECT bot_name, topic_name, total_queries, total_ingested,"
      " COALESCE(EXTRACT(EPOCH FROM last_proactive)::bigint, 0),"
      " COALESCE(EXTRACT(EPOCH FROM last_reactive)::bigint, 0)"
      " FROM acquire_topic_stats", res) != SUCCESS || !res->ok)
  {
    db_result_free(res);
    return;
  }

  for(uint32_t r = 0; r < res->rows; r++)
  {
    char bot  [ACQUIRE_BOT_NAME_SZ];
    char topic[ACQUIRE_TOPIC_NAME_SZ];

    db_result_copy(bot,   sizeof(bot),   res, r, 0);
    db_result_copy(topic, sizeof(topic), res, r, 1);

    for(size_t i = 0; i < st->n; i++)
    {
      acq_show_topic_t *t = &st->rows[i];

      if(strcmp(t->bot, bot) != 0 || strcmp(t->name, topic) != 0)
        continue;

      t->counted   = true;
      t->searches  = (uint64_t)db_result_get_i64(res, r, 2, 0);
      t->stored    = (uint64_t)db_result_get_i64(res, r, 3, 0);
      t->searched  = (time_t)db_result_get_i64(res, r, 4, 0);
      t->mentioned = (time_t)db_result_get_i64(res, r, 5, 0);
      break;
    }
  }

  db_result_free(res);
}

// `attention` as a personality writes it: the word where there is one.
static void
acq_show_attention(uint32_t w, char *out, size_t cap)
{
  switch(w)
  {
    case 0:   strlcpy(out, CLR_GRAY "off" CLR_RESET, cap); break;
    case 25:  strlcpy(out, "low",    cap);                 break;
    case 50:  strlcpy(out, "normal", cap);                 break;
    case 100: strlcpy(out, "high",   cap);                 break;
    default:  snprintf(out, cap, "%u", w);                 break;
  }
}

static void
acq_show_ago_cell(time_t then, time_t now, char *out, size_t cap)
{
  char ago[32];

  inf_show_ago(then, now, ago, sizeof ago);

  if(then > 0)
    strlcpy(out, ago, cap);
  else
    snprintf(out, cap, CLR_GRAY "%s" CLR_RESET, ago);
}

void
cmd_show_acquire_topics(const cmd_ctx_t *ctx)
{
  const char       *only     = acq_show_bot_arg(ctx);
  int               w_topic  = (int)strlen("topic");
  int               w_source = (int)strlen("source");
  time_t            now      = time(NULL);
  const char       *group    = "";
  bool              col_src  = false;
  acq_show_topics_t st;
  char              window[ACQUIRE_TOPIC_CATEGORY_SZ + 48];
  char              right[200];
  char              line[INF_SHOW_LINE];
  char              cell[256];

  acq_show_topics_snapshot(only, &st);

  if(st.matched == 0 && only != NULL)
  {
    acq_show_no_bot(ctx, only);
    return;
  }

  if(st.n == 0)
  {
    inf_show_title(ctx, CLR_BOLD "acquire" CLR_RESET "  ·  topics", "");
    cmd_reply(ctx, "  " CLR_GRAY "none registered" CLR_RESET);
    return;
  }

  acq_show_topics_totals(&st);

  for(size_t i = 0; i < st.n; i++)
  {
    if((int)display_vis_len(st.rows[i].name) > w_topic)
      w_topic = (int)display_vis_len(st.rows[i].name);

    if((int)strlen(st.rows[i].source) > w_source)
      w_source = (int)strlen(st.rows[i].source);

    if(strcmp(st.rows[i].source, st.rows[0].source) != 0)
      col_src = true;
  }

  // A source every topic shares says nothing down a column, so the title
  // carries it and the column is not drawn (include/display.h).
  if(col_src)
    strlcpy(window, "lifetime totals", sizeof window);
  else
    snprintf(window, sizeof(window), "all search %s · lifetime totals",
        st.rows[0].source);

  acq_show_scope(st.count, "topic", st.bots, st.rows[0].bot, window, right,
      sizeof right);
  inf_show_title(ctx, CLR_BOLD "acquire" CLR_RESET "  ·  topics", right);

  strlcpy(line, "  " CLR_BOLD, sizeof line);
  inf_show_cell(line, sizeof(line), "topic",     w_topic,  false);
  inf_show_cell(line, sizeof(line), "attention", 9,        false);

  if(col_src)
    inf_show_cell(line, sizeof(line), "source", w_source, false);

  // The summary card states the engine's page limit. The column is for
  // the bots where that is not the whole story.
  if(st.own_pages)
    inf_show_cell(line, sizeof(line), "pages", 5, true);

  inf_show_cell(line, sizeof(line), "feeds",     5,        true);
  inf_show_cell(line, sizeof(line), "searches",  8,        true);
  inf_show_cell(line, sizeof(line), "stored",    ACQ_SHOW_NUM, true);
  inf_show_cell(line, sizeof(line), "searched",  8,        false);
  display_cat(line, sizeof(line), "mentioned" CLR_RESET);
  cmd_reply_table_head(ctx, line);

  for(size_t i = 0; i < st.n; i++)
  {
    const acq_show_topic_t *t = &st.rows[i];

    if(st.bots > 1 && strcmp(t->bot, group) != 0)
    {
      group = t->bot;
      acq_show_group(ctx, group);
    }

    strlcpy(line, "  ", sizeof line);

    snprintf(cell, sizeof(cell), CLR_WHITE "%s" CLR_RESET, t->name);
    inf_show_cell(line, sizeof(line), cell, w_topic, false);

    acq_show_attention(t->attention, cell, sizeof cell);
    inf_show_cell(line, sizeof(line), cell, 9, false);

    if(col_src)
      inf_show_cell(line, sizeof(line), t->source, w_source, false);

    if(st.own_pages)
    {
      snprintf(cell, sizeof(cell), "%u", t->pages);
      inf_show_cell(line, sizeof(line), cell, 5, true);
    }

    acq_show_count_cell(t->n_feeds, t->n_feeds > 0, cell, sizeof cell);
    inf_show_cell(line, sizeof(line), cell, 5, true);

    acq_show_count_cell(t->searches, t->counted, cell, sizeof cell);
    inf_show_cell(line, sizeof(line), cell, 8, true);

    acq_show_count_cell(t->stored, t->counted, cell, sizeof cell);
    inf_show_cell(line, sizeof(line), cell, ACQ_SHOW_NUM, true);

    acq_show_ago_cell(t->searched, now, cell, sizeof cell);
    inf_show_cell(line, sizeof(line), cell, 8, false);

    acq_show_ago_cell(t->mentioned, now, cell, sizeof cell);
    display_cat(line, sizeof(line), cell);

    cmd_reply(ctx, line);
  }

  acq_show_cut(ctx, st.count, st.n);
}

// -----------------------------------------------------------------------
// show acquire feeds [bot]
// -----------------------------------------------------------------------

typedef struct
{
  char                bot  [ACQUIRE_BOT_NAME_SZ];
  char                topic[ACQUIRE_TOPIC_NAME_SZ];
  char                url  [ACQUIRE_FEED_URL_SZ];
  acquire_feed_kind_t kind;
  uint32_t            order;      // as the personality declared them
  uint32_t            every;      // seconds between checks
  time_t              checked;    // 0 = not since the counters began
  uint32_t            checks;
  uint32_t            fresh;      // items it had not handed over before
  uint32_t            errors;
} acq_show_feed_t;

typedef struct
{
  size_t           matched;       // bots the [bot] argument selected
  size_t           bots;          // of those, the ones that declare a feed
  size_t           count;         // feeds matched, including rows not kept
  size_t           n;
  acq_show_feed_t *rows;          // ACQ_SHOW_ROWS of them, caller's heap
} acq_show_feeds_t;

static int
acq_show_feed_cmp(const void *a, const void *b)
{
  const acq_show_feed_t *x = a;
  const acq_show_feed_t *y = b;
  int                    c = strcmp(x->bot, y->bot);

  if(c != 0)
    return(c);

  return(x->order < y->order ? -1 : x->order > y->order);
}

static void
acq_show_feeds_snapshot(const char *only, acq_show_feeds_t *st)
{
  pthread_rwlock_rdlock(&acquire_entries_lock);

  for(const acquire_bot_entry_t *e = acquire_entries; e != NULL; e = e->next)
  {
    if(!e->active || (only != NULL && strcmp(e->name, only) != 0))
      continue;

    st->matched++;
    st->bots += e->n_feeds_total > 0;

    for(size_t k = 0; k < e->n_feeds_total; k++)
    {
      const acquire_feed_t       *f  = &e->feeds[k];
      const acquire_feed_state_t *fs = &e->feed_state[k];
      acq_show_feed_t            *r;

      st->count++;

      if(st->n >= ACQ_SHOW_ROWS)
        continue;

      r = &st->rows[st->n++];

      strlcpy(r->bot,   e->name, sizeof r->bot);
      strlcpy(r->topic, e->topics[e->feed_topic_idx[k]].name,
          sizeof r->topic);
      strlcpy(r->url,   f->url,  sizeof r->url);

      r->kind    = f->kind;
      r->order   = (uint32_t)k;
      r->every   = f->cadence_secs;
      r->checked = fs->last_fetched;
      r->checks  = fs->n_fetches;
      r->fresh   = fs->n_new_items;
      r->errors  = fs->n_errors;
    }
  }

  pthread_rwlock_unlock(&acquire_entries_lock);

  qsort(st->rows, st->n, sizeof st->rows[0], acq_show_feed_cmp);
}

static void
acq_show_feed_row(const cmd_ctx_t *ctx, const acq_show_feed_t *f,
    int w_topic, time_t now)
{
  char line[INF_SHOW_LINE + ACQUIRE_FEED_URL_SZ];
  char cell[ACQUIRE_FEED_URL_SZ + 8];

  strlcpy(line, "  ", sizeof line);

  snprintf(cell, sizeof(cell), CLR_WHITE "%s" CLR_RESET, f->topic);
  inf_show_cell(line, sizeof(line), cell, w_topic, false);

  inf_show_cell(line, sizeof(line),
      f->kind == ACQUIRE_FEED_RSS ? "rss" : "page", 4, false);

  inf_show_span(f->every, cell, sizeof cell);
  inf_show_cell(line, sizeof(line), cell, 5, true);

  if(f->checked > 0)
    inf_show_ago(f->checked, now, cell, sizeof cell);
  else
    strlcpy(cell, CLR_GRAY "not yet" CLR_RESET, sizeof cell);

  inf_show_cell(line, sizeof(line), cell, 8, false);

  acq_show_count_cell(f->checks, f->checks > 0, cell, sizeof cell);
  inf_show_cell(line, sizeof(line), cell, 6, true);

  acq_show_count_cell(f->fresh, f->checks > 0, cell, sizeof cell);
  inf_show_cell(line, sizeof(line), cell, 5, true);

  if(f->errors > 0)
    snprintf(cell, sizeof(cell), CLR_RED "%u" CLR_RESET, f->errors);
  else
    acq_show_count_cell(0, f->checks > 0, cell, sizeof cell);

  inf_show_cell(line, sizeof(line), cell, 6, true);

  display_fit(f->url, ACQ_SHOW_WIDE_COLS, cell, sizeof(cell), "…");
  display_cat(line, sizeof(line), CLR_GRAY);
  display_cat(line, sizeof(line), cell);
  display_cat(line, sizeof(line), CLR_RESET);

  cmd_reply(ctx, line);
}

void
cmd_show_acquire_feeds(const cmd_ctx_t *ctx)
{
  const char      *only    = acq_show_bot_arg(ctx);
  int              w_topic = (int)strlen("topic");
  time_t           now     = time(NULL);
  const char      *group   = "";
  acq_show_feeds_t st      = { 0 };
  acquire_stats_t  s;
  bool             enabled;
  char             when[48];
  char             right[200];
  char             line[INF_SHOW_LINE];

  // On the heap: a row carries its address whole, a kilobyte of it.
  st.rows = mem_alloc(ACQUIRE_CTX, "show_feeds",
      sizeof(*st.rows) * ACQ_SHOW_ROWS);

  acq_show_feeds_snapshot(only, &st);

  if(st.matched == 0 && only != NULL)
  {
    acq_show_no_bot(ctx, only);
    mem_free(st.rows);
    return;
  }

  pthread_mutex_lock(&acquire_cfg_mutex);
  enabled = acquire_cfg.sources_enabled;
  pthread_mutex_unlock(&acquire_cfg_mutex);

  if(st.n == 0)
  {
    inf_show_title(ctx, CLR_BOLD "acquire" CLR_RESET "  ·  feeds", "");
    cmd_reply(ctx, "  " CLR_GRAY "none declared — a personality adds one"
        " with watch: on a topic" CLR_RESET);
    mem_free(st.rows);
    return;
  }

  for(size_t i = 0; i < st.n; i++)
    if((int)display_vis_len(st.rows[i].topic) > w_topic)
      w_topic = (int)display_vis_len(st.rows[i].topic);

  acquire_get_stats(&s);
  inf_show_since(s.since, when, sizeof when);
  acq_show_scope(st.count, "feed", st.bots, st.rows[0].bot, when, right,
      sizeof right);
  inf_show_title(ctx, CLR_BOLD "acquire" CLR_RESET "  ·  feeds", right);

  if(!enabled)
    cmd_reply(ctx, "  " CLR_RED "feeds are switched off" CLR_RESET CLR_GRAY
        " · acquire.sources_enabled is false, so none of these is checked"
        CLR_RESET);

  strlcpy(line, "  " CLR_BOLD, sizeof line);
  inf_show_cell(line, sizeof(line), "topic",   w_topic, false);
  inf_show_cell(line, sizeof(line), "kind",    4,       false);
  inf_show_cell(line, sizeof(line), "every",   5,       true);
  inf_show_cell(line, sizeof(line), "checked", 8,       false);
  inf_show_cell(line, sizeof(line), "checks",  6,       true);
  inf_show_cell(line, sizeof(line), "new",     5,       true);
  inf_show_cell(line, sizeof(line), "errors",  6,       true);
  display_cat(line, sizeof(line), "address" CLR_RESET);
  cmd_reply_table_head(ctx, line);

  for(size_t i = 0; i < st.n; i++)
  {
    if(st.bots > 1 && strcmp(st.rows[i].bot, group) != 0)
    {
      group = st.rows[i].bot;
      acq_show_group(ctx, group);
    }

    acq_show_feed_row(ctx, &st.rows[i], w_topic, now);
  }

  acq_show_cut(ctx, st.count, st.n);
  mem_free(st.rows);
}

// -----------------------------------------------------------------------
// show acquire hosts
// -----------------------------------------------------------------------

// A host whose last fetch succeeded has nothing to say and is left out.

#define ACQ_HOSTS_STATE   11     // "skipped 14h"
#define ACQ_HOSTS_PAGES   8      // "32 of 32"
#define ACQ_HOSTS_ANSWER  15     // "451 legal block"
#define ACQ_HOSTS_LAST    8      // "14d ago"

// What DISPLAY_COLS leaves the host once the indent, the four columns
// after it and their separators are paid for.
#define ACQ_HOSTS_HOST    (DISPLAY_COLS - 2 - (2 + ACQ_HOSTS_STATE) \
    - (2 + ACQ_HOSTS_PAGES) - (2 + ACQ_HOSTS_ANSWER) - (2 + ACQ_HOSTS_LAST))

typedef struct
{
  char    host[ACQUIRE_HOST_SZ];
  int64_t pages;        // distinct unreadable pages since its last success
  int64_t status;       // of the most recent one
  time_t  until;        // skipped until then; 0 = it is being fetched
  time_t  failed;       // when the most recent one failed
} acq_show_host_t;

// What the site said, in words: the status alone tells an operator
// nothing they can act on, and a 200 here is the opposite of a success.
static void
acq_show_answer(int64_t status, char *out, size_t cap)
{
  switch(status)
  {
    case 200: strlcpy(out, "nothing to read", cap); break;
    case 401: strlcpy(out, "401 login wall",  cap); break;
    case 403: strlcpy(out, "403 refused",     cap); break;
    case 451: strlcpy(out, "451 legal block", cap); break;
    case 0:   strlcpy(out, ACQ_SHOW_NONE,     cap); break;
    default:  snprintf(out, cap, "%" PRId64, status); break;
  }
}

// Skipped, with how long is left; on trial, once a skip has lapsed and
// the next page from the host decides; otherwise still counting.
static void
acq_show_host_state(const acq_show_host_t *h, uint32_t n_fail, time_t now,
    char *out, size_t cap)
{
  char span[24];

  if(h->until > now)
  {
    inf_show_span((int64_t)(h->until - now), span, sizeof span);
    snprintf(out, cap, CLR_RED "skipped" CLR_RESET " %s", span);
  }

  else if(n_fail > 0 && h->pages >= (int64_t)n_fail)
    strlcpy(out, CLR_YELLOW "on trial" CLR_RESET, cap);

  else
    strlcpy(out, "failing", cap);
}

static void
acq_show_hosts_foot(const cmd_ctx_t *ctx, uint32_t n_fail, uint32_t n_days)
{
  const char *rx = kv_get_str("acquire.page_url_skip_regex");
  char        val[INF_SHOW_LINE];
  char        fit[ACQ_SHOW_WIDE_COLS * 4 + 8];

  if(n_fail == 0)
    strlcpy(val, CLR_GRAY "off — acquire.host_skip_failures is 0, so no"
        " host is ever skipped for failing" CLR_RESET, sizeof val);
  else
    snprintf(val, sizeof(val), CLR_GRAY "a host is skipped for %u day%s"
        " after %u unreadable page%s in a row" CLR_RESET,
        n_days, n_days == 1 ? "" : "s", n_fail, n_fail == 1 ? "" : "s");

  inf_show_kv(ctx, "learning", val);
  inf_show_kv(ctx, "to forget", CLR_CYAN "acquire unskip <host>" CLR_RESET);

  // Fitted, so a long pattern cannot push CLR_RESET off the end of the
  // line and bleed gray into the replies after it.
  display_fit(rx[0] != '\0' ? rx : "none", ACQ_SHOW_WIDE_COLS, fit,
      sizeof(fit), "…");
  snprintf(val, sizeof(val), CLR_GRAY "%s" CLR_RESET, fit);
  inf_show_kv(ctx, "rule", val);
}

void
cmd_show_acquire_hosts(const cmd_ctx_t *ctx)
{
  db_result_t *res     = db_result_alloc();
  time_t       now     = time(NULL);
  int          w_host  = (int)strlen("host");
  int64_t      total   = 0;
  int64_t      skipped = 0;
  uint32_t     n_fail;
  uint32_t     n_days;
  char         right[96];
  char         line[INF_SHOW_LINE];
  char         cell[ACQUIRE_HOST_SZ + 16];

  // Skipped hosts first, then the most recent failures. The two window
  // counts are taken before the LIMIT, so the title and the cut line
  // speak for every row and not only the ones drawn.
  if(db_query(
      "SELECT host, cardinality(fail_urls), COALESCE(last_status, 0),"
      " CASE WHEN skip_until > NOW()"
      "  THEN EXTRACT(EPOCH FROM skip_until)::bigint ELSE 0 END,"
      " COALESCE(EXTRACT(EPOCH FROM last_fail_at)::bigint, 0),"
      " COUNT(*) OVER (),"
      " COUNT(*) FILTER (WHERE skip_until > NOW()) OVER ()"
      " FROM acquire_host_skip"
      " WHERE cardinality(fail_urls) > 0 OR skip_until > NOW()"
      " ORDER BY (skip_until > NOW()) DESC NULLS LAST,"
      "  last_fail_at DESC NULLS LAST"
      " LIMIT " ACQ_SHOW_STR(ACQ_SHOW_ROWS), res) != SUCCESS || !res->ok)
  {
    cmd_reply(ctx, "show acquire hosts: the database did not answer");
    db_result_free(res);
    return;
  }

  pthread_mutex_lock(&acquire_cfg_mutex);
  n_fail = acquire_cfg.host_skip_failures;
  n_days = acquire_cfg.host_skip_days;
  pthread_mutex_unlock(&acquire_cfg_mutex);

  if(res->rows > 0)
  {
    total   = db_result_get_i64(res, 0, 5, 0);
    skipped = db_result_get_i64(res, 0, 6, 0);
  }

  snprintf(right, sizeof(right), "%" PRId64 " skipped · %" PRId64
      " failing", skipped, total - skipped);
  inf_show_title(ctx, CLR_BOLD "acquire" CLR_RESET "  ·  hosts", right);

  if(res->rows == 0)
    cmd_reply(ctx, "  " CLR_GRAY "no host is failing or skipped" CLR_RESET);

  for(uint32_t r = 0; r < res->rows; r++)
  {
    int len;

    db_result_copy(cell, sizeof(cell), res, r, 0);
    len = (int)display_vis_len(cell);

    if(len > w_host)
      w_host = len < ACQ_HOSTS_HOST ? len : ACQ_HOSTS_HOST;
  }

  if(res->rows > 0)
  {
    strlcpy(line, "  " CLR_BOLD, sizeof line);
    inf_show_cell(line, sizeof(line), "host",   w_host,           false);
    inf_show_cell(line, sizeof(line), "state",  ACQ_HOSTS_STATE,  false);
    inf_show_cell(line, sizeof(line), "pages",  ACQ_HOSTS_PAGES,  false);
    inf_show_cell(line, sizeof(line), "answer", ACQ_HOSTS_ANSWER, false);
    display_cat(line, sizeof(line), "failed" CLR_RESET);
    cmd_reply_table_head(ctx, line);
  }

  for(uint32_t r = 0; r < res->rows; r++)
  {
    acq_show_host_t h;

    db_result_copy(h.host, sizeof(h.host), res, r, 0);

    h.pages  = db_result_get_i64(res, r, 1, 0);
    h.status = db_result_get_i64(res, r, 2, 0);
    h.until  = (time_t)db_result_get_i64(res, r, 3, 0);
    h.failed = (time_t)db_result_get_i64(res, r, 4, 0);

    strlcpy(line, "  ", sizeof line);

    // One column off the budget for the ellipsis (include/display.h).
    display_fit(h.host, ACQ_HOSTS_HOST - 1, cell, sizeof(cell), "…");
    inf_show_cell(line, sizeof(line), cell, w_host, false);

    acq_show_host_state(&h, n_fail, now, cell, sizeof cell);
    inf_show_cell(line, sizeof(line), cell, ACQ_HOSTS_STATE, false);

    if(n_fail > 0)
      snprintf(cell, sizeof(cell), "%" PRId64 " of %u", h.pages, n_fail);
    else
      snprintf(cell, sizeof(cell), "%" PRId64, h.pages);

    inf_show_cell(line, sizeof(line), cell, ACQ_HOSTS_PAGES, false);

    acq_show_answer(h.status, cell, sizeof cell);
    inf_show_cell(line, sizeof(line), cell, ACQ_HOSTS_ANSWER, false);

    acq_show_ago_cell(h.failed, now, cell, sizeof cell);
    display_cat(line, sizeof(line), cell);

    cmd_reply(ctx, line);
  }

  acq_show_cut(ctx, (size_t)total, res->rows);
  db_result_free(res);

  acq_show_hosts_foot(ctx, n_fail, n_days);
}
