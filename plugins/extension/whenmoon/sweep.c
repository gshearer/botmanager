// botmanager — MIT
// Whenmoon backtest sweep planner + worker pool + reload gate (WM-LT-6).
//
// One sweep = N iterations of wm_backtest_run_iteration_with_id over a
// shared snapshot. Each iteration uses a different parameter vector
// drawn from the cartesian product of the declared sweep axes; each
// runs on its own worker thread. wm_backtest_run_iteration_with_id
// creates a per-iteration synthetic market internally, so workers
// never share state.
//
// Per-iteration parameter delivery uses the strategy KV resolver's
// per-market override slot. The worker pre-allocates a synthetic id,
// kv_register's the per-iter slot under
// "plugin.whenmoon.market.<id>.strategy.<name>.<axis>", kv_set's the
// sweep value, then hands the same id to wm_backtest_run_iteration_-
// with_id; the strategy's init_fn picks up the override via the
// existing two-tier resolver. After the iteration completes (success or
// fail) the worker drops the per-iter KV slots via kv_delete_prefix.
//
// Reload safety: a sweep increments wm_bt_sweep_active_inc on entry;
// /whenmoon backtest reload acquires the global reload lock and waits
// for the active counter to hit zero before performing dlclose+dlopen.
// This prevents a strategy unload from invalidating the function
// pointers cached for an in-flight iteration.

#define WHENMOON_INTERNAL
#include "sweep.h"

#include "backtest.h"
#include "market.h"
#include "market_engine.h"
#include "strategy.h"
#include "whenmoon.h"
#include "whenmoon_strategy.h"

#include "alloc.h"
#include "clam.h"
#include "cmd.h"
#include "colors.h"
#include "common.h"
#include "kv.h"

#include <errno.h>
#include <float.h>
#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include <json-c/json.h>
#include <json-c/json_util.h>

#define WM_SWEEP_CTX                "whenmoon.sweep"
#define WM_BT_KV_PREFIX             "plugin.whenmoon.market.bt:"
#define WM_BT_KV_MAX_THREADS        "plugin.whenmoon.backtest.max_threads"
#define WM_BT_RELOAD_WAIT_LOG_SEC   5
#define WM_BT_RESULT_NOSCORE        (-DBL_MAX)
#define WM_BT_HOST_RESERVED_CPUS    2u
#define WM_BT_WORKER_NICE          19

// ----------------------------------------------------------------------- //
// Reload-coordination state                                               //
// ----------------------------------------------------------------------- //
//
// Sweeps and the /whenmoon backtest reload verb coordinate via a single
// process-wide mutex + an active-sweep refcount. Sweep entry takes the
// mutex briefly to bump the refcount, then drops it; reload acquires
// the mutex (blocking new sweeps from starting) and waits for the
// refcount to fall to zero before touching the strategy plugin.

static atomic_uint_fast32_t g_bt_active_sweeps = 0;
static pthread_mutex_t      g_bt_reload_lock   = PTHREAD_MUTEX_INITIALIZER;

// ----------------------------------------------------------------------- //
// Score helpers                                                           //
// ----------------------------------------------------------------------- //

bool
wm_bt_sweep_score_parse(const char *tok, wm_bt_sweep_score_t *out)
{
  if(tok == NULL || out == NULL)
    return(FAIL);

  if(strcasecmp(tok, "realized") == 0) { *out = WM_BT_SCORE_REALIZED;      return(SUCCESS); }
  if(strcasecmp(tok, "sharpe")   == 0) { *out = WM_BT_SCORE_SHARPE;        return(SUCCESS); }
  if(strcasecmp(tok, "sortino")  == 0) { *out = WM_BT_SCORE_SORTINO;       return(SUCCESS); }
  if(strcasecmp(tok, "equity")   == 0) { *out = WM_BT_SCORE_EQUITY;        return(SUCCESS); }
  if(strcasecmp(tok, "pf")       == 0) { *out = WM_BT_SCORE_PROFIT_FACTOR; return(SUCCESS); }
  if(strcasecmp(tok, "sat")      == 0) { *out = WM_BT_SCORE_SAT;           return(SUCCESS); }

  return(FAIL);
}

const char *
wm_bt_sweep_score_name(wm_bt_sweep_score_t s)
{
  switch(s)
  {
    case WM_BT_SCORE_REALIZED:      return("realized");
    case WM_BT_SCORE_SHARPE:        return("sharpe");
    case WM_BT_SCORE_SORTINO:       return("sortino");
    case WM_BT_SCORE_EQUITY:        return("equity");
    case WM_BT_SCORE_PROFIT_FACTOR: return("pf");
    case WM_BT_SCORE_SAT:           return("sat");
  }

  return("?");
}

double
wm_bt_sat_score(const wm_market_session_snapshot_t *snap, double bench_ratio)
{
  double start_cash;
  double sat;

  if(snap == NULL || !isfinite(bench_ratio) || bench_ratio <= 0.0)
    return(WM_BT_RESULT_NOSCORE);

  start_cash = snap->stats[WM_MARKET_MODE_PAPER].starting_cash;

  if(!isfinite(start_cash) || start_cash <= 0.0)
    return(WM_BT_RESULT_NOSCORE);

  sat = wm_bt_compute_equity(snap) / start_cash / bench_ratio - 1.0;

  return(isfinite(sat) ? sat : WM_BT_RESULT_NOSCORE);
}

double
wm_bt_sweep_score_value(const wm_market_session_snapshot_t *snap,
    wm_bt_sweep_score_t score, double bench_ratio)
{
  const wm_market_stats_t *st;
  double                   v;

  if(snap == NULL)
    return(WM_BT_RESULT_NOSCORE);

  st = &snap->stats[WM_MARKET_MODE_PAPER];

  switch(score)
  {
    case WM_BT_SCORE_REALIZED:
      v = st->realized_pnl_lifetime;
      break;

    case WM_BT_SCORE_EQUITY:
      v = wm_bt_compute_equity(snap);
      break;

    // A zero-trade book is a real satoshi score and a bad one — it sat
    // in cash while the asset moved — so this selector deliberately
    // does NOT take the degenerate-to-NOSCORE exit the ratio metrics
    // below take.
    case WM_BT_SCORE_SAT:
      return(wm_bt_sat_score(snap, bench_ratio));

    // WM-MK-6 restores Sharpe / Sortino / PF on top of the per-market
    // session: snapshot carries pre-computed Sharpe + Sortino from the
    // shared equity-samples ring; PF derives from the per-mode stats
    // (gross_profit / gross_loss). Each helper returns 0.0 on degenerate
    // input (fewer than two returns, zero variance, no losses); we map
    // that to NOSCORE so zero-trade iterations sort to the bottom
    // alongside REALIZED's natural-zero handling below.
    case WM_BT_SCORE_SHARPE:
      v = snap->sharpe;

      if(v == 0.0)
        return(WM_BT_RESULT_NOSCORE);

      break;

    case WM_BT_SCORE_SORTINO:
      v = snap->sortino;

      if(v == 0.0)
        return(WM_BT_RESULT_NOSCORE);

      break;

    case WM_BT_SCORE_PROFIT_FACTOR:
      v = wm_market_stats_profit_factor(st);

      if(v == 0.0)
        return(WM_BT_RESULT_NOSCORE);

      break;

    default:
      return(WM_BT_RESULT_NOSCORE);
  }

  // NaN / -inf collapse to NOSCORE so they sort to the bottom.
  if(!isfinite(v))
    return(WM_BT_RESULT_NOSCORE);

  return(v);
}

// ----------------------------------------------------------------------- //
// Plan: init / axis_add / finalize / iter_indices                         //
// ----------------------------------------------------------------------- //

// Default thread count for new sweep plans (WM-BT-5). Composition order:
// raw CPU count from `sysconf(_SC_NPROCESSORS_ONLN)` minus
// WM_BT_HOST_RESERVED_CPUS so the rest of the daemon (IRC handlers,
// marketwatch poll, live engine, etc.) and the OS keep two cores free,
// then cap by the `plugin.whenmoon.backtest.max_threads` KV (0 = no
// cap), then clamp to [WM_BT_WORKERS_MIN, WM_BT_WORKERS_MAX].
uint32_t
wm_bt_sweep_threads_cap(uint32_t workers)
{
  int64_t cap = kv_get_int(WM_BT_KV_MAX_THREADS);

  if(cap > 0 && (int64_t)workers > cap)
    return((uint32_t)cap);

  return(workers);
}

static uint32_t
wm_bt_default_thread_count(void)
{
  long     n_cpu = sysconf(_SC_NPROCESSORS_ONLN);
  uint32_t w;

  if(n_cpu <= 0)
    n_cpu = 1;

  w = ((uint32_t)n_cpu > WM_BT_HOST_RESERVED_CPUS)
      ? (uint32_t)n_cpu - WM_BT_HOST_RESERVED_CPUS
      : 1u;

  w = wm_bt_sweep_threads_cap(w);

  if(w < WM_BT_WORKERS_MIN)
    w = WM_BT_WORKERS_MIN;

  if(w > WM_BT_WORKERS_MAX)
    w = WM_BT_WORKERS_MAX;

  return(w);
}

void
wm_bt_sweep_plan_init(wm_bt_sweep_plan_t *plan)
{
  if(plan == NULL)
    return;

  memset(plan, 0, sizeof(*plan));

  plan->n_axes        = 0;
  plan->total_iters   = 1;
  plan->score         = WM_BT_SCORE_REALIZED;
  plan->top_k         = 1;
  plan->perfold_top_k = 0;
  plan->workers       = wm_bt_default_thread_count();
}

static const wm_strategy_param_t *
wm_bt_sweep_find_param(const loaded_strategy_t *ls, const char *name,
    char *avail_buf, size_t avail_cap)
{
  uint32_t i;
  size_t   off = 0;

  if(ls == NULL || name == NULL)
    return(NULL);

  // Build available-name list as we walk; renderer uses it on miss.
  if(avail_buf != NULL && avail_cap > 0)
    avail_buf[0] = '\0';

  for(i = 0; i < ls->meta.n_params; i++)
  {
    const wm_strategy_param_t *p = &ls->meta.params[i];

    if(p->name != NULL && avail_buf != NULL && off < avail_cap)
    {
      int n = snprintf(avail_buf + off, avail_cap - off,
          "%s%s", off == 0 ? "" : ", ", p->name);

      if(n > 0)
        off += (size_t)n;
    }
  }

  for(i = 0; i < ls->meta.n_params; i++)
  {
    const wm_strategy_param_t *p = &ls->meta.params[i];

    if(p->name != NULL && strcmp(p->name, name) == 0)
      return(p);
  }

  return(NULL);
}

// Parse a single numeric token (int or double). Sets *out and returns
// SUCCESS on a clean parse; FAIL otherwise.
static bool
wm_bt_sweep_parse_double(const char *tok, double *out)
{
  char  *end = NULL;
  double v;

  if(tok == NULL || tok[0] == '\0' || out == NULL)
    return(FAIL);

  errno = 0;
  v     = strtod(tok, &end);

  if(end == tok || errno != 0 || (end != NULL && *end != '\0'))
    return(FAIL);

  if(!isfinite(v))
    return(FAIL);

  *out = v;
  return(SUCCESS);
}

static bool
wm_bt_sweep_parse_value_list(const char *list,
    wm_bt_sweep_axis_t *axis, char *err, size_t err_cap)
{
  char         buf[1024];
  char        *save = NULL;
  char        *tok;
  uint32_t     n = 0;
  size_t       len;

  if(list == NULL || axis == NULL)
    return(FAIL);

  // Strip a single matched `[...]` pair so callers can write either
  // `v1,v2,v3` or `[v1,v2,v3]`; the bracketed form is documented in
  // the /whenmoon backtest run help text.
  if(list[0] == '[')
  {
    len = strlen(list);

    if(len < 2 || list[len - 1] != ']')
    {
      if(err != NULL)
        snprintf(err, err_cap,
            "axis '%s': unterminated '[' in value list", axis->name);
      return(FAIL);
    }

    if(len - 2 >= sizeof(buf))
    {
      if(err != NULL)
        snprintf(err, err_cap, "value list too long");
      return(FAIL);
    }

    memcpy(buf, list + 1, len - 2);
    buf[len - 2] = '\0';
  }
  else
  {
    if(strlen(list) >= sizeof(buf))
    {
      if(err != NULL)
        snprintf(err, err_cap, "value list too long");
      return(FAIL);
    }

    snprintf(buf, sizeof(buf), "%s", list);
  }

  for(tok = strtok_r(buf, ",", &save); tok != NULL;
      tok = strtok_r(NULL, ",", &save))
  {
    double v;

    if(n >= WM_BT_SWEEP_MAX_VALUES)
    {
      if(err != NULL)
        snprintf(err, err_cap, "axis '%s' has > %u values",
            axis->name, (unsigned)WM_BT_SWEEP_MAX_VALUES);
      return(FAIL);
    }

    if(wm_bt_sweep_parse_double(tok, &v) != SUCCESS)
    {
      if(err != NULL)
        snprintf(err, err_cap, "axis '%s': bad value '%s'",
            axis->name, tok);
      return(FAIL);
    }

    axis->values[n++] = v;
  }

  if(n == 0)
  {
    if(err != NULL)
      snprintf(err, err_cap, "axis '%s' has no values", axis->name);
    return(FAIL);
  }

  axis->n_values = n;
  return(SUCCESS);
}

static bool
wm_bt_sweep_parse_range(const char *expr,
    wm_bt_sweep_axis_t *axis, char *err, size_t err_cap)
{
  char    buf[256];
  char   *colon1;
  char   *colon2;
  double  lo, step, hi;
  double  v;
  uint32_t n = 0;
  // Tolerance for the upper-bound comparison: half a step is plenty.
  // Without this, accumulated FP error can drop the last point on a
  // range like "30:10:70" where 30+4*10 should equal 70 exactly but
  // could end up as 69.9999.... slipping past the strict <= test.
  double  hi_tol;

  if(expr == NULL || axis == NULL)
    return(FAIL);

  if(strlen(expr) >= sizeof(buf))
  {
    if(err != NULL)
      snprintf(err, err_cap, "range expression too long");
    return(FAIL);
  }

  snprintf(buf, sizeof(buf), "%s", expr);

  colon1 = strchr(buf, ':');

  if(colon1 == NULL)
    return(FAIL);

  *colon1 = '\0';
  colon2  = strchr(colon1 + 1, ':');

  if(colon2 == NULL)
  {
    if(err != NULL)
      snprintf(err, err_cap,
          "axis '%s': range needs lo:step:hi", axis->name);
    return(FAIL);
  }

  *colon2 = '\0';

  if(wm_bt_sweep_parse_double(buf,        &lo)   != SUCCESS ||
     wm_bt_sweep_parse_double(colon1 + 1, &step) != SUCCESS ||
     wm_bt_sweep_parse_double(colon2 + 1, &hi)   != SUCCESS)
  {
    if(err != NULL)
      snprintf(err, err_cap, "axis '%s': bad range", axis->name);
    return(FAIL);
  }

  if(step <= 0.0)
  {
    if(err != NULL)
      snprintf(err, err_cap,
          "axis '%s': step must be > 0 (got %.6g)", axis->name, step);
    return(FAIL);
  }

  if(hi < lo)
  {
    if(err != NULL)
      snprintf(err, err_cap,
          "axis '%s': hi (%.6g) < lo (%.6g)", axis->name, hi, lo);
    return(FAIL);
  }

  hi_tol = hi + step * 0.5;

  for(v = lo; v <= hi_tol; v += step)
  {
    if(n >= WM_BT_SWEEP_MAX_VALUES)
    {
      if(err != NULL)
        snprintf(err, err_cap,
            "axis '%s' would expand to > %u values"
            " (lo=%.6g step=%.6g hi=%.6g)",
            axis->name, (unsigned)WM_BT_SWEEP_MAX_VALUES, lo, step, hi);
      return(FAIL);
    }

    axis->values[n++] = v;
  }

  if(n == 0)
  {
    if(err != NULL)
      snprintf(err, err_cap, "axis '%s' produced no values", axis->name);
    return(FAIL);
  }

  axis->n_values = n;
  return(SUCCESS);
}

bool
wm_bt_sweep_axis_add(wm_bt_sweep_plan_t *plan,
    const loaded_strategy_t *ls, const char *expr,
    char *err, size_t err_cap)
{
  const wm_strategy_param_t *p;
  wm_bt_sweep_axis_t        *axis;
  char                       avail[256];
  char                       buf[1024];
  char                      *eq;
  size_t                     name_len;

  if(err != NULL && err_cap > 0)
    err[0] = '\0';

  if(plan == NULL || ls == NULL || expr == NULL)
    return(FAIL);

  if(strlen(expr) >= sizeof(buf))
  {
    if(err != NULL)
      snprintf(err, err_cap, "--sweep expression too long");
    return(FAIL);
  }

  snprintf(buf, sizeof(buf), "%s", expr);

  eq = strchr(buf, '=');

  if(eq == NULL)
  {
    if(err != NULL)
      snprintf(err, err_cap,
          "--sweep needs <name>=<values>; got '%s'", expr);
    return(FAIL);
  }

  *eq      = '\0';
  name_len = strlen(buf);

  if(name_len == 0)
  {
    if(err != NULL)
      snprintf(err, err_cap, "--sweep: empty axis name");
    return(FAIL);
  }

  if(name_len >= WM_BT_SWEEP_NAME_SZ)
  {
    if(err != NULL)
      snprintf(err, err_cap,
          "--sweep: axis name too long (max %u chars)",
          (unsigned)(WM_BT_SWEEP_NAME_SZ - 1));
    return(FAIL);
  }

  // Validate against the strategy's declared schema.
  p = wm_bt_sweep_find_param(ls, buf, avail, sizeof(avail));

  if(p == NULL)
  {
    if(err != NULL)
      snprintf(err, err_cap,
          "unknown sweep param '%s' (available: %s)",
          buf, avail[0] != '\0' ? avail : "<none>");
    return(FAIL);
  }

  if(p->type == WM_PARAM_STR)
  {
    if(err != NULL)
      snprintf(err, err_cap,
          "axis '%s' has string type; only numeric params can sweep",
          buf);
    return(FAIL);
  }

  // Replace-on-collision: a same-name axis silently overwrites the
  // earlier entry. The expected usage is `--config <file>` (which
  // calls this helper internally) followed by inline `--sweep
  // <name>=...` overrides — inline must win, regardless of argv order
  // relative to --config, because wm_bt_cmd_run does --config in a
  // dedicated first pass before the inline flag walk. The same rule
  // applies to repeated --sweep entries: last write wins. The cap
  // check below only fires when we are actually appending a new axis.
  bool replace = false;
  {
    uint32_t i;

    for(i = 0; i < plan->n_axes; i++)
      if(strcmp(plan->axes[i].name, buf) == 0)
      {
        axis    = &plan->axes[i];
        replace = true;
        break;
      }
  }

  if(!replace)
  {
    if(plan->n_axes >= WM_BT_SWEEP_MAX_PARAMS)
    {
      if(err != NULL)
        snprintf(err, err_cap, "too many sweep axes (max %u)",
            (unsigned)WM_BT_SWEEP_MAX_PARAMS);
      return(FAIL);
    }

    axis = &plan->axes[plan->n_axes];
  }

  memset(axis, 0, sizeof(*axis));
  strlcpy(axis->name, buf, sizeof(axis->name));
  axis->type = p->type;

  // Range form (lo:step:hi) when the values text contains ':' before
  // any ',' — colons are not legal inside discrete value lists.
  // Bracketed lists `[a,b,c]` route to parse_value_list, which strips
  // the brackets internally.
  {
    const char *vals  = eq + 1;
    const char *colon = strchr(vals, ':');
    const char *comma = strchr(vals, ',');

    if(vals[0] != '[' && colon != NULL && (comma == NULL || colon < comma))
    {
      if(wm_bt_sweep_parse_range(vals, axis, err, err_cap) != SUCCESS)
        return(FAIL);
    }

    else
    {
      if(wm_bt_sweep_parse_value_list(vals, axis, err, err_cap)
             != SUCCESS)
        return(FAIL);
    }
  }

  if(!replace)
    plan->n_axes++;

  return(SUCCESS);
}

bool
wm_bt_sweep_plan_finalize(wm_bt_sweep_plan_t *plan,
    char *err, size_t err_cap)
{
  uint64_t total = 1;
  uint32_t i;

  if(err != NULL && err_cap > 0)
    err[0] = '\0';

  if(plan == NULL)
    return(FAIL);

  for(i = 0; i < plan->n_axes; i++)
    total *= (uint64_t)plan->axes[i].n_values;

  if(total > (uint64_t)WM_BT_SWEEP_MAX_ITERS)
  {
    if(err != NULL)
      snprintf(err, err_cap,
          "sweep too large (got %" PRIu64 ", cap %u)",
          total, (unsigned)WM_BT_SWEEP_MAX_ITERS);
    return(FAIL);
  }

  plan->total_iters = (uint32_t)total;

  // Clamp top_k to total. Reduce noise on tiny sweeps.
  if(plan->top_k == 0 || plan->top_k > plan->total_iters)
    plan->top_k = plan->total_iters;

  // perfold_top_k: 0 stays 0 ("follow top_k"); an explicit request is
  // clamped to total like top_k above.
  if(plan->perfold_top_k > plan->total_iters)
    plan->perfold_top_k = plan->total_iters;

  if(plan->workers < WM_BT_WORKERS_MIN)
    plan->workers = WM_BT_WORKERS_MIN;

  if(plan->workers > WM_BT_WORKERS_MAX)
    plan->workers = WM_BT_WORKERS_MAX;

  return(SUCCESS);
}

// ----------------------------------------------------------------------- //
// JSON --config loader (WM-BT-4)                                          //
// ----------------------------------------------------------------------- //
//
// One config file describes a `params` object whose values are scalars,
// arrays (discrete list), or objects with start/step/end (range). The
// loader renders each value back to the "name=expr" textual form that
// wm_bt_sweep_axis_add already understands. Inline --sweep then layers
// over the file via the replace-on-collision dedup in axis_add.

static bool
wm_bt_render_jarray(struct json_object *arr, char *out, size_t cap,
    const char *path, const char *key, char *err, size_t err_cap)
{
  size_t  n_elem = (size_t)json_object_array_length(arr);
  size_t  i;
  size_t  written = 0;
  int     m;

  if(n_elem == 0)
  {
    if(err != NULL)
      snprintf(err, err_cap,
          "config '%s': param '%s' has empty list", path, key);
    return(FAIL);
  }

  if(cap < 3)
    goto too_long;

  out[written++] = '[';

  for(i = 0; i < n_elem; i++)
  {
    struct json_object *el  = json_object_array_get_idx(arr, (int)i);
    enum   json_type    et  = json_object_get_type(el);
    const  char        *sep = (i == 0) ? "" : ",";

    if(et == json_type_int)
      m = snprintf(out + written, cap - written,
          "%s%" PRId64, sep, json_object_get_int64(el));

    else if(et == json_type_double)
      m = snprintf(out + written, cap - written,
          "%s%g", sep, json_object_get_double(el));

    else
    {
      if(err != NULL)
        snprintf(err, err_cap,
            "config '%s': param '%s' list element %zu not a number",
            path, key, i);
      return(FAIL);
    }

    if(m < 0 || (size_t)m >= cap - written)
      goto too_long;

    written += (size_t)m;
  }

  if(written + 2 > cap)          // ']' + NUL
    goto too_long;

  out[written++] = ']';
  out[written]   = '\0';
  return(SUCCESS);

too_long:
  if(err != NULL)
    snprintf(err, err_cap,
        "config '%s': param '%s' expression too long", path, key);
  return(FAIL);
}

bool
wm_bt_load_config_file(wm_bt_sweep_plan_t *plan,
    const loaded_strategy_t *ls, const char *path,
    char *err, size_t err_cap)
{
  struct json_object *root   = NULL;
  struct json_object *params = NULL;
  bool                ok     = SUCCESS;

  if(err != NULL && err_cap > 0)
    err[0] = '\0';

  if(plan == NULL || ls == NULL || path == NULL)
    return(FAIL);

  root = json_object_from_file(path);

  if(root == NULL)
  {
    if(err != NULL)
      snprintf(err, err_cap,
          "config '%s' read/parse failed: %s",
          path, json_util_get_last_err());
    return(FAIL);
  }

  if(!json_object_object_get_ex(root, "params", &params) ||
     !json_object_is_type(params, json_type_object))
  {
    if(err != NULL)
      snprintf(err, err_cap,
          "config '%s' missing top-level 'params' object", path);
    json_object_put(root);
    return(FAIL);
  }

  json_object_object_foreach(params, key, val)
  {
    char            expr[1024];
    char            vals[768];
    enum json_type  t   = json_object_get_type(val);
    int             n   = 0;

    if(t == json_type_int)
    {
      n = snprintf(expr, sizeof(expr), "%s=%" PRId64,
          key, json_object_get_int64(val));
    }

    else if(t == json_type_double)
    {
      n = snprintf(expr, sizeof(expr), "%s=%g",
          key, json_object_get_double(val));
    }

    else if(t == json_type_array)
    {
      if(wm_bt_render_jarray(val, vals, sizeof(vals), path, key,
             err, err_cap) != SUCCESS)
      {
        ok = FAIL;
        break;
      }

      n = snprintf(expr, sizeof(expr), "%s=%s", key, vals);
    }

    else if(t == json_type_object)
    {
      struct json_object *jstart = NULL;
      struct json_object *jstep  = NULL;
      struct json_object *jend   = NULL;

      if(!json_object_object_get_ex(val, "start", &jstart) ||
         !json_object_object_get_ex(val, "step",  &jstep)  ||
         !json_object_object_get_ex(val, "end",   &jend))
      {
        if(err != NULL)
          snprintf(err, err_cap,
              "config '%s': param '%s' range needs start/step/end",
              path, key);
        ok = FAIL;
        break;
      }

      n = snprintf(expr, sizeof(expr), "%s=%g:%g:%g", key,
          json_object_get_double(jstart),
          json_object_get_double(jstep),
          json_object_get_double(jend));
    }

    else
    {
      if(err != NULL)
        snprintf(err, err_cap,
            "config '%s': param '%s' unsupported value type"
            " (need scalar, list, or {start,step,end})", path, key);
      ok = FAIL;
      break;
    }

    if(n < 0 || (size_t)n >= sizeof(expr))
    {
      if(err != NULL)
        snprintf(err, err_cap,
            "config '%s': param '%s' expression too long", path, key);
      ok = FAIL;
      break;
    }

    if(wm_bt_sweep_axis_add(plan, ls, expr, err, err_cap) != SUCCESS)
    {
      ok = FAIL;
      break;
    }
  }

  json_object_put(root);
  return(ok);
}

void
wm_bt_sweep_iter_indices(const wm_bt_sweep_plan_t *plan,
    uint32_t iter, uint32_t *out_indices)
{
  uint32_t  i;
  uint32_t  acc = iter;

  if(plan == NULL || out_indices == NULL)
    return;

  // Last axis varies fastest; mirrors C row-major iteration.
  for(i = plan->n_axes; i > 0; i--)
  {
    uint32_t a   = i - 1;
    uint32_t n   = plan->axes[a].n_values;

    out_indices[a] = (n != 0) ? (acc % n) : 0;
    acc            = (n != 0) ? (acc / n) : acc;
  }
}

// ----------------------------------------------------------------------- //
// Per-iteration KV management                                             //
// ----------------------------------------------------------------------- //

static kv_type_t
wm_bt_sweep_kv_type(wm_param_type_t t)
{
  switch(t)
  {
    case WM_PARAM_INT:    return(KV_INT64);
    case WM_PARAM_UINT:   return(KV_UINT64);
    case WM_PARAM_DOUBLE: return(KV_DOUBLE);
    case WM_PARAM_STR:    return(KV_STR);
  }

  return(KV_DOUBLE);
}

// Format `v` as a string suitable for kv_register/kv_set under `t`.
// INT/UINT round; DOUBLE renders %.10g.
static void
wm_bt_sweep_format_value(wm_param_type_t t, double v,
    char *out, size_t cap)
{
  if(out == NULL || cap == 0)
    return;

  switch(t)
  {
    case WM_PARAM_INT:
      snprintf(out, cap, "%" PRId64, (int64_t)llround(v));
      break;

    case WM_PARAM_UINT:
      snprintf(out, cap, "%" PRIu64, (uint64_t)llround(v < 0.0 ? 0 : v));
      break;

    case WM_PARAM_DOUBLE:
      snprintf(out, cap, "%.10g", v);
      break;

    case WM_PARAM_STR:
    default:
      out[0] = '\0';
      break;
  }
}

// Build the per-iter KV path. Returns SUCCESS / FAIL on overflow.
static bool
wm_bt_sweep_kv_path(const char *synth_id, const char *strategy,
    const char *axis_name, char *out, size_t cap)
{
  int n;

  if(synth_id == NULL || strategy == NULL || axis_name == NULL)
    return(FAIL);

  n = snprintf(out, cap,
      "plugin.whenmoon.market.%s.strategy.%s.%s",
      synth_id, strategy, axis_name);

  return((n > 0 && (size_t)n < cap) ? SUCCESS : FAIL);
}

static bool
wm_bt_sweep_apply_iter_kv(const char *synth_id, const char *strategy,
    const wm_bt_sweep_plan_t *plan, const uint32_t *indices,
    char *err, size_t err_cap)
{
  uint32_t a;

  for(a = 0; a < plan->n_axes; a++)
  {
    const wm_bt_sweep_axis_t *axis = &plan->axes[a];
    char                      path[KV_KEY_SZ];
    char                      val[64];
    double                    v = axis->values[indices[a]];

    if(wm_bt_sweep_kv_path(synth_id, strategy, axis->name,
           path, sizeof(path)) != SUCCESS)
    {
      if(err != NULL)
        snprintf(err, err_cap, "kv path overflow on '%s'", axis->name);
      return(FAIL);
    }

    wm_bt_sweep_format_value(axis->type, v, val, sizeof(val));

    // First call for this synth_id registers the slot at the right type.
    // Later iterations for the same synth_id won't recur (each iter
    // gets a unique synth_id), but be defensive against unforeseen
    // re-use by checking kv_exists first.
    if(!kv_exists(path))
    {
      if(kv_register(path, wm_bt_sweep_kv_type(axis->type),
             val, NULL, NULL, "") != SUCCESS)
      {
        if(err != NULL)
          snprintf(err, err_cap, "kv_register failed for '%s'", path);
        return(FAIL);
      }
    }

    else
    {
      if(kv_set(path, val) != SUCCESS)
      {
        if(err != NULL)
          snprintf(err, err_cap, "kv_set failed for '%s'", path);
        return(FAIL);
      }
    }
  }

  return(SUCCESS);
}

// Drop everything we wrote for a single iteration.
static void
wm_bt_sweep_drop_iter_kv(const char *synth_id)
{
  char prefix[KV_KEY_SZ];
  int  n;

  if(synth_id == NULL)
    return;

  n = snprintf(prefix, sizeof(prefix),
      "plugin.whenmoon.market.%s.", synth_id);

  if(n <= 0 || (size_t)n >= sizeof(prefix))
    return;

  kv_delete_prefix(prefix);
}

void
wm_bt_sweep_cleanup_stale_kv(void)
{
  uint32_t n = kv_delete_prefix(WM_BT_KV_PREFIX);

  if(n > 0)
    clam(CLAM_INFO, WM_SWEEP_CTX,
        "cleanup: dropped %u stale per-iter KV slots under %s",
        n, WM_BT_KV_PREFIX);
}

// ----------------------------------------------------------------------- //
// Worker pool                                                             //
// ----------------------------------------------------------------------- //

typedef struct
{
  // Atomic dispatch: each worker pulls the next iter index.
  atomic_uint_fast32_t        next_iter;

  // Shared inputs (read-only inside workers).
  whenmoon_state_t           *st;
  wm_backtest_snapshot_t     *snap;
  const char                 *strategy_name;
  const wm_bt_sweep_plan_t   *plan;
  const wm_bt_sweep_mode_t   *mode;       // NULL = legacy FULL
  const wm_backtest_params_t *base_params;

  // Window scope each worker iter passes into the iteration. Resolved
  // from `mode` once at sweep start; never written by workers.
  const wm_bt_window_t       *iter_windows;
  uint32_t                    iter_n_windows;

  // window_kind / n_windows per result row. The iteration's wallclock
  // counts every iter-side window the worker ran.
  const char                 *window_kind;
  uint32_t                    n_windows_per_iter;

  // WM-INSTR-1: the buy-and-hold growth over `iter_windows`, resolved
  // once at sweep start. It is a property of the tape, so every row
  // divides by the same number and no row needs an equity curve to be
  // scored in satoshis. bench_ok false = the tape could not price a
  // window; every row's sat score is then NOSCORE.
  double                      bench_ratio;
  bool                        bench_ok;

  // Shared outputs: workers write into out_results[iter] only, no
  // collisions.
  wm_bt_sweep_result_t       *results;
} wm_bt_pool_t;

static void
wm_bt_sweep_run_one(wm_bt_pool_t *pool, uint32_t iter,
    const uint32_t *indices)
{
  wm_bt_sweep_result_t *result = &pool->results[iter];
  wm_backtest_result_t  bt_result;
  char                  synth_id[WM_MARKET_ID_STR_SZ];
  // Wide enough for a whole KV key plus its message: a sweep error that
  // cannot name the key it failed on is not much of an error.
  char                  err[KV_KEY_SZ + 64];
  bool                  iter_ok;

  memset(result, 0, sizeof(*result));
  memcpy(result->indices, indices,
      sizeof(result->indices[0]) * pool->plan->n_axes);

  // Both scores start unavailable, so a row that returns on any of the
  // failure paths below carries "no answer" rather than a zero — and a
  // zero here would read as "matched the hold exactly", which is a real
  // and interesting result that this row did not earn.
  result->score     = WM_BT_RESULT_NOSCORE;
  result->sat_score = WM_BT_RESULT_NOSCORE;

  // Allocate the synthetic id BEFORE any KV writes so the writer
  // already has its addressable scope.
  wm_backtest_alloc_synthetic_id(synth_id, sizeof(synth_id));

  // Per-iter KV layer.
  err[0] = '\0';

  if(wm_bt_sweep_apply_iter_kv(synth_id, pool->strategy_name,
         pool->plan, indices, err, sizeof(err)) != SUCCESS)
  {
    strlcpy(result->err, err[0] != '\0' ? err : "kv apply failed",
        sizeof(result->err));
    wm_bt_sweep_drop_iter_kv(synth_id);
    return;
  }

  err[0] = '\0';
  iter_ok = wm_backtest_run_iteration_with_id(pool->st, pool->snap,
      pool->strategy_name, synth_id, pool->base_params,
      pool->iter_windows, pool->iter_n_windows,
      &bt_result, err, sizeof(err)) == SUCCESS;

  if(!iter_ok)
  {
    strlcpy(result->err, err[0] != '\0' ? err : "iteration failed",
        sizeof(result->err));
    wm_bt_sweep_drop_iter_kv(synth_id);
    return;
  }

  // Populate the row. WM-BT-1 retired DB persistence; disk persistence
  // lands in WM-BT-6. The run_id_db slot now carries the 1-based
  // iteration index so the renderer's downstream consumers (top-K
  // printer, list/show verbs in their post-BT-6 forms) keep a stable
  // identifier without round-tripping through a missing DB.
  result->ok            = true;
  result->trade         = bt_result.trade;
  result->wallclock_ms  = bt_result.wallclock_ms;
  result->bars_replayed = bt_result.bars_replayed;
  result->n_windows     = pool->n_windows_per_iter;
  result->score         = wm_bt_sweep_score_value(&bt_result.trade,
      pool->plan->score, pool->bench_ratio);
  result->run_id_db     = (int64_t)iter + 1;

  // WM-INSTR-1: the satoshi score rides every row whether or not it is
  // what the sweep ranked on, because it is the only score here that
  // answers the question the treasury asks.
  result->bench_ratio   = pool->bench_ratio;
  result->bench_ok      = pool->bench_ok;
  result->sat_score     = pool->bench_ok
      ? wm_bt_sat_score(&bt_result.trade, pool->bench_ratio)
      : WM_BT_RESULT_NOSCORE;
  result->final_mark_px = bt_result.final_mark_px;

  // WM-BT-8: transfer ownership of the deep fills buffer to the result
  // row. wm_bt_cmd_run's post-pass loop walks the table and frees each
  // row's fills before the table itself.
  result->fills         = bt_result.fills;
  result->n_fills       = bt_result.n_fills;

  // WM-RIGOR-4: MTM scalars ride every row; the equity series (non-NULL
  // only when the planner requested capture — single-config runs) moves
  // to the row with the same ownership story as `fills`.
  result->mtm_max_dd       = bt_result.mtm_max_dd;
  result->daily_sharpe_ann = bt_result.daily_sharpe_ann;
  result->mtm_days         = bt_result.mtm_days;
  result->equity           = bt_result.equity;
  result->n_equity         = bt_result.n_equity;

  wm_bt_sweep_drop_iter_kv(synth_id);
}

static void *
wm_bt_sweep_worker_main(void *arg)
{
  wm_bt_pool_t *pool = arg;

  // Drop the worker thread to the lowest scheduling priority so a
  // long sweep never starves IRC, marketwatch, the live engine, or
  // the OS. Linux interprets PRIO_PROCESS with `who=0` per-thread,
  // which is what we want (other threads in the daemon stay at
  // nice 0). Best-effort: ignore errors.
  (void)setpriority(PRIO_PROCESS, 0, WM_BT_WORKER_NICE);

  for(;;)
  {
    uint32_t iter = (uint32_t)atomic_fetch_add(&pool->next_iter, 1);
    uint32_t indices[WM_BT_SWEEP_MAX_PARAMS] = {0};

    if(iter >= pool->plan->total_iters)
      break;

    wm_bt_sweep_iter_indices(pool->plan, iter, indices);
    wm_bt_sweep_run_one(pool, iter, indices);
  }

  return(NULL);
}

bool
wm_bt_sweep_run(whenmoon_state_t *st,
    wm_backtest_snapshot_t *snap,
    const char *strategy_name,
    int32_t market_id_db,
    const wm_bt_sweep_plan_t *plan,
    const wm_bt_sweep_mode_t *mode,
    const wm_backtest_params_t *base_params,
    wm_bt_sweep_result_t *out_results,
    char *err, size_t err_cap)
{
  wm_bt_pool_t      pool;
  pthread_t        *threads;
  uint32_t          spawned = 0;
  uint32_t          i;
  bool              ok = SUCCESS;
  wm_bt_run_mode_t  mode_val = WM_BT_MODE_FULL;

  if(err != NULL && err_cap > 0)
    err[0] = '\0';

  if(st == NULL || snap == NULL || strategy_name == NULL ||
     plan == NULL || out_results == NULL || plan->total_iters == 0)
  {
    if(err != NULL)
      snprintf(err, err_cap, "bad sweep inputs");
    return(FAIL);
  }

  if(mode != NULL)
    mode_val = mode->mode;

  // Coordinate with /whenmoon backtest reload. Take the reload lock
  // briefly so reload cannot be mid-dlclose when we register
  // attachment-shaped KVs + start workers; bump the active counter
  // before releasing so reload's wait-for-zero loop sees us.
  pthread_mutex_lock(&g_bt_reload_lock);
  wm_bt_sweep_active_inc();
  pthread_mutex_unlock(&g_bt_reload_lock);

  // market_id_db was used by the DB-persistence path WM-BT-1 ripped.
  // WM-BT-6 will drop the parameter from the public ABI; for now keep
  // the call sites intact and silence the unused argument.
  (void)market_id_db;

  memset(&pool, 0, sizeof(pool));
  atomic_init(&pool.next_iter, 0);
  pool.st            = st;
  pool.snap          = snap;
  pool.strategy_name = strategy_name;
  pool.plan          = plan;
  pool.mode          = mode;
  pool.base_params   = base_params;
  pool.results       = out_results;

  // Resolve the per-iteration window scope + the persisted
  // window_kind / n_windows once. Workers see read-only fields.
  switch(mode_val)
  {
    case WM_BT_MODE_WALK_FORWARD:
      if(mode == NULL || mode->walk.n == 0)
      {
        wm_bt_sweep_active_dec();

        if(err != NULL)
          snprintf(err, err_cap,
              "walk-forward mode requires at least one window");
        return(FAIL);
      }
      pool.iter_windows       = mode->walk.windows;
      pool.iter_n_windows     = mode->walk.n;
      pool.window_kind        = "walk";
      pool.n_windows_per_iter = mode->walk.n;
      break;

    case WM_BT_MODE_OOS:
      if(mode == NULL || mode->oos_head.end_ts_ms <= mode->oos_head.start_ts_ms)
      {
        wm_bt_sweep_active_dec();

        if(err != NULL)
          snprintf(err, err_cap,
              "oos mode requires a non-empty head window");
        return(FAIL);
      }
      pool.iter_windows       = &mode->oos_head;
      pool.iter_n_windows     = 1;
      pool.window_kind        = "oos";
      pool.n_windows_per_iter = 1;
      break;

    case WM_BT_MODE_FULL:
    default:
      pool.iter_windows       = NULL;
      pool.iter_n_windows     = 0;
      pool.window_kind        = "full";
      pool.n_windows_per_iter = 1;
      break;
  }

  // WM-INSTR-1: price the hold once. Every iteration walks the same
  // tape over the same windows, so the benchmark cannot vary by
  // configuration — and pricing it here rather than per row is what
  // lets a whole sweep be ranked in satoshis without retaining one
  // equity curve per iteration, which is the reason it could not be
  // before. A tape too thin to price leaves bench_ok false and every
  // row's sat score NOSCORE; the sweep still runs on its own metric.
  pool.bench_ok = wm_bt_bench_ratio(snap, pool.iter_windows,
      pool.iter_n_windows, &pool.bench_ratio) == SUCCESS;

  if(!pool.bench_ok)
    clam(CLAM_WARN, WM_SWEEP_CTX,
        "no buy-and-hold benchmark over the %s window set:"
        " satoshi scores unavailable for this sweep",
        pool.window_kind);

  threads = mem_alloc("whenmoon.sweep", "threads",
      sizeof(*threads) * plan->workers);

  for(i = 0; i < plan->workers; i++)
  {
    if(pthread_create(&threads[i], NULL,
           wm_bt_sweep_worker_main, &pool) != 0)
    {
      ok = FAIL;
      break;
    }

    spawned++;
  }

  if(spawned == 0)
  {
    wm_bt_sweep_active_dec();
    mem_free(threads);

    if(err != NULL)
      snprintf(err, err_cap, "could not spawn any worker thread");
    return(FAIL);
  }

  for(i = 0; i < spawned; i++)
    pthread_join(threads[i], NULL);

  wm_bt_sweep_active_dec();
  mem_free(threads);

  if(ok != SUCCESS && err != NULL && err[0] == '\0')
    snprintf(err, err_cap,
        "spawned only %u of %u workers; results may be partial",
        spawned, plan->workers);

  return(ok);
}

// ----------------------------------------------------------------------- //
// Render top-K                                                            //
// ----------------------------------------------------------------------- //
//
// Three-stage split (WM-BT-7): compute returns sorted top-K indices;
// to_ctx + to_file render that slice with / without ANSI colors. The
// legacy single-call wrapper `wm_bt_sweep_render_topk` composes
// compute + to_ctx for the cmd_reply immediate-feedback path.

typedef struct
{
  double    score;
  uint64_t  wallclock_ms;
  uint32_t  idx;
} wm_bt_topk_entry_t;

static int
wm_bt_topk_compare_desc(const void *a, const void *b)
{
  const wm_bt_topk_entry_t *ea = a;
  const wm_bt_topk_entry_t *eb = b;

  // Failed iterations sink (score = NOSCORE = -DBL_MAX).
  if(ea->score > eb->score) return(-1);
  if(ea->score < eb->score) return( 1);

  // Tie-break on wallclock_ms ascending (faster wins) so the rendered
  // order is deterministic across runs.
  if(ea->wallclock_ms < eb->wallclock_ms) return(-1);
  if(ea->wallclock_ms > eb->wallclock_ms) return( 1);

  return(0);
}

uint32_t
wm_bt_topk_compute(const wm_bt_sweep_result_t *results,
    uint32_t n_results, uint32_t top_n, uint32_t *out_indices)
{
  wm_bt_topk_entry_t *tmp;
  uint32_t            i;
  uint32_t            k;

  if(results == NULL || out_indices == NULL ||
     n_results == 0 || top_n == 0)
    return(0);

  tmp = mem_alloc("whenmoon.sweep", "topk_entries",
      sizeof(*tmp) * (size_t)n_results);

  for(i = 0; i < n_results; i++)
  {
    tmp[i].score        = results[i].score;
    tmp[i].wallclock_ms = results[i].wallclock_ms;
    tmp[i].idx          = i;
  }

  qsort(tmp, n_results, sizeof(*tmp), wm_bt_topk_compare_desc);

  k = top_n > n_results ? n_results : top_n;

  for(i = 0; i < k; i++)
    out_indices[i] = tmp[i].idx;

  mem_free(tmp);
  return(k);
}

// Render axis name=value pairs for one row into `buf` (NUL-terminated,
// truncates on overflow). Shared by every renderer (ctx, file, md).
static void
wm_bt_topk_render_params(const wm_bt_sweep_plan_t *plan,
    const wm_bt_sweep_result_t *r, char *buf, size_t cap)
{
  size_t   off = 0;
  uint32_t a;
  int      w;

  if(buf == NULL || cap == 0)
    return;

  buf[0] = '\0';

  for(a = 0; a < plan->n_axes && off + 1 < cap; a++)
  {
    const wm_bt_sweep_axis_t *axis = &plan->axes[a];
    double                    v    = axis->values[r->indices[a]];

    if(axis->type == WM_PARAM_DOUBLE)
      w = snprintf(buf + off, cap - off,
          "%s%s=%.6g", a == 0 ? "" : " ", axis->name, v);
    else
      w = snprintf(buf + off, cap - off,
          "%s%s=%" PRId64,
          a == 0 ? "" : " ", axis->name, (int64_t)llround(v));

    if(w < 0)
      break;

    off += (size_t)w;
  }
}

// Render the header line into `out`. `with_color` toggles the
// CLR_BOLD/CLR_RESET wrapping so file streams stay ANSI-free.
static void
wm_bt_topk_render_header(const wm_bt_sweep_plan_t *plan,
    uint32_t top_k, uint32_t n_total, uint32_t n_ok,
    bool is_oos, bool with_color, char *out, size_t cap)
{
  if(out == NULL || cap == 0)
    return;

  if(with_color)
    snprintf(out, cap,
        CLR_BOLD "top %u of %u (score=%s, ok=%u%s)" CLR_RESET,
        top_k, n_total, wm_bt_sweep_score_name(plan->score), n_ok,
        is_oos ? ", oos validated" : "");
  else
    snprintf(out, cap,
        "top %u of %u (score=%s, ok=%u%s)",
        top_k, n_total, wm_bt_sweep_score_name(plan->score), n_ok,
        is_oos ? ", oos validated" : "");
}

// Render one row into `out`. Format is fixed across ctx/file; the
// callers differ only in how they emit it.
static void
wm_bt_topk_render_row(const wm_bt_sweep_plan_t *plan,
    const wm_bt_sweep_result_t *r, uint32_t rank, bool is_oos,
    char *out, size_t cap)
{
  char param_buf[160];

  if(out == NULL || cap == 0)
    return;

  wm_bt_topk_render_params(plan, r, param_buf, sizeof(param_buf));

  if(!r->ok)
  {
    snprintf(out, cap, "  #%-3u %s  FAIL: %.120s",
        rank, param_buf, r->err);
    return;
  }

  {
    const wm_market_stats_t *st_paper =
        &r->trade.stats[WM_MARKET_MODE_PAPER];
    uint32_t                  n_fills =
        (uint32_t)st_paper->lifetime_fills_count;
    double                    equity  = wm_bt_compute_equity(&r->trade);

    if(is_oos && r->have_oos)
    {
      // Head + OOS row format. The OOS score uses the same metric
      // as the head score so the in-sample / out-of-sample gap is
      // legible at a glance.
      snprintf(out, cap,
          "  #%-3u %s  head_%s=%+.4f oos_%s=%+.4f"
          " fills=%-3u/%-3u equity=%.2f"
          " ms=%-5" PRIu64 "%s%" PRId64,
          rank, param_buf,
          wm_bt_sweep_score_name(plan->score), r->score,
          wm_bt_sweep_score_name(plan->score), r->oos_score,
          n_fills, r->oos_n_trades,
          equity, r->wallclock_ms,
          r->run_id_db > 0 ? " run=" : "",
          r->run_id_db > 0 ? r->run_id_db : (int64_t)0);
      return;
    }

    if(is_oos)
    {
      // Top-K row whose OOS pass failed to run (e.g. snapshot has
      // no bars in the tail). Show the head score with an OOS
      // diagnostic blob.
      snprintf(out, cap,
          "  #%-3u %s  head_%s=%+.4f oos=FAIL: %.40s"
          " fills=%-3u equity=%.2f ms=%-5" PRIu64 "%s%" PRId64,
          rank, param_buf,
          wm_bt_sweep_score_name(plan->score), r->score,
          r->oos_err[0] != '\0' ? r->oos_err : "n/a",
          n_fills, equity,
          r->wallclock_ms,
          r->run_id_db > 0 ? " run=" : "",
          r->run_id_db > 0 ? r->run_id_db : (int64_t)0);
      return;
    }

    snprintf(out, cap,
        "  #%-3u %s  %s=%+.4f"
        " realized=%+.4f fills=%-3u equity=%.2f"
        " ms=%-5" PRIu64 "%s%" PRId64,
        rank, param_buf,
        wm_bt_sweep_score_name(plan->score), r->score,
        st_paper->realized_pnl_lifetime, n_fills,
        equity, r->wallclock_ms,
        r->run_id_db > 0 ? " run=" : "",
        r->run_id_db > 0 ? r->run_id_db : (int64_t)0);
  }
}

void
wm_bt_topk_to_ctx(const cmd_ctx_t *ctx,
    const wm_bt_sweep_plan_t *plan,
    const wm_bt_sweep_mode_t *mode,
    const wm_bt_sweep_result_t *results,
    const uint32_t *indices, uint32_t top_k,
    uint32_t n_total, uint32_t n_ok)
{
  char     line[320];
  uint32_t i;
  bool     is_oos;

  if(ctx == NULL || plan == NULL || results == NULL || indices == NULL)
    return;

  is_oos = (mode != NULL && mode->mode == WM_BT_MODE_OOS);

  wm_bt_topk_render_header(plan, top_k, n_total, n_ok, is_oos,
      /*with_color=*/true, line, sizeof(line));
  cmd_reply(ctx, line);

  for(i = 0; i < top_k; i++)
  {
    wm_bt_topk_render_row(plan, &results[indices[i]],
        i + 1, is_oos, line, sizeof(line));
    cmd_reply(ctx, line);
  }
}

bool
wm_bt_topk_to_file(FILE *fp,
    const wm_bt_sweep_plan_t *plan,
    const wm_bt_sweep_mode_t *mode,
    const wm_bt_sweep_result_t *results,
    const uint32_t *indices, uint32_t top_k,
    uint32_t n_total, uint32_t n_ok)
{
  char     line[320];
  uint32_t i;
  bool     is_oos;

  if(fp == NULL || plan == NULL || results == NULL || indices == NULL)
    return(FAIL);

  is_oos = (mode != NULL && mode->mode == WM_BT_MODE_OOS);

  wm_bt_topk_render_header(plan, top_k, n_total, n_ok, is_oos,
      /*with_color=*/false, line, sizeof(line));

  if(fprintf(fp, "%s\n", line) < 0)
    return(FAIL);

  for(i = 0; i < top_k; i++)
  {
    wm_bt_topk_render_row(plan, &results[indices[i]],
        i + 1, is_oos, line, sizeof(line));

    if(fprintf(fp, "%s\n", line) < 0)
      return(FAIL);
  }

  return(SUCCESS);
}

void
wm_bt_sweep_render_topk(const cmd_ctx_t *ctx,
    const wm_bt_sweep_plan_t *plan,
    const wm_bt_sweep_mode_t *mode,
    const wm_bt_sweep_result_t *results, uint32_t n)
{
  uint32_t *indices;
  uint32_t  top_k;
  uint32_t  n_ok = 0;
  uint32_t  i;

  if(ctx == NULL || plan == NULL || results == NULL || n == 0)
    return;

  for(i = 0; i < n; i++)
    if(results[i].ok)
      n_ok++;

  indices = mem_alloc("whenmoon.sweep", "topk_indices",
      sizeof(*indices) * (size_t)n);

  top_k = wm_bt_topk_compute(results, n, plan->top_k, indices);
  wm_bt_topk_to_ctx(ctx, plan, mode, results, indices, top_k, n, n_ok);

  mem_free(indices);
}

// ----------------------------------------------------------------------- //
// OOS validation post-pass (WM-LT-7)                                      //
// ----------------------------------------------------------------------- //
//
// After the head sweep finishes, pick the top-K results (sorted by
// score), run a single iteration on the OOS tail for each, and stamp
// the OOS columns on the corresponding result row in memory. The
// validation iteration uses the same param vector (same KV slot path
// derived from a fresh synth_id) and the same private-registry
// pattern as the head sweep — no contention with anything else.

bool
wm_bt_sweep_run_oos_validation(whenmoon_state_t *st,
    wm_backtest_snapshot_t *snap,
    const char *strategy_name,
    int32_t market_id_db,
    const wm_bt_sweep_plan_t *plan,
    const wm_bt_window_t *oos_tail,
    const wm_backtest_params_t *base_params,
    wm_bt_sweep_result_t *results,
    char *err, size_t err_cap)
{
  uint32_t             *top_idx = NULL;
  double               *top_score = NULL;
  uint32_t              top_k;
  uint32_t              i;
  uint32_t              j;
  uint32_t              n;
  uint32_t              n_validated = 0;
  wm_backtest_params_t  oos_params;
  double                tail_ratio  = 0.0;

  (void)market_id_db;

  if(err != NULL && err_cap > 0)
    err[0] = '\0';

  if(st == NULL || snap == NULL || strategy_name == NULL ||
     plan == NULL || oos_tail == NULL || results == NULL)
  {
    if(err != NULL)
      snprintf(err, err_cap, "bad oos validation inputs");
    return(FAIL);
  }

  // WM-RIGOR-4: validation iterations run purely for scoring — never
  // capture the equity series a single-config run may have requested.
  // NULL base params stay legal (= no overrides), as everywhere else.
  memset(&oos_params, 0, sizeof(oos_params));

  if(base_params != NULL)
    oos_params = *base_params;

  oos_params.want_equity_series = false;

  if(oos_tail->end_ts_ms <= oos_tail->start_ts_ms)
  {
    if(err != NULL)
      snprintf(err, err_cap, "oos tail empty");
    return(FAIL);
  }

  // WM-INSTR-1: the tail is a DIFFERENT window from the head sweep, so
  // it owes its own hold ratio — scoring an out-of-sample book against
  // the in-sample benchmark is the mistake this argument exists to make
  // unavailable. 0 on failure, which the selector answers as NOSCORE.
  if(wm_bt_bench_ratio(snap, oos_tail, 1, &tail_ratio) != SUCCESS)
    tail_ratio = 0.0;

  n     = plan->total_iters;
  top_k = plan->top_k > n ? n : plan->top_k;

  if(top_k == 0)
  {
    if(err != NULL)
      snprintf(err, err_cap, "top_k = 0; nothing to validate");
    return(FAIL);
  }

  top_idx   = mem_alloc("whenmoon.sweep", "oos_top_idx",
      sizeof(*top_idx)   * (size_t)top_k);
  top_score = mem_alloc("whenmoon.sweep", "oos_top_score",
      sizeof(*top_score) * (size_t)top_k);

  for(i = 0; i < top_k; i++)
  {
    top_idx[i]   = UINT32_MAX;
    top_score[i] = -DBL_MAX;
  }

  // Insertion-sort top-K — O(N*K) is fine at this scale (N ≤ 1<<20,
  // K ≤ 64), and we want stable behaviour with the renderer's
  // qsort comparator (score desc, wallclock asc on tie).
  for(i = 0; i < n; i++)
  {
    if(!results[i].ok || results[i].score <= -DBL_MAX)
      continue;

    for(j = 0; j < top_k; j++)
    {
      if(top_idx[j] == UINT32_MAX || results[i].score > top_score[j])
      {
        // Shift down + insert.
        uint32_t k_;
        for(k_ = top_k - 1; k_ > j; k_--)
        {
          top_idx[k_]   = top_idx[k_ - 1];
          top_score[k_] = top_score[k_ - 1];
        }
        top_idx[j]   = i;
        top_score[j] = results[i].score;
        break;
      }
    }
  }

  // Validate each top-K against the OOS tail. Each iteration creates
  // its own per-iteration synthetic market inside
  // wm_backtest_run_iteration_with_id; the synth_id is fresh per
  // validation so per-iter KV slots don't collide with the head
  // sweep's.
  for(i = 0; i < top_k; i++)
  {
    uint32_t              src_iter;
    uint32_t              indices[WM_BT_SWEEP_MAX_PARAMS] = {0};
    char                  synth_id[WM_MARKET_ID_STR_SZ];
    wm_backtest_result_t  bt_result;
    char                  iter_err[KV_KEY_SZ + 64];
    bool                  iter_ok;

    if(top_idx[i] == UINT32_MAX)
      continue;

    src_iter = top_idx[i];

    wm_bt_sweep_iter_indices(plan, src_iter, indices);

    wm_backtest_alloc_synthetic_id(synth_id, sizeof(synth_id));

    iter_err[0] = '\0';

    if(wm_bt_sweep_apply_iter_kv(synth_id, strategy_name, plan,
           indices, iter_err, sizeof(iter_err)) != SUCCESS)
    {
      strlcpy(results[src_iter].oos_err,
          iter_err[0] != '\0' ? iter_err : "kv apply failed",
          sizeof(results[src_iter].oos_err));
      wm_bt_sweep_drop_iter_kv(synth_id);
      continue;
    }

    iter_err[0] = '\0';
    iter_ok = wm_backtest_run_iteration_with_id(st, snap,
        strategy_name, synth_id, &oos_params,
        oos_tail, 1, &bt_result, iter_err, sizeof(iter_err))
        == SUCCESS;

    wm_bt_sweep_drop_iter_kv(synth_id);

    if(!iter_ok)
    {
      strlcpy(results[src_iter].oos_err,
          iter_err[0] != '\0' ? iter_err : "oos iter failed",
          sizeof(results[src_iter].oos_err));
      continue;
    }

    {
      const wm_market_stats_t *st_paper =
          &bt_result.trade.stats[WM_MARKET_MODE_PAPER];

      results[src_iter].have_oos     = true;
      results[src_iter].oos_score    =
          wm_bt_sweep_score_value(&bt_result.trade, plan->score,
              tail_ratio);
      results[src_iter].oos_realized = st_paper->realized_pnl_lifetime;
      results[src_iter].oos_n_trades =
          (uint32_t)st_paper->lifetime_fills_count;
    }

    // WM-BT-8: OOS validation runs a second iteration purely for
    // scoring; we don't chart the OOS-tail trades (the head sweep's
    // top-K charts already cover the visualization story). Free the
    // buffer the iteration captured.
    if(bt_result.fills != NULL)
    {
      mem_free(bt_result.fills);
      bt_result.fills   = NULL;
      bt_result.n_fills = 0;
    }

    n_validated++;
  }

  mem_free(top_idx);
  mem_free(top_score);

  if(n_validated == 0)
  {
    if(err != NULL)
      snprintf(err, err_cap,
          "oos validation: no eligible top-K rows could complete");
    return(FAIL);
  }

  return(SUCCESS);
}

// ----------------------------------------------------------------------- //
// WM-BT-WF-PERFOLD-1 — per-test-window (fold) breakdown                   //
// ----------------------------------------------------------------------- //
//
// Measure each walk-forward test window INDEPENDENTLY for the top-K rows,
// so per-fold PnL is non-compounding (each fold runs on its own book from
// starting_cash, warmed by the full pre-window history). Mirrors the
// OOS-validation post-pass: same top-K selection, same per-iteration
// synth-id + KV apply/drop discipline, single-threaded. The aggregate
// back-to-back result row (`.trade`) is left untouched.

// Run every window in `walk` as an independent single-window iteration for
// one result row and fill `row->folds`.
static void
wm_bt_perfold_one_row(whenmoon_state_t *st, wm_backtest_snapshot_t *snap,
    const char *strategy_name, const wm_bt_sweep_plan_t *plan,
    const wm_bt_window_set_t *walk,
    const wm_backtest_params_t *base_params, uint32_t src_iter,
    wm_bt_sweep_result_t *row)
{
  wm_bt_fold_metric_t  *folds;
  uint32_t              indices[WM_BT_SWEEP_MAX_PARAMS] = {0};
  uint32_t              w;
  wm_backtest_params_t  fold_params = {0};

  // WM-RIGOR-4: fold iterations need only the MTM scalars — never the
  // equity series a single-config run's base params may have requested.
  // NULL base params stay legal (= no overrides), as everywhere else.
  if(base_params != NULL)
    fold_params = *base_params;

  fold_params.want_equity_series = false;

  folds = mem_alloc("whenmoon.sweep", "wf_folds",
      sizeof(*folds) * (size_t)walk->n);

  memset(folds, 0, sizeof(*folds) * (size_t)walk->n);

  wm_bt_sweep_iter_indices(plan, src_iter, indices);

  for(w = 0; w < walk->n; w++)
  {
    const wm_bt_window_t *win = &walk->windows[w];
    char                  synth_id[WM_MARKET_ID_STR_SZ];
    wm_backtest_result_t  bt_result;
    char                  iter_err[KV_KEY_SZ + 64];
    bool                  iter_ok;

    folds[w].start_ts_ms = win->start_ts_ms;
    folds[w].end_ts_ms   = win->end_ts_ms;
    folds[w].ok          = false;
    folds[w].sat_score   = WM_BT_RESULT_NOSCORE;

    // WM-RIGOR-2: the fold's buy-and-hold benchmark is independent of
    // the iteration outcome — compute it up front so even a failed
    // fold run carries the reference return.
    folds[w].bench_ok = wm_bt_bench_return(snap, win,
        &folds[w].bench_return) == SUCCESS;

    wm_backtest_alloc_synthetic_id(synth_id, sizeof(synth_id));

    iter_err[0] = '\0';

    if(wm_bt_sweep_apply_iter_kv(synth_id, strategy_name, plan,
           indices, iter_err, sizeof(iter_err)) != SUCCESS)
    {
      wm_bt_sweep_drop_iter_kv(synth_id);
      continue;
    }

    memset(&bt_result, 0, sizeof(bt_result));
    iter_err[0] = '\0';

    // Single-window scope: on_bar fires only inside `win`, but the cursor
    // still walks the whole snapshot so indicators are warmed by the
    // pre-window history (see wm_backtest_run_iteration_with_id doc).
    iter_ok = wm_backtest_run_iteration_with_id(st, snap,
        strategy_name, synth_id, &fold_params,
        win, 1, &bt_result, iter_err, sizeof(iter_err)) == SUCCESS;

    wm_bt_sweep_drop_iter_kv(synth_id);

    if(iter_ok)
    {
      const wm_market_stats_t *sp =
          &bt_result.trade.stats[WM_MARKET_MODE_PAPER];

      folds[w].realized_pnl = sp->realized_pnl_lifetime;
      folds[w].return_frac  = (sp->starting_cash > 0.0)
          ? sp->realized_pnl_lifetime / sp->starting_cash
          : 0.0;
      folds[w].final_equity = wm_bt_compute_equity(&bt_result.trade);
      folds[w].n_trades     = sp->n_wins + sp->n_losses;
      folds[w].ok           = true;

      // WM-RIGOR-4: the fold's true MTM drawdown + daily Sharpe over
      // its in-window 1d closes (the single-window run marks only
      // inside `win`, so these are per-fold readings by construction).
      folds[w].mtm_max_dd       = bt_result.mtm_max_dd;
      folds[w].daily_sharpe_ann = bt_result.daily_sharpe_ann;

      // WM-INSTR-1: each fold is its own book over its own window, so
      // it divides by its own hold — the one place a per-fold satoshi
      // score can be had honestly.
      if(folds[w].bench_ok)
        folds[w].sat_score = wm_bt_sat_score(&bt_result.trade,
            1.0 + folds[w].bench_return);
    }

    // Per-fold charts are not needed; free the captured fills buffer.
    if(bt_result.fills != NULL)
    {
      mem_free(bt_result.fills);
      bt_result.fills   = NULL;
      bt_result.n_fills = 0;
    }
  }

  row->folds   = folds;
  row->n_folds = walk->n;
}

bool
wm_bt_sweep_run_walk_perfold(whenmoon_state_t *st,
    wm_backtest_snapshot_t *snap,
    const char *strategy_name,
    const wm_bt_sweep_plan_t *plan,
    const wm_bt_window_set_t *walk,
    const wm_backtest_params_t *base_params,
    wm_bt_sweep_result_t *results,
    char *err, size_t err_cap)
{
  uint32_t *top_idx = NULL;
  uint32_t  top_k;
  uint32_t  i;
  uint32_t  n_done = 0;

  if(err != NULL && err_cap > 0)
    err[0] = '\0';

  if(st == NULL || snap == NULL || strategy_name == NULL ||
     plan == NULL || walk == NULL || results == NULL)
  {
    if(err != NULL)
      snprintf(err, err_cap, "bad walk-perfold inputs");
    return(FAIL);
  }

  if(walk->n == 0)
  {
    if(err != NULL)
      snprintf(err, err_cap, "walk-perfold: no test windows");
    return(FAIL);
  }

  top_idx = mem_alloc("whenmoon.sweep", "wf_top_idx",
      sizeof(*top_idx) * (size_t)plan->total_iters);

  // Reuse the shared top-K selector (score desc). For the single-config
  // competition run total_iters == 1 ⇒ top_k == 1 ⇒ the lone row.
  // --perfold-top widens (or narrows) the fold breakdown independently
  // of the display/OOS top-K; 0 = follow top_k (WM-RIGOR-3).
  top_k = wm_bt_topk_compute(results, plan->total_iters,
      plan->perfold_top_k > 0 ? plan->perfold_top_k : plan->top_k,
      top_idx);

  for(i = 0; i < top_k; i++)
  {
    uint32_t src = top_idx[i];

    if(src >= plan->total_iters || !results[src].ok)
      continue;

    wm_bt_perfold_one_row(st, snap, strategy_name, plan, walk,
        base_params, src, &results[src]);
    n_done++;
  }

  mem_free(top_idx);

  if(n_done == 0)
  {
    if(err != NULL)
      snprintf(err, err_cap,
          "walk-perfold: no eligible top-K rows could complete");
    return(FAIL);
  }

  return(SUCCESS);
}

// ----------------------------------------------------------------------- //
// Reload gating                                                           //
// ----------------------------------------------------------------------- //

void
wm_bt_sweep_active_inc(void)
{
  atomic_fetch_add(&g_bt_active_sweeps, 1);
}

void
wm_bt_sweep_active_dec(void)
{
  atomic_fetch_sub(&g_bt_active_sweeps, 1);
}

uint32_t
wm_bt_sweep_active_count(void)
{
  return((uint32_t)atomic_load(&g_bt_active_sweeps));
}

bool
wm_bt_sweep_reload_strategy(whenmoon_state_t *st,
    const char *strategy_name, bool wait, bool *out_busy,
    uint32_t *out_n_detached, uint32_t *out_n_reattached,
    char *err, size_t err_cap)
{
  bool ok;
  time_t   t_last_log;
  uint32_t active;

  if(out_busy != NULL)
    *out_busy = false;

  if(out_n_detached != NULL)
    *out_n_detached = 0;

  if(out_n_reattached != NULL)
    *out_n_reattached = 0;

  if(err != NULL && err_cap > 0)
    err[0] = '\0';

  if(st == NULL || strategy_name == NULL)
  {
    if(err != NULL)
      snprintf(err, err_cap, "bad reload inputs");
    return(FAIL);
  }

  pthread_mutex_lock(&g_bt_reload_lock);

  // With `wait`, wait for in-flight sweeps to drain. A long sweep is
  // the operator's call to make — we don't cancel it. Periodic
  // CLAM_INFO tells the operator why reload is paused.
  t_last_log = 0;
  for(;;)
  {
    active = (uint32_t)atomic_load(&g_bt_active_sweeps);

    if(active == 0)
      break;

    // Refuse under the lock that sweep entry takes to bump the count:
    // the test and the reload below share one critical section, so a
    // sweep cannot start between them.
    if(!wait)
    {
      pthread_mutex_unlock(&g_bt_reload_lock);

      if(out_busy != NULL)
        *out_busy = true;

      if(err != NULL)
        snprintf(err, err_cap, "%u backtest sweep(s) running", active);
      return(FAIL);
    }

    {
      time_t now = time(NULL);

      if(now - t_last_log >= WM_BT_RELOAD_WAIT_LOG_SEC)
      {
        clam(CLAM_INFO, WM_SWEEP_CTX,
            "reload waiting on %u active sweep(s)", active);
        t_last_log = now;
      }
    }

    {
      struct timespec ts = { .tv_sec = 0, .tv_nsec = 100 * 1000 * 1000 };

      nanosleep(&ts, NULL);
    }
  }

  ok = wm_strategy_reload(st, strategy_name, out_n_detached,
      out_n_reattached, err, err_cap) == SUCCESS;

  pthread_mutex_unlock(&g_bt_reload_lock);

  return(ok ? SUCCESS : FAIL);
}
