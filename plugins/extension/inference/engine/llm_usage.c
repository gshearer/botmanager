// botmanager — MIT
// What every request used and cost, added up per day in llm_usage.

#define LLM_USAGE_INTERNAL
#include "llm_priv.h"
#include "llm_usage_priv.h"

#include "db.h"

#include <inttypes.h>
#include <string.h>

// Counted and not yet written. Never destroyed: a late delivery may still
// take the lock after stop.
static pthread_mutex_t  llm_usage_mutex = PTHREAD_MUTEX_INITIALIZER;
static llm_usage_row_t *llm_usage_rows  = NULL;
static task_handle_t    llm_usage_task  = TASK_HANDLE_NONE;

static int
llm_usage_row_cmp(const llm_usage_row_t *a, const llm_usage_row_t *b)
{
  int c;

  if((c = strcmp(a->day, b->day)) != 0
      || (c = strcmp(a->service, b->service)) != 0
      || (c = strcmp(a->model, b->model)) != 0
      || (c = strcmp(a->kind, b->kind)) != 0)
    return(c);

  return(strcmp(a->purpose, b->purpose));
}

// Add `row` to what is waiting, taking ownership of it.
static void
llm_usage_merge(llm_usage_row_t *row)
{
  llm_usage_row_t **at;
  llm_usage_row_t  *have;
  int               c = 1;

  pthread_mutex_lock(&llm_usage_mutex);

  for(at = &llm_usage_rows; *at != NULL; at = &(*at)->next)
    if((c = llm_usage_row_cmp(row, *at)) <= 0)
      break;

  have = *at;

  if(have == NULL || c != 0)
  {
    row->next = have;
    *at       = row;
    pthread_mutex_unlock(&llm_usage_mutex);
    return;
  }

  have->sum.requests      += row->sum.requests;
  have->sum.errors        += row->sum.errors;
  have->sum.tokens_in     += row->sum.tokens_in;
  have->sum.tokens_cached += row->sum.tokens_cached;
  have->sum.tokens_out    += row->sum.tokens_out;
  have->sum.ok_ms         += row->sum.ok_ms;
  have->sum.cost_nano     += row->sum.cost_nano;
  have->sum.billed_nano   += row->sum.billed_nano;
  have->sum.unpriced      += row->sum.unpriced;
  pthread_mutex_unlock(&llm_usage_mutex);

  mem_free(row);
}

// Priced now and stored, never worked out when shown: a model's name is
// repointed at its successor, and last month ran at last month's price.
void
llm_usage_record(const llm_request_t *req, bool ok, uint64_t ms)
{
  llm_usage_row_t *row = mem_alloc("llm", "usage", sizeof(*row));
  time_t           now = time(NULL);
  struct tm        tm;
  llm_price_t      price;
  char             key[LLM_KV_KEY_SZ];

  memset(row, 0, sizeof(*row));

  localtime_r(&now, &tm);
  strftime(row->day, sizeof row->day, "%Y-%m-%d", &tm);
  strlcpy(row->service, req->service_name, sizeof row->service);
  strlcpy(row->model,   req->model_name,   sizeof row->model);
  strlcpy(row->kind,    llm_kind_to_str(req->kind), sizeof row->kind);
  strlcpy(row->purpose, req->purpose,      sizeof row->purpose);

  row->sum.requests      = 1;
  row->sum.errors        = ok ? 0 : 1;
  row->sum.ok_ms         = ok ? ms : 0;
  row->sum.tokens_in     = req->usage.in;
  row->sum.tokens_cached = req->usage.cached;
  row->sum.tokens_out    = req->usage.out;

  snprintf(key, sizeof(key), "llm.model.%s.price", req->model_name);

  if(req->usage.billed)
  {
    row->sum.cost_nano   = req->usage.billed_nano;
    row->sum.billed_nano = req->usage.billed_nano;
  }

  else if(llm_price_parse(kv_get_str(key), &price) == SUCCESS)
    row->sum.cost_nano = llm_usage_cost(&req->usage, &price);

  else if(ok)
    row->sum.unpriced = 1;

  llm_usage_merge(row);
}

static bool
llm_usage_write_row(db_txn_t *txn, const llm_usage_row_t *r, db_result_t *res)
{
  static const char sql[] =
      "INSERT INTO llm_usage AS u (day, service, model, kind, purpose,"
      " requests, errors, tokens_in, tokens_cached, tokens_out, ok_ms,"
      " cost_nano, billed_nano, unpriced)"
      " VALUES ($1::date,$2,$3,$4,$5,$6::bigint,$7::bigint,$8::bigint,"
      "$9::bigint,$10::bigint,$11::bigint,$12::bigint,$13::bigint,"
      "$14::bigint)"
      " ON CONFLICT (day, service, model, kind, purpose) DO UPDATE SET"
      " requests      = u.requests      + EXCLUDED.requests,"
      " errors        = u.errors        + EXCLUDED.errors,"
      " tokens_in     = u.tokens_in     + EXCLUDED.tokens_in,"
      " tokens_cached = u.tokens_cached + EXCLUDED.tokens_cached,"
      " tokens_out    = u.tokens_out    + EXCLUDED.tokens_out,"
      " ok_ms         = u.ok_ms         + EXCLUDED.ok_ms,"
      " cost_nano     = u.cost_nano     + EXCLUDED.cost_nano,"
      " billed_nano   = u.billed_nano   + EXCLUDED.billed_nano,"
      " unpriced      = u.unpriced      + EXCLUDED.unpriced";

  const uint64_t v[] = { r->sum.requests, r->sum.errors, r->sum.tokens_in,
      r->sum.tokens_cached, r->sum.tokens_out, r->sum.ok_ms,
      r->sum.cost_nano, r->sum.billed_nano, r->sum.unpriced };
  enum { N = sizeof v / sizeof v[0] };

  const char *params[5 + N] = { r->day, r->service, r->model, r->kind,
      r->purpose };
  char        num[N][24];

  for(size_t i = 0; i < N; i++)
  {
    snprintf(num[i], sizeof num[i], "%" PRIu64, v[i]);
    params[5 + i] = num[i];
  }

  return(db_txn_query_params(txn, sql, params, 5 + N, res));
}

// One transaction, because a statement on its own may be run twice when a
// connection is redialled (include/db.h), and these add.
static bool
llm_usage_write(const llm_usage_row_t *rows, char *err, size_t err_cap)
{
  db_txn_t *txn = db_txn_begin(err, err_cap);
  bool      ok  = SUCCESS;

  if(txn == NULL)
    return(FAIL);

  for(; rows != NULL && ok == SUCCESS; rows = rows->next)
  {
    db_result_t *res = db_result_alloc();

    ok = llm_usage_write_row(txn, rows, res);

    if(ok != SUCCESS)
      strlcpy(err, res->error, err_cap);

    db_result_free(res);
  }

  if(ok != SUCCESS)
  {
    db_txn_rollback(txn);
    return(FAIL);
  }

  return(db_txn_commit(txn));
}

void
llm_usage_flush(void)
{
  llm_usage_row_t *rows;
  char             err[DB_ERROR_SZ] = "";
  bool             ok;

  pthread_mutex_lock(&llm_usage_mutex);
  rows           = llm_usage_rows;
  llm_usage_rows = NULL;
  pthread_mutex_unlock(&llm_usage_mutex);

  if(rows == NULL)
    return;

  ok = llm_usage_write(rows, err, sizeof err);

  if(ok != SUCCESS)
    clam(CLAM_WARN, "llm", "usage not written, kept for the next try: %s",
        err);

  while(rows != NULL)
  {
    llm_usage_row_t *next = rows->next;

    if(ok == SUCCESS)
      mem_free(rows);

    else
      llm_usage_merge(rows);

    rows = next;
  }
}

static void
llm_usage_tick(task_t *t)
{
  llm_usage_flush();
  t->state = TASK_ENDED;
}

void
llm_usage_start(void)
{
  // No foreign key to llm_services: a retired service still spent money.
  db_exec("CREATE TABLE IF NOT EXISTS llm_usage ("
      " day           DATE        NOT NULL,"
      " service       VARCHAR(64) NOT NULL,"
      " model         VARCHAR(64) NOT NULL,"      // the registered name
      " kind          VARCHAR(16) NOT NULL,"
      " purpose       VARCHAR(32) NOT NULL,"
      " requests      BIGINT      NOT NULL,"
      " errors        BIGINT      NOT NULL,"
      " tokens_in     BIGINT      NOT NULL,"
      " tokens_cached BIGINT      NOT NULL,"      // a part of tokens_in
      " tokens_out    BIGINT      NOT NULL,"
      " ok_ms         BIGINT      NOT NULL,"
      " cost_nano     BIGINT      NOT NULL,"      // 1e-9 USD
      " billed_nano   BIGINT      NOT NULL,"      // a part of cost_nano
      " unpriced      BIGINT      NOT NULL,"
      " PRIMARY KEY (day, service, model, kind, purpose)"
      ")", "llm");

  if(llm_usage_task == TASK_HANDLE_NONE)
    llm_usage_task = task_add_periodic("llm_usage", TASK_ANY, 200,
        LLM_USAGE_FLUSH_MS, llm_usage_tick, NULL);
}

void
llm_usage_stop(void)
{
  llm_usage_row_t *rows;
  uint64_t         lost = 0;

  task_cancel(llm_usage_task);
  llm_usage_task = TASK_HANDLE_NONE;
  llm_usage_flush();

  // Still here only when the database refused the last write.
  pthread_mutex_lock(&llm_usage_mutex);
  rows           = llm_usage_rows;
  llm_usage_rows = NULL;
  pthread_mutex_unlock(&llm_usage_mutex);

  while(rows != NULL)
  {
    llm_usage_row_t *next = rows->next;

    lost += rows->sum.requests;
    mem_free(rows);
    rows = next;
  }

  if(lost > 0)
    clam(CLAM_WARN, "llm", "usage of %" PRIu64 " request(s) lost at stop:"
        " the database is down", lost);
}
