// botmanager — MIT
// userquote persistence: schema bootstrap + quote CRUD. Every value that
// originates from a user is routed through db_escape before it touches a
// query; the only interpolated identifier is the table name, which is
// validated as a strict SQL identifier by uq_table_name().

#define USERQUOTE_INTERNAL
#include "userquote.h"

#include "alloc.h"
#include "db.h"
#include "kv.h"
#include "validate.h"

#include <inttypes.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

// ------------------------------------------------------------------ //
// Table naming                                                        //
// ------------------------------------------------------------------ //

bool
uq_table_name(char *out, size_t cap)
{
  const char *name = kv_get_str(UQ_KV_TABLE);
  size_t      len;

  if(out == NULL || cap == 0)
    return(FAIL);

  len = strlen(name);

  // Guard against injection: the table name is pasted into DDL/queries
  // verbatim, so it must be a bare identifier (letters, digits, '_').
  // That covers `set kv --clear` too — validate_alnum refuses an empty
  // string, so the clear is reported here instead of being swallowed by
  // a fallback restating the schema's own default.
  if(len >= cap || !validate_alnum(name, cap - 1))
  {
    clam(CLAM_WARN, UQ_CTX,
        "configured table name '%s' is not a safe identifier", name);
    return(FAIL);
  }

  memcpy(out, name, len + 1);
  return(SUCCESS);
}

// ------------------------------------------------------------------ //
// Schema                                                              //
// ------------------------------------------------------------------ //

// CREATE TABLE IF NOT EXISTS is idempotent, but a mutex keeps concurrent
// bot starts from racing the batch and doubling the log noise.
static bool            uq_schema_done = false;
static pthread_mutex_t uq_schema_lock = PTHREAD_MUTEX_INITIALIZER;

static bool
uq_run_ddl(const char *sql)
{
  db_result_t *res = db_result_alloc();
  bool         ok  = SUCCESS;

  if(db_query(sql, res) != SUCCESS || !res->ok)
  {
    clam(CLAM_WARN, UQ_CTX, "ddl failed: %s",
        res->error[0] != '\0' ? res->error : "(no driver error)");
    ok = FAIL;
  }

  db_result_free(res);
  return(ok);
}

bool
uq_schema_ensure(void)
{
  char table[UQ_TABLE_SZ];
  char sql[1024];
  bool ok = SUCCESS;

  pthread_mutex_lock(&uq_schema_lock);

  if(uq_schema_done)
  {
    pthread_mutex_unlock(&uq_schema_lock);
    return(SUCCESS);
  }

  if(uq_table_name(table, sizeof(table)) != SUCCESS)
  {
    pthread_mutex_unlock(&uq_schema_lock);
    return(FAIL);
  }

  // Quotes are namespace-scoped: recall filters on ns_id, never on channel.
  // method/channel are kept for the verbose card and provenance only.
  snprintf(sql, sizeof(sql),
      "CREATE TABLE IF NOT EXISTS %s ("
      " id         BIGSERIAL    PRIMARY KEY,"
      " ns_id      INTEGER      NOT NULL,"
      " method     VARCHAR(64)  NOT NULL DEFAULT '',"
      " channel    VARCHAR(128) NOT NULL DEFAULT '',"
      " sayer      VARCHAR(64)  NOT NULL DEFAULT '',"
      " quoter     VARCHAR(64)  NOT NULL DEFAULT '',"
      " quote      TEXT         NOT NULL,"
      " created_at TIMESTAMPTZ  NOT NULL DEFAULT NOW(),"
      " lastview   TIMESTAMPTZ  NOT NULL DEFAULT NOW()"
      ")", table);

  if(uq_run_ddl(sql) != SUCCESS)
    ok = FAIL;

  if(ok == SUCCESS)
  {
    snprintf(sql, sizeof(sql),
        "CREATE INDEX IF NOT EXISTS idx_%s_ns_sayer ON %s(ns_id, sayer)",
        table, table);
    if(uq_run_ddl(sql) != SUCCESS)
      ok = FAIL;
  }

  if(ok == SUCCESS)
  {
    snprintf(sql, sizeof(sql),
        "CREATE INDEX IF NOT EXISTS idx_%s_ns_lastview"
        " ON %s(ns_id, lastview)", table, table);
    if(uq_run_ddl(sql) != SUCCESS)
      ok = FAIL;
  }

  if(ok == SUCCESS)
  {
    uq_schema_done = true;
    clam(CLAM_INFO, UQ_CTX, "quote schema ready (table '%s')", table);
  }

  pthread_mutex_unlock(&uq_schema_lock);
  return(ok);
}

// ------------------------------------------------------------------ //
// Insert                                                              //
// ------------------------------------------------------------------ //

int64_t
uq_db_add(uint32_t ns_id, const char *method, const char *channel,
    const char *sayer, const char *quoter, const char *quote)
{
  db_result_t *res      = NULL;
  char        *e_method = NULL;
  char        *e_chan   = NULL;
  char        *e_sayer  = NULL;
  char        *e_quoter = NULL;
  char        *e_quote  = NULL;
  char         table[UQ_TABLE_SZ];
  char        *sql      = NULL;
  int64_t      id       = -1;

  if(quote == NULL || quote[0] == '\0')
    return(-1);

  if(uq_table_name(table, sizeof(table)) != SUCCESS)
    return(-1);

  e_method = db_escape(method  != NULL ? method  : "");
  e_chan   = db_escape(channel != NULL ? channel : "");
  e_sayer  = db_escape(sayer   != NULL ? sayer   : "");
  e_quoter = db_escape(quoter  != NULL ? quoter  : "");
  e_quote  = db_escape(quote);

  if(e_method == NULL || e_chan == NULL || e_sayer == NULL ||
     e_quoter == NULL || e_quote == NULL)
    goto out;

  // Query length is dominated by the escaped quote body, so size the
  // scratch buffer from the actual inputs rather than a fixed stack slab.
  {
    size_t need = 256 + strlen(table) + strlen(e_method) + strlen(e_chan)
        + strlen(e_sayer) + strlen(e_quoter) + strlen(e_quote);

    sql = mem_alloc(UQ_CTX, "add_sql", need);

    snprintf(sql, need,
        "INSERT INTO %s (ns_id, method, channel, sayer, quoter, quote)"
        " VALUES (%" PRIu32 ", '%s', '%s', '%s', '%s', '%s')"
        " RETURNING id",
        table, ns_id, e_method, e_chan, e_sayer, e_quoter, e_quote);
  }

  res = db_result_alloc();

  if(db_query(sql, res) == SUCCESS && res->ok &&
     res->rows == 1)
  {
    const char *s = db_result_get(res, 0, 0);

    if(s != NULL)
      id = (int64_t)strtoll(s, NULL, 10);
  }

  else
    clam(CLAM_WARN, UQ_CTX, "quote insert failed: %s",
        (res->error[0] != '\0')
            ? res->error : "(no driver error)");

out:
  db_result_free(res);
  if(e_method != NULL) mem_free(e_method);
  if(e_chan   != NULL) mem_free(e_chan);
  if(e_sayer  != NULL) mem_free(e_sayer);
  if(e_quoter != NULL) mem_free(e_quoter);
  if(e_quote  != NULL) mem_free(e_quote);
  if(sql      != NULL) mem_free(sql);

  return(id);
}

// ------------------------------------------------------------------ //
// Recall                                                              //
// ------------------------------------------------------------------ //

static void
uq_copy_col(char *dst, size_t cap, const db_result_t *res, uint32_t col)
{
  const char *s = db_result_get(res, 0, col);

  if(s == NULL)
    s = "";

  snprintf(dst, cap, "%s", s);
}

bool
uq_db_get(uint32_t ns_id, int64_t id, const char *sayer, uq_quote_t *out)
{
  db_result_t *res     = NULL;
  char        *e_sayer = NULL;
  char         table[UQ_TABLE_SZ];
  char         sql[768];
  bool         hit = false;

  if(out == NULL)
    return(false);

  memset(out, 0, sizeof(*out));

  if(uq_table_name(table, sizeof(table)) != SUCCESS)
    return(false);

  if(id > 0)
    snprintf(sql, sizeof(sql),
        "SELECT id, sayer, quoter, quote,"
        " to_char(created_at, 'YYYY-MM-DD HH24:MI'),"
        " to_char(lastview,   'YYYY-MM-DD HH24:MI')"
        " FROM %s WHERE ns_id = %" PRIu32 " AND id = %" PRId64,
        table, ns_id, id);

  else if(sayer != NULL && sayer[0] != '\0')
  {
    e_sayer = db_escape(sayer);

    if(e_sayer == NULL)
      return(false);

    // Case-insensitive search key, least-recently-viewed first — the
    // classic quotebot rotation so repeated recalls cycle the book.
    // Equality, not ILIKE: '_' is a legal nick byte and as a pattern it
    // matches any character, so one nick recalls another's quotes.
    snprintf(sql, sizeof(sql),
        "SELECT id, sayer, quoter, quote,"
        " to_char(created_at, 'YYYY-MM-DD HH24:MI'),"
        " to_char(lastview,   'YYYY-MM-DD HH24:MI')"
        " FROM %s WHERE ns_id = %" PRIu32 " AND LOWER(sayer) = LOWER('%s')"
        " ORDER BY lastview ASC LIMIT 1",
        table, ns_id, e_sayer);
  }

  else
    snprintf(sql, sizeof(sql),
        "SELECT id, sayer, quoter, quote,"
        " to_char(created_at, 'YYYY-MM-DD HH24:MI'),"
        " to_char(lastview,   'YYYY-MM-DD HH24:MI')"
        " FROM %s WHERE ns_id = %" PRIu32
        " ORDER BY lastview ASC LIMIT 1",
        table, ns_id);

  res = db_result_alloc();

  if(db_query(sql, res) == SUCCESS && res->ok &&
     res->rows == 1)
  {
    const char *s_id = db_result_get(res, 0, 0);

    out->id = (s_id != NULL) ? (int64_t)strtoll(s_id, NULL, 10) : 0;
    uq_copy_col(out->sayer,    sizeof(out->sayer),    res, 1);
    uq_copy_col(out->quoter,   sizeof(out->quoter),   res, 2);
    uq_copy_col(out->quote,    sizeof(out->quote),    res, 3);
    uq_copy_col(out->created,  sizeof(out->created),  res, 4);
    uq_copy_col(out->lastview, sizeof(out->lastview), res, 5);
    hit = true;
  }

  db_result_free(res);
  res = NULL;

  if(e_sayer != NULL)
    mem_free(e_sayer);

  // Bump lastview so the rotation advances. Best-effort; a failure here
  // does not invalidate the quote we already read.
  if(hit && out->id > 0)
  {
    snprintf(sql, sizeof(sql),
        "UPDATE %s SET lastview = NOW()"
        " WHERE ns_id = %" PRIu32 " AND id = %" PRId64,
        table, ns_id, out->id);

    res = db_result_alloc();

    (void)db_query(sql, res);
    db_result_free(res);
  }

  return(hit);
}

// ------------------------------------------------------------------ //
// Delete                                                              //
// ------------------------------------------------------------------ //

int
uq_db_del(uint32_t ns_id, int64_t id)
{
  db_result_t *res = NULL;
  char         table[UQ_TABLE_SZ];
  char         sql[256];
  int          affected = -1;

  if(id <= 0)
    return(-1);

  if(uq_table_name(table, sizeof(table)) != SUCCESS)
    return(-1);

  snprintf(sql, sizeof(sql),
      "DELETE FROM %s WHERE ns_id = %" PRIu32 " AND id = %" PRId64,
      table, ns_id, id);

  res = db_result_alloc();

  if(db_query(sql, res) == SUCCESS && res->ok)
    affected = (int)res->rows_affected;

  else
    clam(CLAM_WARN, UQ_CTX, "quote delete failed: %s",
        (res->error[0] != '\0')
            ? res->error : "(no driver error)");

  db_result_free(res);
  return(affected);
}

// ------------------------------------------------------------------ //
// Merge                                                               //
// ------------------------------------------------------------------ //

int64_t
uq_db_merge(uint32_t ns_id, const char *from, const char *to)
{
  db_result_t *res;
  char         table[UQ_TABLE_SZ];
  char         sql[256 + 4 * UQ_SAYER_SZ];
  char        *e_from;
  char        *e_to;
  int64_t      affected = -1;
  int          n;

  if(uq_table_name(table, sizeof(table)) != SUCCESS)
    return(-1);

  e_from = db_escape(from);
  e_to   = db_escape(to);

  if(e_from == NULL || e_to == NULL)
  {
    if(e_from != NULL) mem_free(e_from);
    if(e_to != NULL)   mem_free(e_to);
    return(-1);
  }

  n = snprintf(sql, sizeof(sql),
      "UPDATE %s SET sayer = '%s'"
      " WHERE ns_id = %" PRIu32 " AND LOWER(sayer) = LOWER('%s')",
      table, e_to, ns_id, e_from);

  mem_free(e_from);
  mem_free(e_to);

  // Cut short it would be a different statement; never send that one.
  if(n < 0 || (size_t)n >= sizeof(sql))
  {
    clam(CLAM_WARN, UQ_CTX, "merge statement outgrew its %zu-byte buffer",
        sizeof(sql));
    return(-1);
  }

  res = db_result_alloc();

  if(db_query(sql, res) == SUCCESS && res->ok)
    affected = (int64_t)res->rows_affected;

  else
    clam(CLAM_WARN, UQ_CTX, "quote merge failed: %s",
        (res->error[0] != '\0') ? res->error : "(no driver error)");

  db_result_free(res);
  return(affected);
}

// ------------------------------------------------------------------ //
// Telemetry                                                          //
// ------------------------------------------------------------------ //

// One row per sayer: the spelling to show, the folded name they are
// matched on, their count, the rank that count earns, and the size of
// the field. The index and a single sayer's standing both read through
// this, so the two cannot disagree about who is third. Formats a table
// name and an ns_id.
#define UQ_SQL_SAYERS \
    "SELECT min(sayer) AS name, LOWER(sayer) AS k, count(*) AS c," \
    " rank() OVER (ORDER BY count(*) DESC) AS r," \
    " count(*) OVER () AS n" \
    " FROM %s WHERE ns_id = %" PRIu32 " AND sayer <> ''" \
    " GROUP BY LOWER(sayer)"

static db_result_t *uq_selectf(const char *fmt, ...)
    __attribute__((format(printf, 1, 2)));

// Format one statement and run it. The caller frees the result, which
// may hold no rows at all. NULL means the statement did not run — and a
// statement that outgrew the buffer is one of those: cut short it is a
// different statement, and that one must never reach the server.
static db_result_t *
uq_selectf(const char *fmt, ...)
{
  db_result_t *res;
  char         sql[1536];
  va_list      ap;
  int          n;

  va_start(ap, fmt);
  n = vsnprintf(sql, sizeof(sql), fmt, ap);
  va_end(ap);

  if(n < 0 || (size_t)n >= sizeof(sql))
  {
    clam(CLAM_WARN, UQ_CTX, "stats query outgrew its %zu-byte buffer",
        sizeof(sql));
    return(NULL);
  }

  res = db_result_alloc();

  if(db_query(sql, res) != SUCCESS || !res->ok)
  {
    clam(CLAM_WARN, UQ_CTX, "stats query failed: %s",
        res->error[0] != '\0' ? res->error : "(no driver error)");
    db_result_free(res);
    return(NULL);
  }

  return(res);
}

// The rows a telemetry read covers, as the text that follows WHERE: all
// of `ns_id`'s book, or the quotes saved under one name. The name is
// escaped here and compared the way recall compares it — equality on the
// folded form, never a pattern.
static bool
uq_scope(char *out, size_t cap, uint32_t ns_id, const char *sayer)
{
  char *e_sayer;
  int   n;

  if(sayer == NULL)
  {
    snprintf(out, cap, "ns_id = %" PRIu32, ns_id);
    return(SUCCESS);
  }

  e_sayer = db_escape(sayer);

  if(e_sayer == NULL)
    return(FAIL);

  n = snprintf(out, cap,
      "ns_id = %" PRIu32 " AND LOWER(sayer) = LOWER('%s')", ns_id, e_sayer);
  mem_free(e_sayer);

  return((n >= 0 && (size_t)n < cap) ? SUCCESS : FAIL);
}

bool
uq_db_stats(uint32_t ns_id, const char *sayer, uq_stats_t *out)
{
  // A book is led by the people quoted in it; one sayer's share of it is
  // led by the people who did the quoting.
  const char  *lead = (sayer != NULL) ? "quoter" : "sayer";
  db_result_t *res;
  char         table[UQ_TABLE_SZ];
  char         scope[UQ_SCOPE_SZ];

  if(out == NULL)
    return(FAIL);

  memset(out, 0, sizeof(*out));

  if(uq_table_name(table, sizeof(table)) != SUCCESS)
    return(FAIL);

  if(uq_scope(scope, sizeof(scope), ns_id, sayer) != SUCCESS)
    return(FAIL);

  // The aggregate. Every column is COALESCEd because a scope that holds
  // nothing makes min/max/avg NULL, and holding nothing is a legitimate
  // answer here rather than a failure.
  res = uq_selectf(
      "SELECT count(*),"
      " count(DISTINCT LOWER(sayer)) FILTER (WHERE sayer <> ''),"
      " count(DISTINCT LOWER(quoter)) FILTER (WHERE quoter <> ''),"
      " count(DISTINCT channel) FILTER (WHERE channel <> ''),"
      " COALESCE(to_char(min(created_at), 'YYYY-MM-DD'), ''),"
      " COALESCE(to_char(max(created_at), 'YYYY-MM-DD'), ''),"
      " COALESCE((EXTRACT(EPOCH FROM (max(created_at) - min(created_at)))"
      "   / 86400)::bigint, 0),"
      " COALESCE(round(avg(length(quote)))::bigint, 0),"
      " COALESCE(max(length(quote))::bigint, 0),"
      " count(*) FILTER (WHERE created_at >= NOW() - INTERVAL '30 days'),"
      " count(*) FILTER (WHERE lastview <= created_at)"
      " FROM %s WHERE %s",
      table, scope);

  if(res == NULL)
    return(FAIL);

  out->total     = db_result_get_i64(res, 0, 0, 0);
  out->sayers    = db_result_get_i64(res, 0, 1, 0);
  out->quoters   = db_result_get_i64(res, 0, 2, 0);
  out->channels  = db_result_get_i64(res, 0, 3, 0);
  db_result_copy(out->oldest, sizeof(out->oldest), res, 0, 4);
  db_result_copy(out->newest, sizeof(out->newest), res, 0, 5);
  out->span_days = db_result_get_i64(res, 0, 6, 0);
  out->avg_len   = db_result_get_i64(res, 0, 7, 0);
  out->max_len   = db_result_get_i64(res, 0, 8, 0);
  out->recent    = db_result_get_i64(res, 0, 9, 0);
  out->unseen    = db_result_get_i64(res, 0, 10, 0);

  db_result_free(res);

  if(out->total == 0)
    return(SUCCESS);

  // Leaderboard. Grouping on the folded name gathers the case variants
  // of one nick into one line; min() picks a stable spelling to show.
  res = uq_selectf(
      "SELECT min(%s), count(*) FROM %s WHERE %s AND %s <> ''"
      " GROUP BY LOWER(%s) ORDER BY 2 DESC, 1 ASC LIMIT %d",
      lead, table, scope, lead, lead, UQ_LEADERS);

  if(res != NULL)
  {
    uint32_t i;

    for(i = 0; i < res->rows && i < UQ_LEADERS; i++)
    {
      db_result_copy(out->top[i].name, sizeof(out->top[i].name), res, i, 0);
      out->top[i].count = db_result_get_i64(res, i, 1, 0);
    }

    out->n_top = i;
    db_result_free(res);
  }

  res = uq_selectf(
      "SELECT to_char(created_at, 'YYYY'), count(*) FROM %s WHERE %s"
      " GROUP BY 1 ORDER BY 2 DESC, 1 DESC LIMIT 1",
      table, scope);

  if(res != NULL)
  {
    db_result_copy(out->busiest, sizeof(out->busiest), res, 0, 0);
    out->busiest_n = db_result_get_i64(res, 0, 1, 0);
    db_result_free(res);
  }

  return(SUCCESS);
}

// ------------------------------------------------------------------ //
// Sayers                                                              //
// ------------------------------------------------------------------ //

// One row of UQ_SQL_SAYERS. A row that is not there reads as a zeroed
// entry, which is how "nobody by that name" is spelled.
static void
uq_sayer_read(uq_sayer_t *out, const db_result_t *res, uint32_t row)
{
  db_result_copy(out->name, sizeof(out->name), res, row, 0);
  out->count = db_result_get_i64(res, row, 1, 0);
  out->rank  = db_result_get_i64(res, row, 2, 0);
}

bool
uq_db_sayers(uint32_t ns_id, uq_sayer_t **out, uint32_t *n)
{
  db_result_t *res;
  char         table[UQ_TABLE_SZ];
  uint32_t     i;

  *out = NULL;
  *n   = 0;

  if(uq_table_name(table, sizeof(table)) != SUCCESS)
    return(FAIL);

  res = uq_selectf(
      "SELECT name, c, r FROM (" UQ_SQL_SAYERS ") AS s ORDER BY k",
      table, ns_id);

  if(res == NULL)
    return(FAIL);

  if(res->rows > 0)
  {
    *out = mem_alloc(UQ_CTX, "sayers", res->rows * sizeof(**out));
    *n   = res->rows;

    for(i = 0; i < res->rows; i++)
      uq_sayer_read(&(*out)[i], res, i);
  }

  db_result_free(res);
  return(SUCCESS);
}

bool
uq_db_standing(uint32_t ns_id, const char *sayer, uq_standing_t *out)
{
  db_result_t *res;
  char        *e_sayer;
  char         table[UQ_TABLE_SZ];

  memset(out, 0, sizeof(*out));

  if(uq_table_name(table, sizeof(table)) != SUCCESS)
    return(FAIL);

  e_sayer = db_escape(sayer);

  if(e_sayer == NULL)
    return(FAIL);

  // The share a sayer holds is of every quote in the book, so the
  // denominator is counted here rather than summed from the index, which
  // leaves out any quote saved under no name.
  res = uq_selectf(
      "SELECT name, c, r, n,"
      " (SELECT count(*) FROM %s WHERE ns_id = %" PRIu32 ")"
      " FROM (" UQ_SQL_SAYERS ") AS s WHERE k = LOWER('%s')",
      table, ns_id, table, ns_id, e_sayer);

  mem_free(e_sayer);

  if(res == NULL)
    return(FAIL);

  uq_sayer_read(&out->who, res, 0);
  out->sayers = db_result_get_i64(res, 0, 3, 0);
  out->book   = db_result_get_i64(res, 0, 4, 0);

  db_result_free(res);
  return(SUCCESS);
}
