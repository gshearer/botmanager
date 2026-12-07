// dl_schema.h — DDL + market registry resolver for whenmoon downloader.
//
// Internal. WHENMOON_INTERNAL-gated like siblings market.h / account.h.
// The downloader proper (scheduler, worker, coverage tracker) lands in
// WM-S2+. S1 exposes only the metadata-schema bootstrap and the
// (exchange, base, quote, symbol) -> wm_market.id resolver.

#ifndef BM_WHENMOON_DL_SCHEMA_H
#define BM_WHENMOON_DL_SCHEMA_H

#ifdef WHENMOON_INTERNAL

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WM_DL_CTX         "whenmoon.dl"

// Buffer size for per-pair candle table names. The widest name we
// render is "wm_candles_<int32_t>" where the int32_t maxes out at 10
// decimal digits: 11 ("wm_candles_") + 10 + NUL = 22. 32 gives slack
// and aligns nicely.
#define WM_DL_TABLE_SZ    32

struct whenmoon_state;

// Lifecycle — called from whenmoon_start_cb / whenmoon_destroy.
// wm_dl_init runs the core DDL (metadata tables) once per daemon and
// flips st->dl_ready on success. Subsequent calls on a second bot
// observe the per-process guard and no-op the DDL pass, still flipping
// st->dl_ready. Returns SUCCESS on success, FAIL on DDL error.
bool wm_dl_init(struct whenmoon_state *st);

// S1 stub: clears st->dl_ready. Scheduler / worker teardown lands in
// WM-S4. No-op on NULL.
void wm_dl_destroy(struct whenmoon_state *st);

// Market resolution. Returns -1 on failure (NULL args, OOM on escape,
// SQL error, or CB cache miss on a create path for a non-coinbase
// exchange); writes the registry id on success. Idempotent: lookup
// hits an existing row, the create path runs only on first encounter.
// For "coinbase" entries the create path consults the product cache to
// fill in base_increment / quote_increment; other exchanges INSERT
// with NULL increments.
int32_t wm_market_lookup_or_create(const char *exchange,
    const char *base_asset, const char *quote_asset,
    const char *exchange_symbol);

// Market lookup only — never writes. SUCCESS with *out_id set to the
// registry id on a hit, or to -1 when no row names the pair; FAIL (and
// *out_id -1) on NULL args, OOM on escape, or SQL error. A read verb
// uses this; wm_market_lookup_or_create is its lookup step.
bool wm_market_lookup(const char *exchange, const char *exchange_symbol,
    int32_t *out_id);

// Candle table-name rendering. Writes "wm_candles_<id>" into `out`.
// Returns SUCCESS on success, FAIL when `out`/`cap` cannot hold the
// result or `market_id` is negative.
bool wm_candle_table_name(int32_t market_id, char *out, size_t cap);

// Lazy per-pair DDL. Idempotent (CREATE TABLE IF NOT EXISTS); safe
// to call on every page insert. Callers SHOULD cache the "ensured"
// bit per-job to avoid hammering Postgres with redundant DDL runs in
// the hot path.
bool wm_candle_table_ensure(int32_t market_id);

// Returns the newest / earliest 1m bar's `ts_close_ms` (open + 60000)
// in `*out_ms`. FAIL when the table is missing, the query errors,
// or the table is empty; `*out_ms` is set to 0 on FAIL.
bool wm_bt_latest_1m_bar_ms(int32_t market_id, int64_t *out_ms);
bool wm_bt_earliest_1m_bar_ms(int32_t market_id, int64_t *out_ms);

#endif // WHENMOON_INTERNAL

#endif // BM_WHENMOON_DL_SCHEMA_H
