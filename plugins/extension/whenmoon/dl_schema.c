// botmanager — MIT
// Whenmoon downloader DDL bootstrap + market-registry resolver (S1).

#define WHENMOON_INTERNAL
#include "whenmoon.h"
#include "dl_schema.h"

#include "db.h"

#include "candle_upsample.sql.h"   // xxd-embedded plpgsql function body

#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ------------------------------------------------------------------ //
// Core metadata DDL (run once per daemon by wm_dl_init)              //
// ------------------------------------------------------------------ //

static const char *const wm_dl_ddl_core[] = {
  // Registry --------------------------------------------------------
  // `enabled` is the product-level on/off knob (downloads + candle
  // history): `/whenmoon market start` flips it true (and inserts the
  // row if missing) while >=1 instance runs; the LAST `market stop`
  // flips it false. WM-MI-2: the per-instance running set now lives in
  // wm_market_state.enabled — wm_market_restore JOINs that so each
  // instance survives a daemon restart, not just the product.
  "CREATE TABLE IF NOT EXISTS wm_market ("
  " id              SERIAL       PRIMARY KEY,"
  " exchange        VARCHAR(32)  NOT NULL,"
  " base_asset      VARCHAR(16)  NOT NULL,"
  " quote_asset     VARCHAR(16)  NOT NULL,"
  " exchange_symbol VARCHAR(32)  NOT NULL,"
  " base_increment  NUMERIC(36,18),"
  " quote_increment NUMERIC(36,18),"
  " status          VARCHAR(16)  NOT NULL DEFAULT 'online',"
  " enabled         BOOLEAN      NOT NULL DEFAULT FALSE,"
  " first_seen      TIMESTAMPTZ  NOT NULL DEFAULT NOW(),"
  " UNIQUE (exchange, exchange_symbol)"
  ")",

  "CREATE INDEX IF NOT EXISTS idx_wm_market_triple"
  " ON wm_market(exchange, base_asset, quote_asset)",

  // Coverage --------------------------------------------------------
  "CREATE TABLE IF NOT EXISTS wm_candle_coverage ("
  " market_id    INT          NOT NULL REFERENCES wm_market(id),"
  " range_start  TIMESTAMPTZ  NOT NULL,"
  " range_end    TIMESTAMPTZ  NOT NULL,"
  " completed_at TIMESTAMPTZ  NOT NULL DEFAULT NOW(),"
  " PRIMARY KEY (market_id, range_start)"
  ")",

  // Job state — global (no bot binding post-WM-G1).
  // last_progress_ms (DL-1) is the wall-clock timestamp of the last
  // forward-progress event for the job (dispatch, page completion).
  // The DL-1 supervisor compares this against now() to detect stalled
  // in-flight jobs; persisted so a future change can read it across
  // restarts, though the orphan reset currently flips RUNNING → QUEUED
  // so it has no live consumer at boot.
  "CREATE TABLE IF NOT EXISTS wm_download_job ("
  " id               BIGSERIAL    PRIMARY KEY,"
  " market_id        INT          NOT NULL REFERENCES wm_market(id),"
  " kind             VARCHAR(16)  NOT NULL,"
  " oldest_ts        TIMESTAMPTZ,"
  " newest_ts        TIMESTAMPTZ,"
  " state            VARCHAR(16)  NOT NULL,"
  " cursor_after     BIGINT,"
  " cursor_end_ts    TIMESTAMPTZ,"
  " pages_fetched    INT          NOT NULL DEFAULT 0,"
  " rows_written     BIGINT       NOT NULL DEFAULT 0,"
  " last_err         TEXT,"
  " last_progress_ms BIGINT       NOT NULL DEFAULT 0,"
  " created          TIMESTAMPTZ  NOT NULL DEFAULT NOW(),"
  " updated          TIMESTAMPTZ  NOT NULL DEFAULT NOW(),"
  " requested_by     VARCHAR(64)"
  ")",

  // DL-1 migration: pre-existing wm_download_job tables won't have the
  // last_progress_ms column. Idempotent ALTER picks it up at boot.
  "ALTER TABLE wm_download_job"
  " ADD COLUMN IF NOT EXISTS last_progress_ms BIGINT NOT NULL DEFAULT 0",

  "CREATE INDEX IF NOT EXISTS idx_wm_job_state"
  " ON wm_download_job(state, created)",

  // Per-market session state (position + paper/real ledgers + fills
  // rings + pending ring + cached params). JSONB carries the composite
  // blobs so future field additions are forward-compatible without
  // ALTER TABLE (per the pre-1.0 wipe-rather-than-migrate policy in
  // feedback_no_migration_planning.md).
  "CREATE TABLE IF NOT EXISTS wm_market_state ("
  " market_id          INT              NOT NULL,"
  // WM-MI-2: per-instance session identity. Multiple instances share one
  // wm_market row (market_id) but each owns an independent session; the
  // (market_id, instance) pair is the true key. `enabled` carries the
  // per-instance running-set membership (restore selects WHERE enabled).
  " instance           VARCHAR(24)      NOT NULL DEFAULT '',"
  " enabled            BOOLEAN          NOT NULL DEFAULT FALSE,"
  " mode               VARCHAR(16)      NOT NULL,"
  " position_side      VARCHAR(8)       NOT NULL,"
  " position_qty       DOUBLE PRECISION NOT NULL,"
  " position_avg       DOUBLE PRECISION NOT NULL,"
  " position_opened_ms BIGINT           NOT NULL,"
  " stats_paper        JSONB            NOT NULL,"
  " stats_real         JSONB            NOT NULL,"
  " fills_paper        JSONB            NOT NULL,"
  " fills_real         JSONB            NOT NULL,"
  " pending            JSONB            NOT NULL,"
  " last_mark_px       DOUBLE PRECISION NOT NULL,"
  " last_mark_ms       BIGINT           NOT NULL,"
  " last_signal        JSONB,"
  " has_last_signal    BOOLEAN          NOT NULL,"
  " fills_n_paper      BIGINT           NOT NULL,"
  " fills_head_paper   INT              NOT NULL,"
  " fills_n_real       BIGINT           NOT NULL,"
  " fills_head_real    INT              NOT NULL,"
  " fee_bps            DOUBLE PRECISION NOT NULL,"
  " slip_bps           DOUBLE PRECISION NOT NULL,"
  " size_frac          DOUBLE PRECISION NOT NULL,"
  " max_notional_sats  DOUBLE PRECISION NOT NULL,"
  " daily_drawdown_bps DOUBLE PRECISION NOT NULL,"
  " pending_cap        INT              NOT NULL,"
  " pending_n          INT              NOT NULL,"
  " updated_at         TIMESTAMPTZ      NOT NULL DEFAULT NOW(),"
  " PRIMARY KEY (market_id, instance)"
  ")",
};

// ------------------------------------------------------------------ //
// Per-pair DDL templates                                             //
// ------------------------------------------------------------------ //

static const char wm_candle_table_ddl_fmt[] =
  "CREATE TABLE IF NOT EXISTS %s ("
  " ts     TIMESTAMPTZ       PRIMARY KEY,"
  " low    DOUBLE PRECISION  NOT NULL,"
  " high   DOUBLE PRECISION  NOT NULL,"
  " open   DOUBLE PRECISION  NOT NULL,"
  " close  DOUBLE PRECISION  NOT NULL,"
  " volume DOUBLE PRECISION  NOT NULL"
  ")";

// ------------------------------------------------------------------ //
// One-shot DDL guard                                                 //
// ------------------------------------------------------------------ //

// Per-daemon: the core DDL pass runs at most once across every bot
// start. CREATE TABLE IF NOT EXISTS is idempotent at the Postgres level,
// so the mutex is belt-and-braces — it avoids the N-bots-starting case
// where every bot races a DDL batch at boot. Races would succeed but
// double the log noise.
static bool             wm_dl_schema_ensured = false;
static pthread_mutex_t  wm_dl_schema_lock    = PTHREAD_MUTEX_INITIALIZER;

// ------------------------------------------------------------------ //
// Internal helpers                                                   //
// ------------------------------------------------------------------ //

static bool
wm_dl_run_ddl(const char *sql)
{
  db_result_t *res;
  bool         ok = SUCCESS;

  res = db_result_alloc();

  if(db_query(sql, res) != SUCCESS || !res->ok)
  {
    clam(CLAM_WARN, WM_DL_CTX, "ddl failed: %s",
        res->error[0] != '\0' ? res->error : "(no driver error)");
    ok = FAIL;
  }

  db_result_free(res);
  return(ok);
}

// ------------------------------------------------------------------ //
// Candle upsample function installer (WM-S6)                         //
// ------------------------------------------------------------------ //

// The xxd-embedded byte array is not NUL-terminated. Copy it onto a
// heap scratch buffer, terminate, and hand the C string to db_query.
// CREATE OR REPLACE FUNCTION is idempotent; running on every daemon
// boot is cheap and survives old signatures being swapped in-place.
static bool
wm_dl_install_candle_upsample_fn(void)
{
  db_result_t *res = NULL;
  char        *sql = NULL;
  bool         ok  = FAIL;

  sql = mem_alloc(WM_DL_CTX, "upsample_ddl",
      (size_t)wm_dl_candle_upsample_ddl_len + 1);

  memcpy(sql, wm_dl_candle_upsample_ddl,
      (size_t)wm_dl_candle_upsample_ddl_len);
  sql[wm_dl_candle_upsample_ddl_len] = '\0';

  res = db_result_alloc();

  if(db_query(sql, res) == SUCCESS && res->ok)
    ok = SUCCESS;

  else
    clam(CLAM_WARN, WM_DL_CTX,
        "candle_upsample function install failed: %s",
        res->error[0] != '\0' ? res->error : "(no driver error)");

  db_result_free(res);
  mem_free(sql);

  return(ok);
}

// ------------------------------------------------------------------ //
// Orphan reset — flip any wm_download_job rows left in 'running' back //
// to 'queued' so the restored scheduler picks them up. Runs from      //
// wm_dl_init after the DDL pass. Now plugin-global (post WM-G1).      //
// ------------------------------------------------------------------ //

static bool
wm_dl_reset_orphan_jobs(void)
{
  db_result_t *res = NULL;
  bool         ok = FAIL;

  res = db_result_alloc();

  if(db_query(
         "UPDATE wm_download_job"
         "   SET state = 'queued', last_err = NULL, updated = NOW()"
         " WHERE state = 'running'", res) == SUCCESS && res->ok)
    ok = SUCCESS;

  else
    clam(CLAM_WARN, WM_DL_CTX, "orphan reset failed: %s",
        res->error[0] != '\0' ? res->error : "(no driver error)");

  db_result_free(res);
  return(ok);
}

// ------------------------------------------------------------------ //
// Lifecycle                                                          //
// ------------------------------------------------------------------ //

bool
wm_dl_init(whenmoon_state_t *st)
{
  bool ok = SUCCESS;

  if(st == NULL)
    return(FAIL);

  pthread_mutex_lock(&wm_dl_schema_lock);

  if(wm_dl_schema_ensured)
  {
    pthread_mutex_unlock(&wm_dl_schema_lock);
    st->dl_ready = true;
    return(SUCCESS);
  }

  for(size_t i = 0;
      i < sizeof(wm_dl_ddl_core) / sizeof(wm_dl_ddl_core[0]);
      i++)
  {
    if(wm_dl_run_ddl(wm_dl_ddl_core[i]) != SUCCESS)
    {
      ok = FAIL;
      break;
    }
  }

  // WM-S6: install the candle_upsample plpgsql function after the
  // core DDL succeeds. Must run before the per-daemon guard flips so
  // that a bot starting on a schema whose function was manually
  // dropped reinstalls it on next boot.
  if(ok == SUCCESS && wm_dl_install_candle_upsample_fn() != SUCCESS)
    ok = FAIL;

  if(ok == SUCCESS)
    wm_dl_schema_ensured = true;

  pthread_mutex_unlock(&wm_dl_schema_lock);

  if(ok == SUCCESS)
  {
    // Crash-recovery: flip any rows left in 'running' back to 'queued'
    // before the scheduler loads jobs. Idempotent — every boot runs it
    // even when no rows match.
    wm_dl_reset_orphan_jobs();

    st->dl_ready = true;
    clam(CLAM_INFO, WM_DL_CTX, "downloader schema ready");
  }

  else
    clam(CLAM_WARN, WM_DL_CTX, "downloader schema init failed");

  return(ok);
}

// S1 stub. WM-S4 will tear down the per-bot job scheduler here.
void
wm_dl_destroy(whenmoon_state_t *st)
{
  if(st != NULL)
    st->dl_ready = false;
}

// ------------------------------------------------------------------ //
// Table naming                                                       //
// ------------------------------------------------------------------ //

bool
wm_candle_table_name(int32_t market_id, char *out, size_t cap)
{
  int n;

  if(out == NULL || cap == 0 || market_id < 0)
    return(FAIL);

  n = snprintf(out, cap, "wm_candles_%" PRId32, market_id);

  if(n < 0 || (size_t)n >= cap)
    return(FAIL);

  return(SUCCESS);
}

// ------------------------------------------------------------------ //
// Per-pair table DDL (lazy)                                          //
// ------------------------------------------------------------------ //

bool
wm_candle_table_ensure(int32_t market_id)
{
  char  name[WM_DL_TABLE_SZ];
  char  sql[512];
  int   n;

  if(wm_candle_table_name(market_id, name, sizeof(name)) != SUCCESS)
    return(FAIL);

  n = snprintf(sql, sizeof(sql), wm_candle_table_ddl_fmt, name);

  if(n < 0 || (size_t)n >= sizeof(sql))
    return(FAIL);

  return(wm_dl_run_ddl(sql));
}

// ------------------------------------------------------------------ //
// Range probes (WM-BT-3)                                             //
// ------------------------------------------------------------------ //

// Shared SELECT MIN/MAX(ts) helper. `agg` is "MIN" or "MAX" — pasted
// directly into the SQL (NEVER take this from user input).
static bool
wm_bt_bar_ms_one(int32_t market_id, const char *agg, int64_t *out_ms)
{
  db_result_t  *res = NULL;
  char          table[WM_DL_TABLE_SZ];
  char          sql[256];
  int           n;
  bool          ok = FAIL;

  if(out_ms == NULL || agg == NULL)
    return(FAIL);

  *out_ms = 0;

  if(wm_candle_table_name(market_id, table, sizeof(table)) != SUCCESS)
    return(FAIL);

  n = snprintf(sql, sizeof(sql),
      "SELECT (EXTRACT(EPOCH FROM %s(ts))::BIGINT * 1000) AS ts_ms"
      "  FROM %s",
      agg, table);

  if(n < 0 || (size_t)n >= sizeof(sql))
    return(FAIL);

  res = db_result_alloc();

  if(db_query(sql, res) != SUCCESS || !res->ok)
    goto out;

  if(res->rows != 1)
    goto out;

  {
    const char *s = db_result_get(res, 0, 0);

    // NULL = empty table (MIN/MAX over zero rows). Not an error per
    // se — caller distinguishes via the SUCCESS/FAIL return.
    if(s == NULL || s[0] == '\0')
      goto out;

    // `s` is the bar's OPEN ms (table stores ts as open). Caller
    // semantic is close ms — add the 60000 here so consumers don't
    // need to know the offset.
    *out_ms = (int64_t)strtoll(s, NULL, 10) + 60000;
  }

  ok = SUCCESS;

out:
  db_result_free(res);
  return(ok);
}

bool
wm_bt_latest_1m_bar_ms(int32_t market_id, int64_t *out_ms)
{
  return(wm_bt_bar_ms_one(market_id, "MAX", out_ms));
}

bool
wm_bt_earliest_1m_bar_ms(int32_t market_id, int64_t *out_ms)
{
  return(wm_bt_bar_ms_one(market_id, "MIN", out_ms));
}

// ------------------------------------------------------------------ //
// Market registry                                                    //
// ------------------------------------------------------------------ //

bool
wm_market_lookup(const char *exchange, const char *exchange_symbol,
    int32_t *out_id)
{
  db_result_t *res        = NULL;
  char        *e_exchange = NULL;
  char        *e_symbol   = NULL;
  char         sql[1024];
  bool         rc         = FAIL;

  if(out_id != NULL)
    *out_id = -1;

  if(exchange == NULL || exchange_symbol == NULL || out_id == NULL)
    return(FAIL);

  e_exchange = db_escape(exchange);
  e_symbol   = db_escape(exchange_symbol);

  if(e_exchange == NULL || e_symbol == NULL)
    goto out;

  snprintf(sql, sizeof(sql),
      "SELECT id FROM wm_market"
      " WHERE exchange = '%s' AND exchange_symbol = '%s'",
      e_exchange, e_symbol);

  res = db_result_alloc();

  if(db_query(sql, res) == SUCCESS && res->ok)
  {
    rc = SUCCESS;

    if(res->rows == 1)
    {
      const char *s = db_result_get(res, 0, 0);

      if(s != NULL)
        *out_id = (int32_t)strtol(s, NULL, 10);
    }
  }

  db_result_free(res);

out:
  if(e_exchange != NULL) mem_free(e_exchange);
  if(e_symbol   != NULL) mem_free(e_symbol);

  return(rc);
}

// Resolve (exchange, base, quote, exchange_symbol) to a wm_market.id.
// On miss, INSERT ... RETURNING id with NULL increments — the increments
// columns stay NULL until the row is reconciled against a live exchange
// product list. Never composes SQL with raw user-supplied tokens — every
// string goes through db_escape first. A failed lookup returns -1
// rather than attempting the INSERT.
int32_t
wm_market_lookup_or_create(const char *exchange, const char *base_asset,
    const char *quote_asset, const char *exchange_symbol)
{
  db_result_t         *res       = NULL;
  char                *e_exchange = NULL;
  char                *e_base     = NULL;
  char                *e_quote    = NULL;
  char                *e_symbol   = NULL;
  char                 sql[1024];
  int32_t              id        = -1;

  if(exchange == NULL || base_asset == NULL ||
     quote_asset == NULL || exchange_symbol == NULL)
    return(-1);

  if(wm_market_lookup(exchange, exchange_symbol, &id) != SUCCESS ||
     id >= 0)
    return(id);

  e_exchange = db_escape(exchange);
  e_base     = db_escape(base_asset);
  e_quote    = db_escape(quote_asset);
  e_symbol   = db_escape(exchange_symbol);

  if(e_exchange == NULL || e_base == NULL ||
     e_quote == NULL || e_symbol == NULL)
    goto out;

  // Create path -----------------------------------------------------
  snprintf(sql, sizeof(sql),
      "INSERT INTO wm_market"
      " (exchange, base_asset, quote_asset, exchange_symbol)"
      " VALUES ('%s', '%s', '%s', '%s')"
      " RETURNING id",
      e_exchange, e_base, e_quote, e_symbol);

  res = db_result_alloc();

  if(db_query(sql, res) == SUCCESS && res->ok &&
     res->rows == 1)
  {
    const char *s = db_result_get(res, 0, 0);

    if(s != NULL)
      id = (int32_t)strtol(s, NULL, 10);
  }

  else
    clam(CLAM_WARN, WM_DL_CTX,
        "market create failed for %s:%s:%s (%s): %s",
        exchange, base_asset, quote_asset, exchange_symbol,
        (res->error[0] != '\0')
            ? res->error : "(no driver error)");

  db_result_free(res);
  res = NULL;

out:
  if(e_exchange != NULL) mem_free(e_exchange);
  if(e_base     != NULL) mem_free(e_base);
  if(e_quote    != NULL) mem_free(e_quote);
  if(e_symbol   != NULL) mem_free(e_symbol);

  return(id);
}
