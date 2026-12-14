// botmanager — MIT
// Chat bot memory store: RAG retrieval (cosine scan, top-K, dossier/user
// async paths).

#define MEMORY_INTERNAL
#include "memory.h"

#include "db.h"
#include "hold.h"
#include "inference.h"
#include "method.h"
#include "task.h"

#include <ctype.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Retrieval (Chunk D)

// Scored hit buffer entry.
typedef struct
{
  int64_t id;
  float   score;
} memory_hit_t;

// How many hits the recall scan asks for per slot it may keep.
//
// The scan ranks by cosine alone, so a line somebody repeated verbatim
// wins as many slots as it has copies (three, measured — `TODO.md
// §CHAT-RECALL-DEDUP-1`). Deduping a top-K-sized fetch would only make
// the block *smaller*; over-fetching first means the slots a duplicate
// vacates are backfilled with rows that would otherwise never have been
// looked at.
#define MEMORY_RECALL_OVERFETCH 3

// Ceiling on everything the recall path holds on the stack: the hit
// buffer, the hydrated rows, and the dedup's ranking scratch. It is also
// the hard clamp on the over-fetch, so `recall_top_k` at its own maximum
// simply stops over-fetching rather than overrunning anything.
#define MEMORY_RECALL_SCRATCH 64

// mem_venue_t as SQL conditions over conversation_log x, built once per
// retrieval because the recall scan runs after the caller has gone.
#define MEMORY_SCOPE_SZ       (MEM_PUBLIC_KINDS_SZ + 4 * MEM_MSG_CHANNEL_SZ \
                               + 4 * MEM_MSG_METHOD_SZ + 256)

typedef struct
{
  char recall[MEMORY_SCOPE_SZ];    // the speaker's own lines
  char mention[MEMORY_SCOPE_SZ];   // other people's lines about them
} memory_scope_t;

// Collects ",'<kind>'" for every method whose rooms are public. Speech is
// not: it was said to whoever was in earshot. A kind that does not fit
// is left out, which makes its lines private.
static void
memory_scope_kind_cb(const char *name, const char *kind,
    method_state_t state, uint64_t msg_in, uint64_t msg_out,
    uint32_t sub_count, time_t connected_at, void *data)
{
  char          *list = data;
  size_t         used = strlen(list);
  method_inst_t *m    = method_find(name);
  char          *esc;

  (void)state;
  (void)msg_in;
  (void)msg_out;
  (void)sub_count;
  (void)connected_at;

  if(m == NULL)
    return;

  if((method_inst_caps(m) & METHOD_CAP_SPOKEN) == 0
      && (esc = db_escape(kind)) != NULL)
  {
    int n = snprintf(list + used, MEM_PUBLIC_KINDS_SZ - used, ",'%s'", esc);

    if(n < 0 || (size_t)n >= MEM_PUBLIC_KINDS_SZ - used)
      list[used] = '\0';

    mem_free(esc);
  }

  method_release(m);
}

void
memory_public_kinds(char list[MEM_PUBLIC_KINDS_SZ])
{
  list[0] = '\0';
  method_iterate_instances(memory_scope_kind_cb, list);
}

// Every arm that cannot build a condition leaves "FALSE": recalling
// nothing is the answer when the venue cannot be judged.
static void
memory_scope_build(const mem_venue_t *v, memory_scope_t *out)
{
  char  kinds[MEM_PUBLIC_KINDS_SZ];
  char  shown[MEMORY_SCOPE_SZ];
  char *meth;
  char *chan;
  int   n;

  strlcpy(out->recall,  "FALSE", sizeof(out->recall));
  strlcpy(out->mention, "FALSE", sizeof(out->mention));

  if(v == NULL || v->method == NULL || v->channel == NULL)
    return;

  meth = db_escape(v->method);
  chan = db_escape(v->channel);

  if(meth != NULL && chan != NULL)
  {
    memory_public_kinds(kinds);

    strlcpy(shown, "FALSE", sizeof(shown));

    if(v->shown_since > 0)
      snprintf(shown, sizeof(shown), MEM_ROW_SHOWN_SQL, meth, chan,
          (int64_t)v->shown_since);

    n = snprintf(out->recall, sizeof(out->recall), MEM_SCOPE_RECALL_SQL,
        kinds, meth, chan, shown);

    if(n < 0 || (size_t)n >= sizeof(out->recall))
      strlcpy(out->recall, "FALSE", sizeof(out->recall));

    n = snprintf(out->mention, sizeof(out->mention), MEM_SCOPE_MENTION_SQL,
        kinds, shown);

    if(n < 0 || (size_t)n >= sizeof(out->mention))
      strlcpy(out->mention, "FALSE", sizeof(out->mention));
  }

  if(meth != NULL) mem_free(meth);
  if(chan != NULL) mem_free(chan);
}

// In-place insertion into a top-K buffer (sorted descending).
static void
memory_topk_insert(memory_hit_t *buf, size_t cap, size_t *n_out,
    int64_t id, float score)
{
  size_t n = *n_out;
  size_t pos;

  if(n < cap)
  {
    size_t pos = n;
    while(pos > 0 && buf[pos - 1].score < score)
    {
      buf[pos] = buf[pos - 1];
      pos--;
    }
    buf[pos].id = id;
    buf[pos].score = score;
    *n_out = n + 1;
    return;
  }

  if(score <= buf[cap - 1].score)
    return;

  pos = cap - 1;
  while(pos > 0 && buf[pos - 1].score < score)
  {
    buf[pos] = buf[pos - 1];
    pos--;
  }
  buf[pos].id = id;
  buf[pos].score = score;
}

// Scan an embedding table and accumulate top-K hits against qvec.
// join_sql is the "FROM ... WHERE ..." clause (no trailing AND); this
// helper appends the model/dim filter. id_col is the embedding-table PK
// (fact_id or msg_id).
static void
memory_scan_embeddings(const char *join_sql, const char *id_col,
    const char *model, uint32_t dim, const float *qvec,
    memory_hit_t *buf, size_t cap, size_t *n_out)
{
  char *e_model = db_escape(model);
  db_result_t *res;
  size_t sz;
  char *sql;

  if(e_model == NULL) return;

  sz = strlen(join_sql) + strlen(e_model) + 256;
  sql = mem_alloc("memory", "rag_scan_sql", sz);

  snprintf(sql, sz,
      "SELECT e.%s, e.vec %s AND e.model = '%s' AND e.dim = %u",
      id_col, join_sql, e_model, dim);

  res = db_result_alloc();

  if(db_query(sql, res) != SUCCESS || !res->ok)
  {
    if(res->error[0] != '\0')
      clam(CLAM_WARN, "memory", "retrieve scan: %s", res->error);
    db_result_free(res);
    mem_free(sql);
    mem_free(e_model);
    return;
  }

  for(uint32_t i = 0; i < res->rows; i++)
  {
    const char *id_s  = db_result_get(res, i, 0);
    const char *vec_s = db_result_get(res, i, 1);
    float score;
    int64_t id;
    float *rv;

    if(id_s == NULL || vec_s == NULL) continue;

    rv = memory_bytea_to_vec(vec_s, dim);
    if(rv == NULL) continue;

    score = memory_cosine(qvec, rv, dim);
    id = (int64_t)strtoll(id_s, NULL, 10);

    memory_topk_insert(buf, cap, n_out, id, score);
    mem_free(rv);
  }

  db_result_free(res);
  mem_free(sql);
  mem_free(e_model);
}

// Composes "(id,id,...)". snprintf returns what it *would* have written, so
// accumulating it blindly walks `w` past out_sz and makes `out_sz - w`
// underflow into a huge size_t — the write then runs off the end. Stop at
// the last id that fits and always close the parenthesis.
static void
memory_build_in_list(char *out, size_t out_sz,
    const memory_hit_t *hits, size_t n)
{
  size_t w = 0;
  int    r;

  if(out == NULL || out_sz < 3)
    return;

  out[w++] = '(';

  for(size_t i = 0; i < n; i++)
  {
    // One byte held back for the ')'.
    r = snprintf(out + w, out_sz - w - 1, "%s%" PRId64,
        (i == 0) ? "" : ",", hits[i].id);

    if(r < 0 || (size_t)r >= out_sz - w - 1)
      break;

    w += (size_t)r;
  }

  out[w++] = ')';
  out[w]   = '\0';
}

// A retrieved row, with its speaker. An EXCHANGE_OUT row carries the
// ADDRESSEE's dossier, so the bot's own name is the speaker there.
#define MEMORY_MSG_SELECT \
    "SELECT x.id, x.ns_id, COALESCE(x.user_id, 0)," \
    " COALESCE(x.dossier_id, 0), x.bot_name, x.method, x.channel, x.kind," \
    " x.text, EXTRACT(EPOCH FROM x.ts)::bigint," \
    " CASE WHEN x.kind = 2 THEN x.bot_name" \
    "      ELSE COALESCE(d.display_label, '') END" \
    " FROM conversation_log x LEFT JOIN dossier d ON d.id = x.dossier_id"

static void
memory_parse_msg_row(const db_result_t *r, uint32_t row, mem_msg_t *m)
{
  const char *v;
  memset(m, 0, sizeof(*m));

  v = db_result_get(r, row, 0); if(v) m->id = (int64_t)strtoll(v, NULL, 10);
  v = db_result_get(r, row, 1); if(v) m->ns_id = (int)strtol(v, NULL, 10);
  v = db_result_get(r, row, 2); if(v) m->user_id_or_0 = (int)strtol(v, NULL, 10);
  v = db_result_get(r, row, 3); if(v) m->dossier_id = (int64_t)strtoll(v, NULL, 10);
  v = db_result_get(r, row, 4); if(v) snprintf(m->bot_name, sizeof(m->bot_name), "%s", v);
  v = db_result_get(r, row, 5); if(v) snprintf(m->method,   sizeof(m->method),   "%s", v);
  v = db_result_get(r, row, 6); if(v) snprintf(m->channel,  sizeof(m->channel),  "%s", v);
  v = db_result_get(r, row, 7); if(v) m->kind = (mem_msg_kind_t)strtol(v, NULL, 10);
  v = db_result_get(r, row, 8); if(v) snprintf(m->text,     sizeof(m->text),     "%s", v);
  v = db_result_get(r, row, 9); if(v) m->ts = (time_t)strtoll(v, NULL, 10);
  v = db_result_get(r, row, 10); if(v) strlcpy(m->speaker, v, sizeof(m->speaker));
}

// Hydrate cosine hits into full conversation_log rows and deliver them.
// Facts are never delivered here: they are dossier-keyed and have no
// embedding table, so the only cosine-searchable corpus is the log.
static void
memory_deliver_hits(const memory_hit_t *msg_hits, size_t n_msgs,
    memory_retrieve_cb_t cb, void *user)
{
  mem_msg_t  *msgs  = NULL;
  size_t      nm    = 0;

  if(n_msgs > 0)
  {
    char in_list[32 * 64];
    db_result_t *res;
    // Sized off the IN-list rather than a round number: a truncated query
    // is not a shorter query, it is a syntax error.
    char sql[sizeof(in_list) + 512];

    memory_build_in_list(in_list, sizeof(in_list), msg_hits, n_msgs);

    // `IN (...)` returns rows in whatever order Postgres likes, which is
    // not the ranking msg_hits already holds. Hydrate into a scratch
    // array, then emit in hit order so the caller sees best-match-first
    // and carries the cosine that earned each row its place.
    snprintf(sql, sizeof(sql),
        MEMORY_MSG_SELECT " WHERE x.id IN %s", in_list);

    res = db_result_alloc();

    if(db_query(sql, res) == SUCCESS && res->ok && res->rows > 0)
    {
      mem_msg_t *rows = mem_alloc("memory", "rag_rows",
          sizeof(mem_msg_t) * res->rows);

      msgs = mem_alloc("memory", "rag_msgs",
          sizeof(mem_msg_t) * res->rows);

      for(uint32_t i = 0; i < res->rows; i++)
        memory_parse_msg_row(res, i, &rows[i]);

      for(size_t h = 0; h < n_msgs && nm < res->rows; h++)
        for(uint32_t i = 0; i < res->rows; i++)
          if(rows[i].id == msg_hits[h].id)
          {
            msgs[nm] = rows[i];
            msgs[nm].score = msg_hits[h].score;
            nm++;
            break;
          }

      mem_free(rows);
    }

    else if(res->error[0] != '\0')
      clam(CLAM_WARN, "memory", "hydrate scan rows: %s", res->error);

    db_result_free(res);
  }

  cb(NULL, 0, msgs, nm, user);

  if(msgs != NULL) mem_free(msgs);
}

// Run the cosine scan + delivery with a pre-computed query vector.
static void
memory_retrieve_ns_with_vec(int ns_id, const char *model, uint32_t dim,
    const float *qvec, uint32_t top_k,
    memory_retrieve_cb_t cb, void *user)
{
  char         join[512];
  memory_hit_t msg_buf[64];
  size_t       n_msgs;

  if(top_k == 0 || top_k > 64)
    top_k = 8;

  n_msgs = 0;

  snprintf(join, sizeof(join),
      "FROM conversation_embeddings e JOIN conversation_log x"
      " ON e.msg_id = x.id WHERE x.ns_id = %d", ns_id);

  memory_scan_embeddings(join, "msg_id", model, dim, qvec,
      msg_buf, top_k, &n_msgs);

  memory_deliver_hits(msg_buf, n_msgs, cb, user);
}

// Cosine of the hit that pulled `id` in, or 0.0 when `id` is not one of
// them. Linear because `n` is the recall top-K (bounded at 64) and the
// caller is already round-tripping the database for the same rows.
static float
memory_hit_score(const memory_hit_t *hits, size_t n, int64_t id)
{
  for(size_t i = 0; i < n; i++)
  {
    if(hits[i].id == id)
      return(hits[i].score);
  }

  return(0.0f);
}

// Hydrate conversation_log rows by id. Returns rows matching any id in
// `hits`, bounded by `cap`. ns_id gates the lookup to the correct
// namespace (cheap guard against stale ids from a different install).
//
// The rows come back ts-ordered, not hit-ordered, so each one's cosine
// is carried across by id. Without it mem_msg_t.score stays 0 and a
// recall row is indistinguishable from a name-mention row downstream —
// which is what it was until EMBED-TRUTH-1, despite the field
// documenting the opposite.
static size_t
memory_msgs_from_ids(int ns_id, const memory_hit_t *hits, size_t n_hits,
    mem_msg_t *out, size_t cap)
{
  db_result_t *res;
  size_t n;
  char in_list[32 * 64];
  char sql[sizeof(in_list) + 512];   // see memory_deliver_hits

  if(n_hits == 0 || out == NULL || cap == 0)
    return(0);

  memory_build_in_list(in_list, sizeof(in_list), hits, n_hits);

  snprintf(sql, sizeof(sql),
      MEMORY_MSG_SELECT
      " WHERE x.ns_id = %d AND x.id IN %s"
      " ORDER BY x.ts DESC LIMIT %zu",
      ns_id, in_list, cap);

  res = db_result_alloc();
  n = 0;

  if(db_query(sql, res) == SUCCESS && res->ok)
  {
    for(uint32_t i = 0; i < res->rows && n < cap; i++)
    {
      mem_msg_t *m = &out[n++];

      memory_parse_msg_row(res, i, m);
      m->score = memory_hit_score(hits, n_hits, m->id);
    }
  }

  else if(res->error[0] != '\0')
    clam(CLAM_WARN, "memory", "msgs_from_ids: %s", res->error);

  db_result_free(res);
  return(n);
}

static const char *
memory_text_skip_ws(const char *p)
{
  while(*p != '\0' && isspace((unsigned char)*p))
    p++;

  return(p);
}

// Are two logged lines the same utterance? ASCII case-folded, runs of
// whitespace collapsed to one separator, both ends trimmed.
//
// Compared on the fly rather than through normalized copies: this runs
// on the reply path over `MEM_MSG_TEXT_SZ` strings, and a scratch buffer
// per comparison would be the only allocation in the whole dedup. It is
// deliberately no cleverer than that — near-duplicate scoring is
// reply.c's trigram machinery and does not belong here (a retrieved row
// that merely *resembles* another still carries its own evidence).
static bool
memory_text_norm_eq(const char *x, const char *y)
{
  if(x == NULL || y == NULL)
    return(x == y);

  x = memory_text_skip_ws(x);
  y = memory_text_skip_ws(y);

  while(*x != '\0' && *y != '\0')
  {
    bool wx = isspace((unsigned char)*x) != 0;
    bool wy = isspace((unsigned char)*y) != 0;

    if(wx != wy)
      return(false);

    if(wx)
    {
      x = memory_text_skip_ws(x);
      y = memory_text_skip_ws(y);
      continue;
    }

    if(tolower((unsigned char)*x) != tolower((unsigned char)*y))
      return(false);

    x++;
    y++;
  }

  // Whatever is left can only be trailing whitespace, which normalizes
  // away on both sides.
  return(*memory_text_skip_ws(x) == '\0'
      && *memory_text_skip_ws(y) == '\0');
}

// Collapse recall rows that say the same thing, then keep the `keep`
// best of what survives. Returns the new row count; `m` is rewritten in
// place and the caller's row order (newest first) is preserved, so the
// trim is invisible to everything downstream except the block getting
// fuller.
//
// `n` must not exceed MEMORY_RECALL_SCRATCH — the ranking pass indexes
// fixed scratch, which is what keeps this allocation-free.
static size_t
memory_recall_dedup(mem_msg_t *m, size_t n, size_t keep)
{
  size_t idx[MEMORY_RECALL_SCRATCH];
  bool   sel[MEMORY_RECALL_SCRATCH];
  size_t uniq;
  size_t out;

  if(m == NULL || n == 0 || keep == 0)
    return(0);

  if(n > MEMORY_RECALL_SCRATCH)
    n = MEMORY_RECALL_SCRATCH;

  // Pass 1 — one row per utterance, the highest-cosine copy of it. The
  // copies are byte-identical to the model, so which id survives matters
  // only to the trace; the cosine is what has to be the strongest,
  // because the trim below ranks on it.
  uniq = 0;
  for(size_t i = 0; i < n; i++)
  {
    size_t j;

    for(j = 0; j < uniq; j++)
    {
      if(memory_text_norm_eq(m[j].text, m[i].text))
        break;
    }

    if(j < uniq)
    {
      if(m[i].score > m[j].score)
        m[j] = m[i];

      continue;
    }

    m[uniq++] = m[i];
  }

  if(uniq <= keep)
    return(uniq);

  // Pass 2 — rank the survivors by cosine, mark the best `keep`, and
  // compact in place. Insertion rank over an index array: `uniq` is the
  // recall over-fetch, bounded by the scratch above.
  for(size_t i = 0; i < uniq; i++)
  {
    size_t p = i;

    while(p > 0 && m[idx[p - 1]].score < m[i].score)
    {
      idx[p] = idx[p - 1];
      p--;
    }

    idx[p] = i;
  }

  memset(sel, 0, sizeof(sel));
  for(size_t i = 0; i < keep; i++)
    sel[idx[i]] = true;

  out = 0;
  for(size_t i = 0; i < uniq; i++)
  {
    if(sel[i])
      m[out++] = m[i];
  }

  return(out);
}

// Dedup-merge two mem_msg_t arrays by id, preserving first-array order.
// Output is a fresh mem_alloc'd buffer; caller frees. With both inputs
// empty, *out is left NULL and *n_out is 0 so callers can fall back.
static void
memory_merge_msgs(const mem_msg_t *a, size_t na,
    const mem_msg_t *b, size_t nb,
    mem_msg_t **out, size_t *n_out)
{
  size_t n;
  mem_msg_t *dst;
  size_t cap;

  *out   = NULL;
  *n_out = 0;

  cap = na + nb;
  if(cap == 0)
    return;

  dst = mem_alloc("memory", "rag_merged_msgs",
      sizeof(*dst) * cap);

  // Same row, or the same utterance logged as a different row: every bot
  // in a room logs its own copy of a line, and a name mention and a
  // recall hit reach here from independent queries.
  n = 0;

  for(size_t j = 0; j < cap; j++)
  {
    const mem_msg_t *m   = j < na ? &a[j] : &b[j - na];
    bool             dup = false;

    for(size_t i = 0; i < n && !dup; i++)
      dup = dst[i].id == m->id || memory_text_norm_eq(dst[i].text, m->text);

    if(!dup)
      dst[n++] = *m;
  }

  *out   = dst;
  *n_out = n;
}

// Cosine-scan conversation_embeddings restricted to a single dossier.
// Writes at most `top_k` hits to `out`; sets `*n_out` to the number
// written. Rows whose cosine is below `min_cos_x100` / 100.0 are
// dropped. When `min_cos_x100` is 0, no floor is applied.
//
// `exclude_esc` is a db_escape'd line of text to keep out of the scan,
// or NULL for none. It exists for CHAT-RECALL-SELF-1: the inbound line
// is written to conversation_log *and* embedded before the reply path
// retrieves, so an unfiltered scan finds it and it matches itself at
// cosine 1.000. That burned one of the `recall_top_k` slots on every
// single reply to tell the model what it was already being asked.
//
// Excluding by text rather than by row id is deliberate, and it is the
// stronger rule: with paste-coalescing on there is no single row id for
// a synthesised query, and a byte-identical *earlier* line carries
// nothing the query does not already say. Re-asking a question must not
// evict its answer — which is exactly what was measured happening.
//
// `drop_echoes` keeps the asker's own prior *questions* out of the scan
// (CHAT-RECALL-ECHO-1). This pool is dossier-scoped, so every
// EXCHANGE_IN row in it is by construction a question this same person
// put to this same bot — and the bot's answer to it is not in the pool
// at all, because memory.embed_own_replies is off and no EXCHANGE_OUT
// row is ever embedded. Retrieval could therefore only ever hand back
// the asking, never the answer: measured at 66.9% of slots on a
// question-shaped query against a 6-16% pool base rate, with every slot
// an echo on 12 of 37 such queries.
//
// The filter belongs here rather than after hydration because an echo
// must not consume an over-fetch slot either — the x3 over-fetch is
// dedup headroom (CHAT-RECALL-DEDUP-1), not a budget to spend twice.
//
// A literal '?' is the whole test on both sides, and that is measured,
// not assumed: all 90 EXCHANGE_IN echo slots carried one, and none was
// an interrogative that lacked it. An opener word list was tried and
// bought nothing (24 vs 25 wins over 29 blind pairwise judgements),
// so the question mark is the rule — a query without one simply does
// not trigger the filter.
static void
memory_recall_scan_convo(int ns_id, int64_t dossier_id,
    const char *model, uint32_t dim, const float *qvec,
    uint32_t top_k, uint32_t min_cos_x100, const char *scope,
    const char *exclude_esc, bool drop_echoes, memory_hit_t *out,
    size_t *n_out)
{
  char  *join;
  size_t join_sz;
  size_t n;
  char   echo_clause[64];

  *n_out = 0;

  echo_clause[0] = '\0';

  if(drop_echoes)
    snprintf(echo_clause, sizeof(echo_clause),
        " AND NOT (x.kind = %d AND x.text LIKE '%%?%%')",
        (int)MEM_MSG_EXCHANGE_IN);

  join_sz = 320 + strlen(scope)
      + (exclude_esc != NULL ? strlen(exclude_esc) : 0);

  join = mem_alloc("memory", "rag_recall_join", join_sz);

  snprintf(join, join_sz,
      "FROM conversation_embeddings e JOIN conversation_log x"
      " ON e.msg_id = x.id"
      " WHERE x.ns_id = %d AND x.dossier_id = %" PRId64 " AND %s%s%s%s%s",
      ns_id, dossier_id, scope,
      exclude_esc != NULL ? " AND x.text <> '" : "",
      exclude_esc != NULL ? exclude_esc      : "",
      exclude_esc != NULL ? "'"              : "",
      echo_clause);

  n = 0;
  memory_scan_embeddings(join, "msg_id", model, dim, qvec,
      out, top_k, &n);

  mem_free(join);

  // memory_scan_embeddings returns hits sorted score-desc, so truncating
  // on the first sub-floor entry drops every remaining (lower) hit too.
  if(min_cos_x100 > 0)
  {
    float floor = (float)min_cos_x100 / 100.0f;
    for(size_t i = 0; i < n; i++)
    {
      if(out[i].score < floor)
      {
        n = i;
        break;
      }
    }
  }

  *n_out = n;
}

typedef struct
{
  // First member, and on the live list from allocation to free — core
  // cannot see an LLM request, so a recall airborne at unload is the
  // plugin's to drain (hold.h). Owner NULL: a recall is submitted on
  // behalf of a bot but the record belongs to the memory subsystem,
  // which outlives any one of them.
  chatbot_hold_t        hold;

  int                   ns_id;
  uint32_t              top_k;
  char                  model[MEM_EMBED_MODEL_SZ];
  memory_retrieve_cb_t  cb;
  void                 *user;
  memory_vecs_t         qvec;
} memory_retrieval_ctx_t;

static void
memory_retrieve_ns_run(task_t *t)
{
  memory_retrieval_ctx_t *c = t->data;

  t->state = TASK_ENDED;

  // ⚠ The disowned arm still DELIVERS, empty. `c->user` is the
  // caller's own record — a chatbot_req_t carrying its own hold, freed
  // only by its own callback. Swallow the delivery and that record
  // never unwinds, its hold never unlinks, and a different drain waits
  // its five seconds out and strands it.
  if(c->qvec.v == NULL || chatbot_hold_disowned(&c->hold))
    c->cb(NULL, 0, NULL, 0, c->user);

  else
    memory_retrieve_ns_with_vec(c->ns_id, c->model, c->qvec.dim,
        c->qvec.v, c->top_k, c->cb, c->user);

  memory_vecs_free(&c->qvec);
  chatbot_hold_unlink(&c->hold);
  mem_free(c);
}

static void
memory_retrieve_ns_embed_done(const llm_embed_response_t *resp)
{
  memory_retrieval_ctx_t *c = resp->user_data;

  memory_vecs_take(&c->qvec, &c->hold, resp, 1, "retrieve embed");
  task_add("chatbot.recall", TASK_THREAD, 100, memory_retrieve_ns_run, c);
}

// Render what actually gets embedded for a recall query. Returns `out`
// when an instruction is configured, or `query` itself when it is
// disabled — so the caller submits the pointer this returns and never
// assumes a copy was made.
static const char *
memory_recall_render_query(const char *query, const char *instruct,
    char *out, size_t out_sz)
{
  if(memory_kv_str_disabled(instruct))
    return(query);

  snprintf(out, out_sz, "Instruct: %s\nQuery: %s", instruct, query);

  return(out);
}

bool
memory_retrieve_ns(int ns_id, const char *query,
    uint32_t top_k, memory_retrieve_cb_t cb, void *user)
{
  memory_retrieval_ctx_t *c;
  const char *inputs[1];
  mem_cfg_t cfg;
  char qbuf[MEM_RECALL_QUERY_SZ];

  if(cb == NULL)
    return(FAIL);

  memory_cfg_snapshot(&cfg);

  // Sync empty path: disabled, no model, or empty query.
  if(!memory_ready || !cfg.enabled || cfg.embed_model[0] == '\0'
     || query == NULL || query[0] == '\0')
  {
    cb(NULL, 0, NULL, 0, user);
    return(SUCCESS);
  }

  // Only after that guard: an empty query must never be submitted as a
  // bare instruction with nothing after it. qbuf need only outlive the
  // submit below, which deep-copies its inputs.
  inputs[0] = memory_recall_render_query(query, cfg.recall_instruct,
      qbuf, sizeof(qbuf));

  c = mem_alloc("memory", "rag_ctx", sizeof(*c));

  c->ns_id = ns_id;
  c->top_k = top_k ? top_k : cfg.rag_top_k;
  c->cb    = cb;
  c->user  = user;
  snprintf(c->model, sizeof(c->model), "%s", cfg.embed_model);

  chatbot_hold_link(&c->hold, NULL, c);

  if(llm_embed_submit(cfg.embed_model, inputs, 1,
      memory_retrieve_ns_embed_done, c) != SUCCESS)
  {
    cb(NULL, 0, NULL, 0, user);
    chatbot_hold_unlink(&c->hold);
    mem_free(c);
    return(FAIL);
  }

  return(SUCCESS);
}

// Copy a mem_dossier_fact_t row into mem_fact_t shape for assemble_prompt.
static void
memory_pf_to_fact(const mem_dossier_fact_t *pf, mem_fact_t *out)
{
  memset(out, 0, sizeof(*out));
  out->id          = pf->id;
  out->kind        = pf->kind;
  out->confidence  = pf->confidence;
  out->observed_at = pf->observed_at;
  out->last_seen   = pf->last_seen;
  snprintf(out->fact_key,   sizeof(out->fact_key),   "%s", pf->fact_key);
  snprintf(out->fact_value, sizeof(out->fact_value), "%s", pf->fact_value);
  snprintf(out->source,     sizeof(out->source),     "%s", pf->source);
  snprintf(out->channel,    sizeof(out->channel),    "%s", pf->channel);
}

// Fetch dossier_facts from *other* dossiers whose fact_key encodes an
// attitude/observation directed at `dossier_id` (convention: fact_key
// is "toward:<N>"). These surface alongside the dossier's own facts
// so the prompt carries "what others have said about N" context.
// Returns rows written.
static size_t
memory_get_toward_facts(int64_t dossier_id,
    mem_dossier_fact_t *out, size_t cap)
{
  db_result_t *res;
  size_t n;
  char sql[1024];
  char *e_key;
  char key_needle[64];

  if(!memory_ready || dossier_id <= 0 || out == NULL || cap == 0)
    return(0);

  snprintf(key_needle, sizeof(key_needle), "toward:%" PRId64, dossier_id);
  e_key = db_escape(key_needle);
  if(e_key == NULL) return(0);

  snprintf(sql, sizeof(sql),
      "SELECT " MEMORY_DOSSIER_FACT_SELECT_COLS
      " FROM dossier_facts WHERE fact_key = '%s'"
      " ORDER BY last_seen DESC LIMIT %zu",
      e_key, cap);
  mem_free(e_key);

  res = db_result_alloc();
  n = 0;
  if(db_query(sql, res) == SUCCESS && res->ok)
  {
    for(uint32_t i = 0; i < res->rows && n < cap; i++)
      memory_parse_dossier_fact_row(res, i, &out[n++]);
  }

  else if(res->error[0] != '\0')
    clam(CLAM_WARN, "memory", "get_toward_facts: %s", res->error);

  db_result_free(res);
  return(n);
}

// Fetch recent conversation_log rows in which `dossier_id` was
// mentioned by name (referenced_dossiers JSONB contains N). Populates
// mem_msg_t shape for the retrieval callback.
//
// EXCHANGE_OUT rows (the bot's own prior replies) are filtered out
// unless cfg.embed_own_replies is set. Without this filter the bot
// re-reads its own previous lines on every turn and copies them
// verbatim — e.g. a llm persona that says "/me sips his coffee"
// once will repeat it indefinitely. See CHATBOT.md "Emotes" section.
static size_t
memory_get_mention_msgs(int ns_id, int64_t dossier_id,
    const memory_scope_t *scope, mem_msg_t *out, size_t cap)
{
  db_result_t *res;
  size_t n;
  char sql[MEMORY_SCOPE_SZ + 1024];
  char kind_filter[64];
  mem_cfg_t cfg;

  if(!memory_ready || dossier_id <= 0 || out == NULL || cap == 0)
    return(0);

  memory_cfg_snapshot(&cfg);

  if(cfg.embed_own_replies)
    kind_filter[0] = '\0';
  else
    snprintf(kind_filter, sizeof(kind_filter),
        " AND x.kind <> %d", (int)MEM_MSG_EXCHANGE_OUT);

  snprintf(sql, sizeof(sql),
      MEMORY_MSG_SELECT
      " WHERE x.ns_id = %d"
      "   AND x.referenced_dossiers @> '[%" PRId64 "]'::jsonb"
      "%s AND %s"
      " ORDER BY x.ts DESC LIMIT %zu",
      ns_id, dossier_id, kind_filter, scope->mention, cap);

  res = db_result_alloc();
  n = 0;

  if(db_query(sql, res) == SUCCESS && res->ok)
    for(uint32_t i = 0; i < res->rows && n < cap; i++)
      memory_parse_msg_row(res, i, &out[n++]);

  else if(res->error[0] != '\0')
    clam(CLAM_WARN, "memory", "get_mention_msgs: %s", res->error);

  db_result_free(res);
  return(n);
}

// Async continuation state for semantic-recall path. Dossier-side
// facts/mention-msgs are pre-fetched synchronously; the embed round
// trip then feeds memory_retrieve_dossier_run which cosine-scans
// conversation_embeddings, merges recall hits into mention_msgs, and
// delivers the combined payload through the caller's cb once.
typedef struct
{
  // First member, and on the live list from allocation to free — the
  // same gap in core's barrier the other three cover (hold.h).
  chatbot_hold_t        hold;

  int                   ns_id;
  int64_t               dossier_id;
  uint32_t              top_k;
  uint32_t              min_cos_x100;
  char                  model[MEM_EMBED_MODEL_SZ];
  memory_scope_t        scope;
  memory_retrieve_cb_t  cb;
  void                 *user;

  // db_escape'd copy of the query, kept only so the cosine scan can keep
  // the inbound line out of its own results (CHAT-RECALL-SELF-1). NULL
  // when db_escape failed, in which case the scan simply runs unfiltered
  // — a wasted slot is a far better failure than a malformed WHERE.
  char                 *query_esc;

  // Was the inbound line a question? Decided from the raw query at
  // submit time, because query_esc is what db_escape made of it.
  // CHAT-RECALL-ECHO-1; see memory_recall_scan_convo().
  bool                  drop_echoes;

  mem_fact_t           *facts;
  size_t                n_facts;
  mem_msg_t            *mention_msgs;
  size_t                n_mention_msgs;

  memory_vecs_t         qvec;
} memory_retrieve_dossier_ctx_t;

static void
memory_retrieve_dossier_ctx_free(memory_retrieve_dossier_ctx_t *c)
{
  if(c == NULL)
    return;

  chatbot_hold_unlink(&c->hold);
  memory_vecs_free(&c->qvec);

  if(c->facts        != NULL) mem_free(c->facts);
  if(c->mention_msgs != NULL) mem_free(c->mention_msgs);
  if(c->query_esc    != NULL) mem_free(c->query_esc);
  mem_free(c);
}

static void
memory_retrieve_dossier_run(task_t *t)
{
  memory_retrieve_dossier_ctx_t *c = t->data;
  mem_msg_t recall_msgs[MEMORY_RECALL_SCRATCH];
  size_t n_recall;
  size_t n_kept;
  mem_msg_t *merged;
  size_t     n_merged;
  memory_hit_t hits[MEMORY_RECALL_SCRATCH];
  size_t n_hits;
  uint32_t fetch_k;

  t->state = TASK_ENDED;

  // No vector, or disowned: deliver the mention-only result, for the
  // reason spelled out at memory_retrieve_ns_run — the caller's record
  // is freed by its own callback and nothing else can free it.
  if(c->qvec.v == NULL || chatbot_hold_disowned(&c->hold))
  {
    c->cb(c->facts, c->n_facts,
          c->mention_msgs, c->n_mention_msgs, c->user);
    memory_retrieve_dossier_ctx_free(c);
    return;
  }

  // Over-fetch, then spend the slots on distinct utterances. The scan
  // cannot do this itself — it ranks ids by cosine and never sees the
  // text, which only arrives with the hydration below.
  fetch_k = c->top_k * MEMORY_RECALL_OVERFETCH;
  if(fetch_k > MEMORY_RECALL_SCRATCH)
    fetch_k = MEMORY_RECALL_SCRATCH;

  n_hits = 0;
  memory_recall_scan_convo(c->ns_id, c->dossier_id, c->model,
      c->qvec.dim, c->qvec.v, fetch_k, c->min_cos_x100,
      c->scope.recall, c->query_esc, c->drop_echoes, hits, &n_hits);

  n_recall = memory_msgs_from_ids(c->ns_id, hits, n_hits,
      recall_msgs, MEMORY_RECALL_SCRATCH);

  n_kept = memory_recall_dedup(recall_msgs, n_recall, c->top_k);

  merged = NULL;
  n_merged = 0;
  memory_merge_msgs(c->mention_msgs, c->n_mention_msgs,
      recall_msgs, n_kept, &merged, &n_merged);

  clam(CLAM_DEBUG, "memory",
      "recall: ns=%d dossier=%" PRId64
      " hits=%zu rows=%zu kept=%zu merged=%zu",
      c->ns_id, c->dossier_id, n_hits, n_recall, n_kept, n_merged);

  c->cb(c->facts, c->n_facts,
        merged != NULL ? merged : c->mention_msgs,
        merged != NULL ? n_merged : c->n_mention_msgs,
        c->user);

  if(merged != NULL) mem_free(merged);
  memory_retrieve_dossier_ctx_free(c);
}

static void
memory_retrieve_dossier_embed_done(const llm_embed_response_t *resp)
{
  memory_retrieve_dossier_ctx_t *c = resp->user_data;

  memory_vecs_take(&c->qvec, &c->hold, resp, 1, "recall embed");
  task_add("chatbot.recall", TASK_THREAD, 100, memory_retrieve_dossier_run, c);
}

// Dossier-keyed retrieval. Fetches a blended context for `dossier_id`:
//   (a) the dossier's own facts
//   (b) facts from other dossiers keyed "toward:<dossier_id>"
//   (c) recent conversation_log rows mentioning this dossier
//   (d) semantic-recall rows from conversation_embeddings matching
//       `query` (when query is non-empty and an embed model is set)
// and delivers them via cb. See MEMSTORE.md for the retrieval contract.
bool
memory_retrieve_dossier(int ns_id, int64_t dossier_id,
    const mem_venue_t *venue, const char *query, uint32_t top_k,
    memory_retrieve_cb_t cb, void *user)
{
  const char *inputs[1] = { query };
  memory_retrieve_dossier_ctx_t *rc;
  bool want_recall;
  uint32_t recall_k;
  size_t n_msgs;
  size_t n_own;
  size_t n_toward;
  size_t n_facts_total;
  mem_fact_t *facts;
  uint32_t own_cap;
  uint32_t toward_cap;
  uint32_t msg_cap;
  mem_dossier_fact_t *own_pf;
  mem_msg_t *msgs;
  memory_scope_t scope;
  uint32_t cap;
  mem_cfg_t cfg;

  if(cb == NULL)
    return(FAIL);

  // The retrieval half of the `rag` trace. `trace=block` in reply.c says
  // what reached the prompt; this says what retrieval was even asked
  // for. Without it "recall found nothing" and "recall never ran" look
  // identical downstream, and they call for opposite responses.
  clam(CLAM_DEBUG, "rag",
      "trace=retrieve ns=%d dossier=%" PRId64 " query_len=%zu",
      ns_id, dossier_id, query != NULL ? strlen(query) : (size_t)0);

  if(!memory_ready || dossier_id <= 0)
  {
    clam(CLAM_DEBUG, "rag",
        "trace=skip reason=%s dossier=%" PRId64,
        memory_ready ? "no_dossier" : "memory_not_ready", dossier_id);

    cb(NULL, 0, NULL, 0, user);
    return(SUCCESS);
  }

  memory_cfg_snapshot(&cfg);

  if(!cfg.enabled)
  {
    cb(NULL, 0, NULL, 0, user);
    return(SUCCESS);
  }

  memory_scope_build(venue, &scope);

  cap = top_k ? top_k : cfg.rag_top_k;
  if(cap == 0 || cap > 64) cap = 8;

  // Budget split. own-facts ~ 1/2, toward-facts ~ 1/4, mention-msgs ~ 1/2.
  own_cap = cap > 1 ? cap / 2 : 1;
  toward_cap = cap / 4;
  msg_cap = cap > 1 ? cap / 2 : 1;

  own_pf = mem_alloc("memory", "rag_pfacts_own",
      sizeof(*own_pf) * (own_cap + toward_cap));
  msgs = NULL;

  n_own = memory_get_dossier_facts(dossier_id, MEM_FACT_KIND_ANY,
      own_pf, own_cap);

  n_toward = memory_get_toward_facts(dossier_id,
      own_pf + n_own, toward_cap);

  n_facts_total = n_own + n_toward;

  facts = NULL;
  if(n_facts_total > 0)
  {
    facts = mem_alloc("memory", "rag_facts",
        sizeof(*facts) * n_facts_total);

    for(size_t i = 0; i < n_facts_total; i++)
      memory_pf_to_fact(&own_pf[i], &facts[i]);
  }

  n_msgs = 0;
  if(msg_cap > 0)
  {
    msgs = mem_alloc("memory", "rag_mention_msgs", sizeof(*msgs) * msg_cap);
    n_msgs = memory_get_mention_msgs(ns_id, dossier_id, &scope, msgs, msg_cap);
  }

  mem_free(own_pf);

  // Semantic-recall path: async embed + cosine scan on
  // conversation_embeddings restricted to this dossier. Skipped (and
  // the legacy (facts, mention_msgs) pair delivered synchronously)
  // when the query is empty, no embed model is configured, or the
  // recall budget is zero.
  recall_k = cfg.recall_top_k;
  if(recall_k > 64) recall_k = 64;

  want_recall = (query != NULL && query[0] != '\0'
      && cfg.embed_model[0] != '\0' && recall_k > 0);

  if(!want_recall)
  {
    clam(CLAM_DEBUG, "rag",
        "trace=skip reason=%s recall_k=%u",
        (query == NULL || query[0] == '\0') ? "empty_query"
            : cfg.embed_model[0] == '\0'    ? "no_embed_model"
            : "recall_k_zero",
        recall_k);

    cb(facts, n_facts_total, msgs, n_msgs, user);
    if(facts != NULL) mem_free(facts);
    if(msgs  != NULL) mem_free(msgs);
    return(SUCCESS);
  }

  rc = mem_alloc("memory",
      "rag_dossier_ctx", sizeof(*rc));

  rc->ns_id          = ns_id;
  rc->dossier_id     = dossier_id;
  rc->top_k          = recall_k;
  rc->min_cos_x100   = cfg.recall_min_cosine_x100;
  rc->scope          = scope;
  rc->cb             = cb;
  rc->user           = user;
  rc->query_esc      = db_escape(query);
  rc->drop_echoes    = strchr(query, '?') != NULL;
  rc->facts          = facts;
  rc->n_facts        = n_facts_total;
  rc->mention_msgs   = msgs;
  rc->n_mention_msgs = n_msgs;
  rc->qvec           = (memory_vecs_t){ 0 };
  snprintf(rc->model, sizeof(rc->model), "%s", cfg.embed_model);

  chatbot_hold_link(&rc->hold, NULL, rc);

  if(llm_embed_submit(cfg.embed_model, inputs, 1,
      memory_retrieve_dossier_embed_done, rc) != SUCCESS)
  {
    clam(CLAM_WARN, "memory",
        "recall embed_submit failed — delivering mention-only");
    cb(facts, n_facts_total, msgs, n_msgs, user);
    memory_retrieve_dossier_ctx_free(rc);
    return(SUCCESS);
  }

  return(SUCCESS);
}

