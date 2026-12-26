// botmanager — MIT
// LLM registry admin commands: /llm (add/del service|model, service
// refresh, probe, test). The /show llm surfaces live in llm_show.c.

#include "llm_priv.h"

#include "cmd.h"
#include "colors.h"
#include "db.h"
#include "display.h"
#include "json.h"
#include "method.h"
#include "namespace.h"
#include "util.h"

#include <json-c/json.h>

#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// Commands: /llm *; registration of /show llm *

// The canonical wire id for a model, given whatever an operator typed or a
// provider listed.
//
// Google namespaces its /models listing — "models/gemini-3.5-flash" — but
// the id itself is the bare tail. Both forms reach chat completions, so the
// prefix looks harmless right up until someone registers an image model
// with it: /images/generations accepts ONLY the bare form and answers the
// other with a 404 that blames the model for not existing. Worse, the
// listing is what the registration warning checks against, so the prefixed
// id — the broken one — is the form that registers quietly.
//
// Canonicalising on the way in, into the cache and into a registration,
// means every kind gets an id that works, `show llm models` reads
// uniformly, and the cached listing is something an operator can paste
// straight into `llm add model`.
//
// The test is the exact literal prefix, so a provider whose ids genuinely
// contain a slash (vLLM's "nvidia/Gemma-4-31B-IT-NVFP4") is untouched.
const char *
llm_model_id_canon(const char *model_id)
{
  static const char prefix[] = "models/";

  if(model_id != NULL && strncmp(model_id, prefix, sizeof(prefix) - 1) == 0)
    return(model_id + sizeof(prefix) - 1);

  return(model_id);
}

// -----------------------------------------------------------------------
// Service /models cache refresh
//
// A service's /models list is fetched asynchronously and cached in the
// llm_service_models table so `show llm service <name> models` is a fast
// DB read. Fired on `llm add service`, `llm service <name> refresh`, and
// once per service at startup (llm_services_refresh_all). No auth header
// is attached — a service whose /models needs a key simply caches nothing
// and models are added by hand (the add path warns, never blocks).
// -----------------------------------------------------------------------

typedef struct
{
  char name[LLM_MODEL_NAME_SZ];
} llm_refresh_ctx_t;

// One /models item, converted. Every field but the id is optional, and each
// is either a rendering the database will take as-is or "".
typedef struct
{
  char model_id[LLM_MODEL_ID_SZ];
  char ctx[24];                 // decimal tokens
  char output[24];              // decimal tokens
  char created[11];             // YYYY-MM-DD
  char retires[11];             // YYYY-MM-DD
} llm_listing_t;

// A positive integer field, rendered in decimal; false when absent or not
// positive. Bounded at INT32_MAX because the column is an INTEGER.
static bool
llm_listing_int(struct json_object *obj, const char *key, char *out,
    size_t cap)
{
  int64_t v = 0;

  if(obj == NULL || !json_get_int64(obj, key, &v) || v <= 0 || v > INT32_MAX)
    return(false);

  snprintf(out, cap, "%" PRId64, v);
  return(true);
}

// True when `s` opens with YYYY-MM-DD, digits where digits belong. The
// loop stops at the first mismatch, so a shorter string's NUL fails it
// before anything past it is read.
static bool
llm_listing_ymd(const char *s)
{
  for(int i = 0; i < 10; i++)
    if((i == 4 || i == 7) ? s[i] != '-' : (s[i] < '0' || s[i] > '9'))
      return(false);

  return(true);
}

// A date field, as either a Unix time or an ISO-8601 string. Only the
// leading YYYY-MM-DD of a string is kept, and only if it is digits where
// digits belong — anything else is "not published" rather than a value
// handed to the database to refuse.
static bool
llm_listing_date(struct json_object *obj, const char *key, char *out,
    size_t cap)
{
  char      s[32];
  int64_t   epoch = 0;
  struct tm tm;
  time_t    t;

  // json-c renders a number as a string on request, so a Unix time reads
  // here too; it simply fails the shape test and falls to the integer path.
  if(json_get_str(obj, key, s, sizeof s) && llm_listing_ymd(s))
  {
    s[10] = '\0';
    strlcpy(out, s, cap);
    return(true);
  }

  if(!json_get_int64(obj, key, &epoch) || epoch <= 0)
    return(false);

  t = (time_t)epoch;

  if(gmtime_r(&t, &tm) == NULL)
    return(false);

  return(strftime(out, cap, "%Y-%m-%d", &tm) == 10);
}

// The listing fields every provider spells its own way:
//   context  vLLM max_model_len · Anthropic max_input_tokens ·
//            xAI context_length · llama.cpp meta.n_ctx
//   output   Anthropic max_tokens
//   created  OpenAI/xAI/llama.cpp `created` (Unix) · Anthropic created_at
//   retires  OpenAI shutdown_date · Anthropic retires_at
// ⚠ llama.cpp's `created` is when the server started, not when the model
// was made; it is what that server publishes.
static bool
llm_listing_parse(struct json_object *item, llm_listing_t *l)
{
  char raw[LLM_MODEL_ID_SZ];

  memset(l, 0, sizeof(*l));

  if(!json_get_str(item, "id", raw, sizeof raw) || raw[0] == '\0')
    return(false);

  strlcpy(l->model_id, llm_model_id_canon(raw), sizeof l->model_id);

  if(!llm_listing_int(item, "max_model_len", l->ctx, sizeof l->ctx)
      && !llm_listing_int(item, "max_input_tokens", l->ctx, sizeof l->ctx)
      && !llm_listing_int(item, "context_length", l->ctx, sizeof l->ctx))
    llm_listing_int(json_get_obj(item, "meta"), "n_ctx", l->ctx,
        sizeof l->ctx);

  llm_listing_int(item, "max_tokens", l->output, sizeof l->output);

  if(!llm_listing_date(item, "created", l->created, sizeof l->created))
    llm_listing_date(item, "created_at", l->created, sizeof l->created);

  if(!llm_listing_date(item, "shutdown_date", l->retires,
      sizeof l->retires))
    llm_listing_date(item, "retires_at", l->retires, sizeof l->retires);

  return(true);
}

// Replace the cached model list for one service from a /models JSON body:
// clear the service's rows, then upsert one per data[] item (id + optional
// max_model_len), and stamp llm_services.refreshed. Returns the number of
// models cached, or -1 on a DB error.
static int
llm_service_models_store(const char *service, struct json_object *root)
{
  struct json_object *data;
  char        *e_svc;
  db_result_t *res;
  char         sql[512];
  int          n;
  int          stored = 0;

  data = json_get_array(root, "data");
  if(data == NULL)
    return(0);

  n     = (int)json_object_array_length(data);
  e_svc = db_escape(service);

  // db_escape returns NULL when the pool has no connection to escape
  // against — the query would fail anyway, and mem_free aborts on NULL.
  if(e_svc == NULL)
  {
    clam(CLAM_WARN, "llm", "refresh %s: database unavailable", service);
    return(-1);
  }

  snprintf(sql, sizeof(sql),
      "DELETE FROM llm_service_models WHERE service_name='%s'", e_svc);
  res = db_result_alloc();

  if(db_query(sql, res) != SUCCESS || !res->ok)
  {
    clam(CLAM_WARN, "llm", "refresh %s: cache clear failed: %s",
        service, res->error);
    db_result_free(res);
    mem_free(e_svc);
    return(-1);
  }

  db_result_free(res);

  for(int i = 0; i < n; i++)
  {
    struct json_object *item = json_object_array_get_idx(data, i);
    llm_listing_t       l;
    const char         *params[6];

    if(item == NULL || !llm_listing_parse(item, &l))
      continue;

    params[0] = service;
    params[1] = l.model_id;
    params[2] = l.ctx[0]     != '\0' ? l.ctx     : NULL;
    params[3] = l.output[0]  != '\0' ? l.output  : NULL;
    params[4] = l.created[0] != '\0' ? l.created : NULL;
    params[5] = l.retires[0] != '\0' ? l.retires : NULL;

    res = db_result_alloc();

    if(db_query_params(
        "INSERT INTO llm_service_models (service_name, model_id,"
        " max_model_len, max_output, created, retires)"
        " VALUES ($1, $2, $3, $4, $5, $6)"
        " ON CONFLICT (service_name, model_id) DO UPDATE"
        " SET max_model_len = EXCLUDED.max_model_len,"
        " max_output = EXCLUDED.max_output, created = EXCLUDED.created,"
        " retires = EXCLUDED.retires, fetched = NOW()",
        params, 6, res) == SUCCESS && res->ok)
      stored++;

    db_result_free(res);
  }

  snprintf(sql, sizeof(sql),
      "UPDATE llm_services SET refreshed=NOW() WHERE name='%s'", e_svc);
  res = db_result_alloc();
  db_query(sql, res);
  db_result_free(res);

  mem_free(e_svc);
  return(stored);
}

// Stamp llm_services.probe_http with the most recent /models probe status
// (0 on transport error) so `show llm service` can surface auth failures
// without the value ever being printed as a secret.
static void
llm_service_set_probe_http(const char *name, long status)
{
  char        *e_name;
  db_result_t *res;
  char         sql[256];

  e_name = db_escape(name);

  if(e_name == NULL)
    return;

  snprintf(sql, sizeof(sql),
      "UPDATE llm_services SET probe_http=%ld WHERE name='%s'",
      status, e_name);
  mem_free(e_name);

  res = db_result_alloc();
  db_query(sql, res);
  db_result_free(res);
}

static void
llm_service_refresh_done_cb(const curl_response_t *resp)
{
  llm_refresh_ctx_t  *rctx = resp->user_data;
  struct json_object *root;
  int                 stored;

  // Record the probe outcome regardless of success so the show surface can
  // report "needs API key" (401/403) or a failed probe (non-200 / 0).
  llm_service_set_probe_http(rctx->name, resp->status);

  if(resp->status != 200 || resp->body == NULL)
  {
    clam(CLAM_WARN, "llm", "refresh %s: http=%ld curl=%d %s",
        rctx->name, resp->status, resp->curl_code,
        resp->error ? resp->error : "");

    // Auth-gated /models: nudge the operator toward the key. Setting it
    // fires llm_apikey_kv_cb, which re-probes automatically.
    if(resp->status == 401 || resp->status == 403)
      clam(CLAM_INFO, "llm",
          "service %s requires an API key: "
          "set kv llm.service.%s.creds.apikey <key>", rctx->name, rctx->name);

    mem_free(rctx);
    return;
  }

  root = json_parse_buf(resp->body, resp->body_len, "llm:refresh");
  if(root == NULL)
  {
    clam(CLAM_WARN, "llm", "refresh %s: response was not valid JSON",
        rctx->name);
    mem_free(rctx);
    return;
  }

  stored = llm_service_models_store(rctx->name, root);
  json_object_put(root);

  if(stored >= 0)
    clam(CLAM_INFO, "llm", "service %s: cached %d models", rctx->name, stored);

  mem_free(rctx);
}

// Fire an async GET <base_url>/models for one service. The probe runs
// keyless by default (local providers don't gate /models); an Authorization
// header is attached only when llm.service.<name>.creds.apikey holds a value, so a
// key-gated /models succeeds once the operator sets the key. Returns SUCCESS
// if the request was submitted (curl worker owns the heap ctx thereafter).
bool
llm_service_refresh(const char *name)
{
  llm_refresh_ctx_t *rctx;
  curl_request_t    *cr;
  char base[LLM_ENDPOINT_SZ];
  char url[LLM_ENDPOINT_SZ + 16];
  char kvkey[LLM_KV_KEY_SZ];
  const char *apikey;
  const char *op = "models";
  llm_api_t   api;
  if(name == NULL || name[0] == '\0')
    return(FAIL);

  if(llm_service_base_url(name, base, sizeof(base)) != SUCCESS)
    return(FAIL);

  if(llm_service_api(name, &api) != SUCCESS)
    return(FAIL);

  // Anthropic pages /models at 20 by default; one page of 1000 is all of it.
  if(api == LLM_API_ANTHROPIC)
    op = "models?limit=1000";

  // A google service is listed through its OpenAI-compatible surface: the
  // shape llm_listing_parse() reads, and the ids every kind is sent under.
  else if(api == LLM_API_GOOGLE)
  {
    op  = "openai/models";
    api = LLM_API_OPENAI;
  }

  if(llm_build_url(base, op, url, sizeof(url)) != SUCCESS)
    return(FAIL);

  rctx = mem_alloc("llm", "refresh_ctx", sizeof(*rctx));
  snprintf(rctx->name, sizeof(rctx->name), "%s", name);

  cr = curl_request_create(CURL_METHOD_GET, url,
      llm_service_refresh_done_cb, rctx);
  if(cr == NULL)
  {
    clam(CLAM_WARN, "llm", "refresh %s: request create failed", name);
    mem_free(rctx);
    return(FAIL);
  }

  // A credential only when configured — keyless providers probe fine
  // without it, and an empty "Bearer " would break some gateways.
  snprintf(kvkey, sizeof(kvkey), "llm.service.%s.creds.apikey", name);
  apikey = kv_get_creds(kvkey);
  llm_auth_headers(cr, api, apikey);

  // curl_request_submit uses SUCCESS=false / FAIL=true and releases cr
  // internally on failure — but never frees user_data, so rctx is ours to
  // free here. On success the done callback frees it.
  if(curl_request_submit(cr) != SUCCESS)
  {
    clam(CLAM_WARN, "llm", "refresh %s: curl submit failed for %s", name, url);
    mem_free(rctx);
    return(FAIL);
  }

  return(SUCCESS);
}

// KV change hook on llm.service.<name>.creds.apikey. Parses the service
// name out of the key and re-probes /models when the value becomes
// non-empty. Fired outside the KV lock (core/kv.c), so reading kv_get_str
// and submitting curl from here is deadlock-safe.
void
llm_apikey_kv_cb(const char *key, void *data)
{
  static const char pfx[] = "llm.service.";
  const char *tail;
  const char *dot;
  const char *val;
  char        name[LLM_MODEL_NAME_SZ];
  size_t      n;
  (void)data;
  if(key == NULL || strncmp(key, pfx, sizeof(pfx) - 1) != 0)
    return;

  tail = key + (sizeof(pfx) - 1);
  dot  = strstr(tail, ".creds.apikey");

  if(dot == NULL || dot == tail)
    return;

  n = (size_t)(dot - tail);

  if(n >= sizeof(name))
    return;

  memcpy(name, tail, n);
  name[n] = '\0';

  // Empty value = key cleared; nothing to re-probe.
  val = kv_get_str(key);

  if(val == NULL || val[0] == '\0')
    return;

  clam(CLAM_INFO, "llm",
      "api key set for service %s — re-probing /models", name);
  llm_service_refresh(name);
}

// Startup seed: fire one refresh per known service so the /models cache is
// warm. Names are snapshotted under the lock, then curl is submitted after
// the lock is dropped (never hold a lock across a submit).
void
llm_services_refresh_all(void)
{
  char   names[64][LLM_MODEL_NAME_SZ];
  size_t count = 0;

  pthread_rwlock_rdlock(&llm_services_lock);

  for(llm_service_t *s = llm_services_head; s != NULL && count < 64;
      s = s->next)
  {
    snprintf(names[count], LLM_MODEL_NAME_SZ, "%s", s->name);
    count++;
  }

  pthread_rwlock_unlock(&llm_services_lock);

  for(size_t i = 0; i < count; i++)
    llm_service_refresh(names[i]);
}

// -----------------------------------------------------------------------
// embed_dim probe
//
// POST <base_url>/embeddings with a one-byte input and count the returned
// vector. Runs only for embed models, on `llm add model … embed` and on
// demand via `llm probe <name>`. The stored dim cannot be changed after
// it's first set (the pgvector column on conversation_embeddings is typed
// to it): a mismatched probe logs a WARN and is ignored. max_context is
// NOT probed here — it comes from the service /models cache.
// -----------------------------------------------------------------------

typedef struct
{
  char     name[LLM_MODEL_NAME_SZ];
  char     model_id[LLM_MODEL_ID_SZ];
  uint32_t expected_dim;   // 0 = no prior dim, accept whatever comes back
} llm_probe_dim_ctx_t;

// Count the float entries in data[0].embedding from an /embeddings
// response root. Returns 0 if the shape doesn't match expectations.
static size_t
llm_probe_count_embedding(struct json_object *root)
{
  struct json_object *data = json_get_array(root, "data");
  struct json_object *first;
  struct json_object *emb;
  int n;
  if(data == NULL || json_object_array_length(data) <= 0)
    return(0);

  first = json_object_array_get_idx(data, 0);
  if(first == NULL)
    return(0);

  emb = json_get_array(first, "embedding");
  if(emb == NULL)
    return(0);

  n = (int)json_object_array_length(emb);
  return(n > 0 ? (size_t)n : 0);
}

static void
llm_probe_embed_dim_done_cb(const curl_response_t *resp)
{
  llm_probe_dim_ctx_t *pctx = resp->user_data;

  struct json_object *root;
  size_t       dim;
  char        *e_name;
  db_result_t *res;
  char         sql[512];
  if(resp->status != 200 || resp->body == NULL)
  {
    clam(CLAM_WARN, "llm",
        "probe %s: embed_dim http=%ld curl=%d %s",
        pctx->name, resp->status, resp->curl_code,
        resp->error ? resp->error : "");
    mem_free(pctx);
    return;
  }

  root = json_parse_buf(resp->body, resp->body_len, "llm:probe_dim");
  if(root == NULL)
  {
    clam(CLAM_WARN, "llm",
        "probe %s: embed response was not valid JSON", pctx->name);
    mem_free(pctx);
    return;
  }

  dim = llm_probe_count_embedding(root);
  json_object_put(root);

  if(dim == 0 || dim > 65536)
  {
    clam(CLAM_WARN, "llm",
        "probe %s: could not count embedding (got %zu)", pctx->name, dim);
    mem_free(pctx);
    return;
  }

  if(pctx->expected_dim != 0 && (uint32_t)dim != pctx->expected_dim)
  {
    clam(CLAM_WARN, "llm",
        "probe %s: endpoint reports embed_dim=%zu but %u is stored; "
        "refusing to change — use `llm del model` + `llm add model` to switch",
        pctx->name, dim, pctx->expected_dim);
    mem_free(pctx);
    return;
  }

  if(pctx->expected_dim == (uint32_t)dim)
  {
    // Idempotent re-probe — no DB write needed.
    clam(CLAM_INFO, "llm",
        "probe %s: embed_dim=%zu (confirmed)", pctx->name, dim);
    mem_free(pctx);
    return;
  }

  e_name = db_escape(pctx->name);

  if(e_name == NULL)
  {
    clam(CLAM_WARN, "llm",
        "probe %s: embed_dim not stored (database unavailable)", pctx->name);
    mem_free(pctx);
    return;
  }

  snprintf(sql, sizeof(sql),
      "UPDATE llm_models SET embed_dim=%zu WHERE name='%s'", dim, e_name);
  mem_free(e_name);

  res = db_result_alloc();
  if(db_query(sql, res) != SUCCESS || !res->ok)
  {
    clam(CLAM_WARN, "llm",
        "probe %s: embed_dim update failed: %s", pctx->name, res->error);
    db_result_free(res);
    mem_free(pctx);
    return;
  }

  db_result_free(res);
  llm_models_reload();

  clam(CLAM_INFO, "llm",
      "probe %s: embed_dim=%zu (auto-detected)", pctx->name, dim);

  mem_free(pctx);
}

static bool
llm_probe_embed_dim_submit(const char *name)
{
  llm_probe_dim_ctx_t *pctx;
  char base[LLM_ENDPOINT_SZ];
  char url[LLM_ENDPOINT_SZ + 16];
  char escaped_id[LLM_MODEL_ID_SZ * 2];
  char body[LLM_MODEL_ID_SZ * 2 + 64];
  bool have_model;
  int  body_len;
  if(name == NULL || name[0] == '\0')
    return(false);

  pctx = mem_alloc("llm", "probe_dim_ctx", sizeof(*pctx));

  memset(base, 0, sizeof(base));
  have_model = false;

  pthread_rwlock_rdlock(&llm_models_lock);
  for(llm_model_t *m = llm_models_head; m != NULL; m = m->next)
  {
    if(strcmp(m->name, name) == 0 && m->kind == LLM_KIND_EMBED)
    {
      snprintf(base, sizeof(base), "%s", m->base_url);
      snprintf(pctx->name, sizeof(pctx->name), "%s", m->name);
      snprintf(pctx->model_id, sizeof(pctx->model_id), "%s", m->model_id);
      pctx->expected_dim = m->embed_dim;
      have_model = true;
      break;
    }
  }
  pthread_rwlock_unlock(&llm_models_lock);

  if(!have_model)
  {
    mem_free(pctx);
    return(false);
  }

  if(llm_build_url(base, "embeddings", url, sizeof(url)) != SUCCESS)
  {
    clam(CLAM_WARN, "llm", "probe %s: cannot build embeddings URL", name);
    mem_free(pctx);
    return(false);
  }

  // Build the POST body. Use "x" as the input — shortest payload that
  // still returns a full-dim vector. JSON-escape model_id defensively in
  // case it contains a slash or quote (it usually doesn't).
  json_escape(pctx->model_id, escaped_id, sizeof(escaped_id));

  body_len = snprintf(body, sizeof(body),
      "{\"model\":\"%s\",\"input\":\"x\"}", escaped_id);
  if(body_len <= 0 || (size_t)body_len >= sizeof(body))
  {
    mem_free(pctx);
    return(false);
  }

  if(curl_post(url, "application/json", body, (size_t)body_len,
      llm_probe_embed_dim_done_cb, pctx) != SUCCESS)
  {
    clam(CLAM_WARN, "llm",
        "probe %s: embed_dim curl submit failed for %s", name, url);
    mem_free(pctx);
    return(false);
  }

  return(true);
}

static void
cmd_llm_probe(const cmd_ctx_t *ctx)
{
  const char *name;
  llm_kind_t  k;
  char msg[256];
  if(ctx->parsed == NULL || ctx->parsed->argc < 1)
  {
    cmd_reply(ctx, "usage: llm probe <name>");
    return;
  }

  name = ctx->parsed->argv[0];

  if(llm_model_kind(name, &k) != SUCCESS)
  {
    cmd_reply(ctx, "error: no such model");
    return;
  }

  if(k != LLM_KIND_EMBED)
  {
    cmd_reply(ctx, "nothing to probe: max_context comes from the service "
        "model cache — run `llm service <service> refresh`");
    return;
  }

  if(!llm_probe_embed_dim_submit(name))
  {
    cmd_reply(ctx, "probe: failed to submit (see CLAM log)");
    return;
  }

  snprintf(msg, sizeof(msg),
      "embed_dim probe submitted for %s — result will appear in CLAM log",
      name);
  cmd_reply(ctx, msg);
}

// -----------------------------------------------------------------------
// Service CRUD
// -----------------------------------------------------------------------

static void
cmd_llm_add_service(const cmd_ctx_t *ctx)
{
  const char  *name;
  const char  *base_url;
  llm_api_t    api = LLM_API_OPENAI;
  char        *e_name;
  char        *e_url;
  db_result_t *res;
  char         sql[2048];
  char         msg[512];
  if(ctx->parsed == NULL || ctx->parsed->argc < 2)
  {
    cmd_reply(ctx, "usage: llm add service <name> <base_url> [openai|anthropic|google]");
    return;
  }

  name     = ctx->parsed->argv[0];
  base_url = ctx->parsed->argv[1];

  if(ctx->parsed->argc >= 3
      && llm_api_from_str(ctx->parsed->argv[2], &api) != SUCCESS)
  {
    cmd_reply(ctx, "error: api must be openai, anthropic or google");
    return;
  }

  e_name = db_escape(name);
  e_url  = db_escape(base_url);

  if(e_name == NULL || e_url == NULL)
  {
    if(e_name != NULL)
      mem_free(e_name);

    if(e_url != NULL)
      mem_free(e_url);

    cmd_reply(ctx, "error: database unavailable");
    return;
  }

  snprintf(sql, sizeof(sql),
      "INSERT INTO llm_services (name, base_url, api) VALUES ('%s', '%s', '%s')",
      e_name, e_url, llm_api_to_str(api));
  mem_free(e_name);
  mem_free(e_url);

  res = db_result_alloc();

  if(db_query(sql, res) != SUCCESS || !res->ok)
  {
    snprintf(msg, sizeof(msg), "insert failed: %s", res->error);
    cmd_reply(ctx, msg);
    db_result_free(res);
    return;
  }

  db_result_free(res);

  // Reload registers the llm.service.<name>.creds.apikey KV slot; the refresh
  // seeds the /models cache asynchronously and runs keyless. If the
  // provider gates /models behind auth, the probe records 401/403 and
  // `show llm service` will flag "needs API key" — set it then and the
  // KV hook re-probes automatically.
  llm_services_reload();
  llm_service_refresh(name);

  snprintf(msg, sizeof(msg),
      "ok — probing /models; check `show llm service %s`", name);
  cmd_reply(ctx, msg);
}

static void
cmd_llm_del_service(const cmd_ctx_t *ctx)
{
  const char  *name;
  char        *e_name;
  db_result_t *res;
  char         sql[512];
  long         refs;
  if(ctx->parsed == NULL || ctx->parsed->argc < 1)
  {
    cmd_reply(ctx, "usage: llm del service <name>");
    return;
  }

  name   = ctx->parsed->argv[0];
  e_name = db_escape(name);

  if(e_name == NULL)
  {
    cmd_reply(ctx, "error: database unavailable");
    return;
  }

  // Block deletion while any defined model still references the service.
  snprintf(sql, sizeof(sql),
      "SELECT count(*) FROM llm_models WHERE service_name='%s'", e_name);
  res = db_result_alloc();

  if(db_query(sql, res) != SUCCESS || !res->ok)
  {
    char emsg[512];
    snprintf(emsg, sizeof(emsg), "error: %s", res->error);
    cmd_reply(ctx, emsg);
    db_result_free(res);
    mem_free(e_name);
    return;
  }

  refs = (res->rows > 0 && db_result_get(res, 0, 0) != NULL)
      ? strtol(db_result_get(res, 0, 0), NULL, 10) : 0;
  db_result_free(res);

  if(refs > 0)
  {
    char emsg[128];
    snprintf(emsg, sizeof(emsg),
        "error: %ld model(s) still reference this service", refs);
    cmd_reply(ctx, emsg);
    mem_free(e_name);
    return;
  }

  // Cache rows (llm_service_models) cascade on the FK.
  snprintf(sql, sizeof(sql),
      "DELETE FROM llm_services WHERE name='%s'", e_name);
  mem_free(e_name);

  res = db_result_alloc();

  if(db_query(sql, res) != SUCCESS || !res->ok)
  {
    char emsg[512];
    snprintf(emsg, sizeof(emsg), "delete failed: %s", res->error);
    cmd_reply(ctx, emsg);
    db_result_free(res);
    return;
  }

  if(res->rows_affected == 0)
  {
    char emsg[128];
    snprintf(emsg, sizeof(emsg), "no such service: %s", name);
    cmd_reply(ctx, emsg);
    db_result_free(res);
    return;
  }

  db_result_free(res);
  llm_services_reload();
  cmd_reply(ctx, "ok");
}

static void
cmd_llm_service(const cmd_ctx_t *ctx)
{
  const char *name;
  const char *action;
  if(ctx->parsed == NULL || ctx->parsed->argc < 2)
  {
    cmd_reply(ctx, "usage: llm service <name> refresh");
    return;
  }

  name   = ctx->parsed->argv[0];
  action = ctx->parsed->argv[1];

  if(strcmp(action, "refresh") == 0)
  {
    if(llm_service_refresh(name) != SUCCESS)
    {
      cmd_reply(ctx, "error: no such service, or refresh could not start");
      return;
    }

    cmd_reply(ctx, "ok (refreshing model list — count appears in CLAM log)");
    return;
  }

  cmd_reply(ctx, "usage: llm service <name> refresh");
}

// The context window `service`'s cached /models listing publishes for
// `model_id`, or 0 when it publishes none. An id the listing does not
// carry is remarked on, never refused: a listing can be stale or partial.
//
// A miss means one of two very different things, and saying "warning"
// for both taught operators to read a benign one as a rejection. A
// service's listing is fetched asynchronously when it is added, so
// naming a model in the first seconds of a new service's life always
// misses — there was nothing to check against. Only a miss against a
// listing we actually hold says anything about the id.
static uint32_t
llm_listing_window(const cmd_ctx_t *ctx, const char *service,
    const char *model_id)
{
  const char  *params[2]    = { service, model_id };
  db_result_t *res          = db_result_alloc();
  uint32_t     window       = 0;
  bool         listed       = false;
  bool         have_listing = false;

  if(db_query_params("SELECT max_model_len FROM llm_service_models"
      " WHERE service_name = $1 AND model_id = $2", params, 2, res) == SUCCESS
      && res->ok && res->rows > 0)
  {
    const char *ml = db_result_get(res, 0, 0);

    listed = true;

    if(ml != NULL && ml[0] != '\0')
      window = (uint32_t)strtoul(ml, NULL, 10);
  }

  db_result_free(res);

  if(listed)
    return(window);

  res = db_result_alloc();

  if(db_query_params("SELECT 1 FROM llm_service_models"
      " WHERE service_name = $1 LIMIT 1", params, 1, res) == SUCCESS
      && res->ok && res->rows > 0)
    have_listing = true;

  db_result_free(res);

  if(have_listing)
    cmd_reply(ctx, "warning: this service's /models list does not advertise "
        "that model_id — using it anyway (check the spelling against "
        "`show llm service <name> models`)");
  else
    cmd_reply(ctx, "note: this service has no cached /models list yet, so "
        "the model_id could not be verified — it is fetched in the "
        "background when a service is added (`llm service <name> refresh`)");

  return(0);
}

// -----------------------------------------------------------------------
// Model CRUD
// -----------------------------------------------------------------------

static void
cmd_llm_add_model(const cmd_ctx_t *ctx)
{
  const char  *name;
  const char  *service;
  const char  *model_id;
  const char  *kind_s;
  llm_kind_t   k;
  char        *e_name;
  char        *e_svc;
  char        *e_mid;
  db_result_t *res;
  uint32_t     max_ctx;
  char         sql[2048];
  if(ctx->parsed == NULL || ctx->parsed->argc < 4)
  {
    cmd_reply(ctx,
        "usage: llm add model <chat|embed|image|stt|tts> <name> <service> <model_id>");
    return;
  }

  kind_s   = ctx->parsed->argv[0];
  name     = ctx->parsed->argv[1];
  service  = ctx->parsed->argv[2];
  model_id = llm_model_id_canon(ctx->parsed->argv[3]);

  if(llm_kind_from_str(kind_s, &k) != SUCCESS)
  {
    cmd_reply(ctx, "error: type must be 'chat', 'embed', 'image', 'stt' or 'tts'");
    return;
  }

  e_svc = db_escape(service);

  if(e_svc == NULL)
  {
    cmd_reply(ctx, "error: database unavailable");
    return;
  }

  // Service must exist.
  snprintf(sql, sizeof(sql),
      "SELECT 1 FROM llm_services WHERE name='%s'", e_svc);
  res = db_result_alloc();

  if(db_query(sql, res) != SUCCESS || !res->ok || res->rows == 0)
  {
    cmd_reply(ctx, "error: no such service (add it with `llm add service`)");
    db_result_free(res);
    mem_free(e_svc);
    return;
  }

  db_result_free(res);

  e_mid = db_escape(model_id);

  if(e_mid == NULL)
  {
    mem_free(e_svc);
    cmd_reply(ctx, "error: database unavailable");
    return;
  }

  max_ctx = llm_listing_window(ctx, service, model_id);

  if(max_ctx == 0)
    max_ctx = llm_cfg.max_context_tokens;

  e_name = db_escape(name);

  if(e_name == NULL)
  {
    mem_free(e_svc);
    mem_free(e_mid);
    cmd_reply(ctx, "error: database unavailable");
    return;
  }

  snprintf(sql, sizeof(sql),
      "INSERT INTO llm_models (name, kind, service_name, model_id, "
      "embed_dim, max_context) VALUES ('%s', '%s', '%s', '%s', 0, %u)",
      e_name, llm_kind_to_str(k), e_svc, e_mid, max_ctx);

  mem_free(e_name);
  mem_free(e_svc);
  mem_free(e_mid);

  res = db_result_alloc();

  if(db_query(sql, res) != SUCCESS || !res->ok)
  {
    char emsg[512];
    snprintf(emsg, sizeof(emsg), "insert failed: %s", res->error);
    cmd_reply(ctx, emsg);
    db_result_free(res);
    return;
  }

  db_result_free(res);
  llm_models_reload();

  // Embed models need their output dimension probed once.
  if(k == LLM_KIND_EMBED)
  {
    if(llm_probe_embed_dim_submit(name))
      cmd_reply(ctx, "ok (probing endpoint for embed_dim)");
    else
      cmd_reply(ctx, "ok (embed_dim probe could not start — see CLAM log)");
  }

  else
    cmd_reply(ctx, "ok");
}

static void
cmd_llm_del_model(const cmd_ctx_t *ctx)
{
  const char  *name;
  char        *e_name;
  db_result_t *res;
  char         sql[256];
  if(ctx->parsed == NULL || ctx->parsed->argc < 1)
  {
    cmd_reply(ctx, "usage: llm del model <name>");
    return;
  }

  name   = ctx->parsed->argv[0];
  e_name = db_escape(name);

  if(e_name == NULL)
  {
    cmd_reply(ctx, "error: database unavailable");
    return;
  }

  snprintf(sql, sizeof(sql),
      "DELETE FROM llm_models WHERE name='%s'", e_name);
  mem_free(e_name);

  res = db_result_alloc();

  if(db_query(sql, res) != SUCCESS || !res->ok)
  {
    char emsg[512];
    snprintf(emsg, sizeof(emsg), "delete failed: %s", res->error);
    cmd_reply(ctx, emsg);
    db_result_free(res);
    return;
  }

  // A DELETE that matched nothing still "succeeds" — report it instead of
  // a misleading "ok" (e.g. `llm del model chat g4nv` deletes name='chat',
  // not the model, because del takes just <name> unlike add's typed form).
  if(res->rows_affected == 0)
  {
    char emsg[128];
    snprintf(emsg, sizeof(emsg), "no such model: %s", name);
    cmd_reply(ctx, emsg);
    db_result_free(res);
    return;
  }

  db_result_free(res);
  llm_models_reload();
  cmd_reply(ctx, "ok");
}

// Applies `assign` (a trusted `column=value` built by the caller) to one
// model's row and re-reads the registry. Replies its own failure, so
// false means the caller has nothing left to say.
static bool
llm_model_update(const cmd_ctx_t *ctx, const char *name, const char *assign)
{
  char        *e_name;
  db_result_t *res;
  char         sql[1024];
  char         msg[512];

  e_name = db_escape(name);

  if(e_name == NULL)
  {
    cmd_reply(ctx, "error: database unavailable");
    return(false);
  }

  snprintf(sql, sizeof(sql),
      "UPDATE llm_models SET %s WHERE name='%s'", assign, e_name);
  mem_free(e_name);

  res = db_result_alloc();

  if(db_query(sql, res) != SUCCESS || !res->ok)
  {
    snprintf(msg, sizeof(msg), "update failed: %s", res->error);
    cmd_reply(ctx, msg);
    db_result_free(res);
    return(false);
  }

  if(res->rows_affected == 0)
  {
    snprintf(msg, sizeof(msg), "no such model: %s", name);
    cmd_reply(ctx, msg);
    db_result_free(res);
    return(false);
  }

  db_result_free(res);
  llm_models_reload();
  return(true);
}

// /llm set model <name> id <model_id>
//
// The registry name is what people type and what every KV and list names
// (plugin.ask.models, llm.model.<name>.*), so a vendor's next model
// arrives behind the same name. What the engine learned about the old id
// stays with the old id: directives are keyed by (service, model_id).
//
// max_context belongs to the id, not the name, so it moves too when the
// service publishes one. Where it does not, the old figure stands and the
// reply says so -- a guess would size prompts against a number nobody gave.
//
// An embed model is refused. Its stored vectors are only comparable with
// vectors from the same model, and a name that silently changed model
// would leave every recall comparing the two.
static void
llm_model_set_id(const cmd_ctx_t *ctx, const char *name, const char *value)
{
  const char  *model_id = llm_model_id_canon(value);
  const char  *label;
  llm_model_t  m;
  char        *e_mid;
  uint32_t     window;
  char         assign[LLM_MODEL_ID_SZ * 2 + 64];
  char         msg[1024];

  if(llm_models_snapshot(name, &m) != SUCCESS)
  {
    snprintf(msg, sizeof(msg), "no such model: %s", name);
    cmd_reply(ctx, msg);
    return;
  }

  if(m.kind == LLM_KIND_EMBED)
  {
    cmd_reply(ctx, "error: an embed model cannot be repointed — vectors"
        " already stored came from the old model and do not compare with"
        " the new one's. Register the new model under its own name.");
    return;
  }

  if(model_id[0] == '\0')
  {
    cmd_reply(ctx, "error: id must be the provider's model id");
    return;
  }

  if(strcmp(m.model_id, model_id) == 0)
  {
    snprintf(msg, sizeof(msg), "%s is already %s", name, model_id);
    cmd_reply(ctx, msg);
    return;
  }

  e_mid = db_escape(model_id);

  if(e_mid == NULL)
  {
    cmd_reply(ctx, "error: database unavailable");
    return;
  }

  window = llm_listing_window(ctx, m.service_name, model_id);

  if(window > 0)
  {
    snprintf(assign, sizeof(assign), "model_id='%s', max_context=%u",
        e_mid, window);
    snprintf(msg, sizeof(msg), "%s is now %s (was %s); max_context = %u"
        " tokens, from the service's list", name, model_id, m.model_id,
        window);
  }

  else
  {
    snprintf(assign, sizeof(assign), "model_id='%s'", e_mid);
    snprintf(msg, sizeof(msg), "%s is now %s (was %s); max_context is still"
        " %u tokens — no published figure to take, so check it", name,
        model_id, m.model_id, m.max_context);
  }

  mem_free(e_mid);

  if(!llm_model_update(ctx, name, assign))
    return;

  cmd_reply(ctx, msg);

  snprintf(msg, sizeof(msg), "llm.model.%s.label", m.name);
  label = kv_get_str(msg);

  // The label named the model that just left.
  if(label != NULL && label[0] != '\0')
  {
    kv_set(msg, "");
    snprintf(msg, sizeof(msg), "its label '%s' was cleared; set"
        " llm.model.%s.label for the new one", label, m.name);
    cmd_reply(ctx, msg);
  }
}

// /llm set model <name> id <model_id>
// /llm set model <name> max_context <tokens>
// /llm set model <name> enabled <on|off>
//
// max_context is otherwise seeded at `llm add model` or by `id`, from the
// service's cached /models entry — and only a vLLM-style service
// publishes max_model_len there. Gemini and OpenAI rows therefore land
// on the llm.max_context_tokens placeholder and had no way off it,
// which is fine until something sizes a prompt against the number.
//
// ⛔ There is no probe behind this. A provider's published window is a
// document, not an endpoint: a request that overruns comes back 400, and
// a 400 from Google means quota just as often as it means length.
//
// enabled is the off switch for a model whose endpoint is down on
// purpose — a maintenance window, or a rollback kept beside its
// successor. The row stays registered, so its declared efforts and every
// KV naming it survive, and the engine refuses it before the wire.
static void
cmd_llm_set_model(const cmd_ctx_t *ctx)
{
  const char   *name;
  const char   *field;
  const char   *value;
  char         *endp;
  unsigned long tokens;
  char          assign[64];
  char          msg[512];

  if(ctx->parsed == NULL || ctx->parsed->argc < 3)
  {
    cmd_reply(ctx, "usage: llm set model <name> id <model_id>"
        "  |  max_context <tokens>  |  enabled <on|off>");
    return;
  }

  name  = ctx->parsed->argv[0];
  field = ctx->parsed->argv[1];
  value = ctx->parsed->argv[2];

  if(strcasecmp(field, "id") == 0)
  {
    llm_model_set_id(ctx, name, value);
    return;
  }

  if(strcasecmp(field, "max_context") == 0)
  {
    errno  = 0;
    tokens = strtoul(value, &endp, 10);

    if(errno != 0 || endp == value || *endp != '\0'
        || tokens == 0 || tokens > UINT32_MAX)
    {
      cmd_reply(ctx, "error: max_context must be a positive token count");
      return;
    }

    snprintf(assign, sizeof(assign), "max_context=%lu", tokens);
    snprintf(msg, sizeof(msg), "%s max_context = %lu tokens", name, tokens);
  }

  else if(strcasecmp(field, "enabled") == 0)
  {
    bool on = strcasecmp(value, "on") == 0;

    if(!on && strcasecmp(value, "off") != 0)
    {
      cmd_reply(ctx, "error: enabled takes 'on' or 'off'");
      return;
    }

    snprintf(assign, sizeof(assign), "enabled=%s", on ? "TRUE" : "FALSE");
    snprintf(msg, sizeof(msg), "%s %s", name, on ? "enabled" : "disabled");
  }

  else
  {
    cmd_reply(ctx, "error: settable fields are 'id', 'max_context' and"
        " 'enabled'");
    return;
  }

  if(llm_model_update(ctx, name, assign))
    cmd_reply(ctx, msg);
}

// /llm set service <name> url <base_url>
//
// A service outlives the address it was registered at. The registry had
// `add` and `del` but no `set`, so the only ways to move one were to
// delete every model that referenced it and re-add the lot -- which takes
// those models offline for the duration, and on an embed service that
// means every RAG write and recall fails while it is gone -- or to UPDATE
// the row in psql and reload the plugin, which works, leaves no
// discoverable path, and sends the next person back to del/add.
//
// Written when the GPU services moved out of the `shell` LXC into the
// `inference` nspawn container on 2026-09-07 and both `senses-stt` and
// `hiigara-embed` had to follow them across the network.
//
// base_url is stored verbatim, exactly as `llm add service` stores it:
// whether a service's URL carries /v1 is a property of the service and not
// something this can infer -- `senses-stt` deliberately has none, because
// whisper.cpp serves transcription at the root.
static void
cmd_llm_set_service(const cmd_ctx_t *ctx)
{
  const char  *name;
  const char  *field;
  const char  *base_url;
  const char  *col = "base_url";
  llm_api_t    api;
  char        *e_name;
  char        *e_url;
  db_result_t *res;
  char         sql[1024];
  char         msg[512];

  if(ctx->parsed == NULL || ctx->parsed->argc < 3)
  {
    cmd_reply(ctx, "usage: llm set service <name> <url|api> <value>");
    return;
  }

  name     = ctx->parsed->argv[0];
  field    = ctx->parsed->argv[1];
  base_url = ctx->parsed->argv[2];

  if(strcasecmp(field, "api") == 0)
  {
    if(llm_api_from_str(base_url, &api) != SUCCESS)
    {
      cmd_reply(ctx, "error: api must be openai, anthropic or google");
      return;
    }

    col = "api";
  }

  else if(strcasecmp(field, "url") != 0)
  {
    cmd_reply(ctx, "error: settable fields are url and api");
    return;
  }

  e_name = db_escape(name);
  e_url  = db_escape(base_url);

  if(e_name == NULL || e_url == NULL)
  {
    if(e_name != NULL)
      mem_free(e_name);

    if(e_url != NULL)
      mem_free(e_url);

    cmd_reply(ctx, "error: database unavailable");
    return;
  }

  snprintf(sql, sizeof(sql),
      "UPDATE llm_services SET %s='%s' WHERE name='%s'", col, e_url, e_name);
  mem_free(e_name);
  mem_free(e_url);

  res = db_result_alloc();

  if(db_query(sql, res) != SUCCESS || !res->ok)
  {
    snprintf(msg, sizeof(msg), "update failed: %s", res->error);
    cmd_reply(ctx, msg);
    db_result_free(res);
    return;
  }

  if(res->rows_affected == 0)
  {
    snprintf(msg, sizeof(msg), "no such service: %s", name);
    cmd_reply(ctx, msg);
    db_result_free(res);
    return;
  }

  db_result_free(res);

  // ⚠⚠ BOTH reloads, and the second is the one that moves live traffic.
  // Every llm_models row caches its own copy of the service's base_url,
  // resolved from the JOIN at reload time so the submit path needs no
  // second lookup (llm_priv.h). Reloading only the service cache updates
  // what `show llm service` and a /models refresh use, while every actual
  // chat, embed and stt request keeps going to the OLD address -- and
  // keeps succeeding for as long as the old endpoint is still up, which
  // is exactly the window a migration runs in. Measured on 2026-09-07:
  // with services-only, `llm service <n> refresh` hit the new host while
  // `llm test` and every RAG embed still hit the old one.
  //
  // `llm add service` needs only the first because a new service has no
  // models yet, and `llm del service` is blocked while any model refers to
  // it. This is the first operation that can move a service under live
  // models, so it is the first that needs the second reload.
  //
  // The /models cache is deliberately NOT dropped: it is keyed on the
  // service name, and a move is normally the same service at a new
  // address. Re-probe with `llm service <name> refresh` where it is not.
  llm_services_reload();
  llm_models_reload();

  // The api, like the url, is cached on every model row — the same two
  // reloads move it. A /models probe in the new protocol follows.
  if(strcmp(col, "api") == 0)
    llm_service_refresh(name);

  snprintf(msg, sizeof(msg), "%s %s = %s", name, field, base_url);
  cmd_reply(ctx, msg);
}

// /llm test: a bounded synchronous probe.
//
// This is the documented exception to the daemon's non-blocking rule
// (see DESIGN.md): an operator asked "does this model answer?" and wants
// the answer in the same breath. The wait is therefore confined to the
// command thread and bounded — but the request outlives the bound. A
// model slower than its window keeps running, and its callback fires on
// a curl worker after the command has already replied and returned.
//
// The waiter is consequently heap-owned and reference-counted, never a
// stack local: one reference for the command, one for the in-flight
// request, and whoever drops the last one frees it. Abandoning a stack
// waiter would hand the curl worker a dead frame to write 512 bytes
// into — silent corruption that surfaces as a crash somewhere else
// entirely, minutes later.
//
// The windows below are deliberately code, not KV. The wait is served by
// whatever thread dispatched the command, and over botmanctl that thread
// is the control socket's own poll task — cmd_dispatch_as() invokes the
// handler inline — so a generous operator-tunable knob here is an
// invitation to take the control surface offline for minutes while
// diagnosing a slow model. Image generation is inherently slower than a
// chat ping and gets its own window; no other kind needs one, and a
// model slower than its window is not a failure, it is a log entry.
#define LLM_TEST_WAIT_SECS        15
#define LLM_TEST_WAIT_IMAGE_SECS  30

typedef struct
{
  pthread_mutex_t mu;
  pthread_cond_t  cv;
  bool            done;
  bool            ok;
  long            status;
  char            content[512];
  char            err[256];

  uint32_t        refs;        // guarded by mu; 0 = free it
  bool            abandoned;   // command gave up: report to the log instead
  char            model[LLM_MODEL_NAME_SZ];
  struct timespec t0;          // probe start, for the late-result latency
} llm_test_sync_t;

// Two references: the command's own, and the one the request carries as
// user_data. A failed submit means the second never materialises, so the
// caller releases twice.
static llm_test_sync_t *
llm_test_sync_create(const char *model)
{
  llm_test_sync_t *s;

  s = mem_alloc("llm", "test", sizeof(*s));
  memset(s, 0, sizeof(*s));

  pthread_mutex_init(&s->mu, NULL);
  pthread_cond_init(&s->cv, NULL);

  s->refs = 2;
  snprintf(s->model, sizeof(s->model), "%s", model);
  clock_gettime(CLOCK_MONOTONIC, &s->t0);

  return(s);
}

static void
llm_test_sync_release(llm_test_sync_t *s)
{
  uint32_t remaining;

  pthread_mutex_lock(&s->mu);
  remaining = --s->refs;
  pthread_mutex_unlock(&s->mu);

  if(remaining > 0)
    return;

  pthread_mutex_destroy(&s->mu);
  pthread_cond_destroy(&s->cv);
  mem_free(s);
}

// Every kind's callback ends here with the result fields already filled:
// wake a waiting command, or — when the command timed out and left — put
// the result the operator asked for in the log, where it is still worth
// having. Consumes the request's reference, so `s` is unsafe to touch on
// return.
static void
llm_test_sync_complete(llm_test_sync_t *s)
{
  char     line[832];
  bool     abandoned;
  uint64_t ms;

  pthread_mutex_lock(&s->mu);

  s->done   = true;
  abandoned = s->abandoned;
  ms        = util_ms_since(&s->t0);

  // Format under the lock, emit outside it: clam() takes a lock of its
  // own and nothing here needs to hold two at once.
  if(abandoned)
    snprintf(line, sizeof(line), "test %s: late result after %lums, http %ld: %s",
        s->model, (unsigned long)ms, s->status,
        s->ok ? s->content : s->err);

  pthread_cond_broadcast(&s->cv);
  pthread_mutex_unlock(&s->mu);

  if(abandoned)
    clam(CLAM_INFO, "llm", "%s", line);

  llm_test_sync_release(s);
}

static void
cmd_llm_test_done(const llm_chat_response_t *resp)
{
  llm_test_sync_t *s = resp->user_data;

  pthread_mutex_lock(&s->mu);

  s->ok     = resp->ok;
  s->status = resp->http_status;

  if(resp->content != NULL)
  {
    size_t n = resp->content_len < sizeof(s->content) - 1
        ? resp->content_len : sizeof(s->content) - 1;
    memcpy(s->content, resp->content, n);
    s->content[n] = '\0';
  }

  if(resp->error != NULL)
    snprintf(s->err, sizeof(s->err), "%s", resp->error);

  pthread_mutex_unlock(&s->mu);

  llm_test_sync_complete(s);
}

static void
cmd_llm_test_embed_done(const llm_embed_response_t *resp)
{
  llm_test_sync_t *s = resp->user_data;

  pthread_mutex_lock(&s->mu);

  s->ok     = resp->ok;
  s->status = resp->http_status;

  if(resp->ok)
    snprintf(s->content, sizeof(s->content),
        "dim=%u vectors=%zu", resp->dim, resp->n_vectors);

  if(resp->error != NULL)
    snprintf(s->err, sizeof(s->err), "%s", resp->error);

  pthread_mutex_unlock(&s->mu);

  llm_test_sync_complete(s);
}

static void
cmd_llm_test_image_done(const llm_image_response_t *resp)
{
  llm_test_sync_t *s = resp->user_data;

  pthread_mutex_lock(&s->mu);

  s->ok     = resp->ok;
  s->status = resp->http_status;

  if(resp->ok)
    snprintf(s->content, sizeof(s->content),
        "%s b64_len=%zu", resp->mime, resp->b64_len);

  if(resp->error != NULL)
    snprintf(s->err, sizeof(s->err), "%s", resp->error);

  pthread_mutex_unlock(&s->mu);

  llm_test_sync_complete(s);
}

static void
cmd_llm_test(const cmd_ctx_t *ctx)
{
  llm_test_sync_t *s;
  const char      *name;
  const char      *prompt;
  struct timespec  until;
  char             line[832];
  uint64_t         ms;
  uint32_t         wait_secs;
  llm_kind_t       k;
  bool             submitted;
  bool             done;

  if(ctx->parsed == NULL || ctx->parsed->argc < 1)
  {
    cmd_reply(ctx, "usage: llm test <name> [prompt...]");
    return;
  }

  name   = ctx->parsed->argv[0];
  prompt = ctx->parsed->argc > 1 ? ctx->parsed->argv[1] : "ping";

  if(llm_model_kind(name, &k) != SUCCESS)
  {
    cmd_reply(ctx, "error: unknown model");
    return;
  }

  // The speech kinds are deliberately not testable from here: one wants
  // a WAV this command has no way to hold and the other answers with
  // one. Say so plainly rather than fall through to the embed arm and
  // fail against its kind guard with a baffling message.
  if(k != LLM_KIND_CHAT && k != LLM_KIND_IMAGE && k != LLM_KIND_EMBED)
  {
    cmd_reply(ctx, "error: `llm test` does not cover the speech kinds — "
        "try `bot <name> say <text>` for a tts model, and speak to the robot "
        "for an stt one");
    return;
  }

  s = llm_test_sync_create(name);

  if(k == LLM_KIND_CHAT)
  {
    llm_chat_params_t params = { 0 };
    llm_message_t     msgs[1];

    memset(msgs, 0, sizeof(msgs));
    // Wide enough that a thinking model can reason and still answer. At
    // 32 the reasoning pass consumed the whole budget and the probe came
    // back "no content in response" — a healthy model reported as broken,
    // which is the opposite of what a diagnostic is for. The extra tokens
    // cost nothing next to being lied to.
    params.max_tokens = 512;
    params.purpose    = "test";

    msgs[0].role    = LLM_ROLE_USER;
    msgs[0].content = prompt;

    submitted = (llm_chat_submit(name, &params, msgs, 1,
        cmd_llm_test_done, NULL, s) == SUCCESS);
  }

  else if(k == LLM_KIND_IMAGE)
  {
    llm_image_params_t params = { 0 };

    params.n = 1;

    submitted = (llm_image_submit(name, &params, prompt,
        cmd_llm_test_image_done, s) == SUCCESS);
  }

  else
  {
    const char *inputs[1] = { prompt };

    submitted = (llm_embed_submit(name, inputs, 1,
        cmd_llm_test_embed_done, s) == SUCCESS);
  }

  if(!submitted)
  {
    cmd_reply(ctx, "error: submit failed");

    // No callback will ever fire, so the request's reference is ours to
    // drop as well as our own.
    llm_test_sync_release(s);
    llm_test_sync_release(s);
    return;
  }

  wait_secs = (k == LLM_KIND_IMAGE)
      ? LLM_TEST_WAIT_IMAGE_SECS : LLM_TEST_WAIT_SECS;

  clock_gettime(CLOCK_REALTIME, &until);
  until.tv_sec += wait_secs;

  pthread_mutex_lock(&s->mu);

  while(!s->done)
    if(pthread_cond_timedwait(&s->cv, &s->mu, &until) != 0)
      break;

  done = s->done;
  ms   = util_ms_since(&s->t0);

  // Claim the result while still holding the lock the callback needs, so
  // there is no window in which both sides believe they own the reply.
  if(done)
    snprintf(line, sizeof(line), "%s (%lums, http %ld): %s",
        s->ok ? "ok" : "failed", (unsigned long)ms, s->status,
        s->ok ? s->content : s->err);
  else
    s->abandoned = true;

  pthread_mutex_unlock(&s->mu);

  if(!done)
    snprintf(line, sizeof(line),
        "still running after %us — this model is slower than the probe "
        "window; the result will be logged when it lands", wait_secs);

  cmd_reply(ctx, line);
  llm_test_sync_release(s);
}

// -----------------------------------------------------------------------
// Registration
// -----------------------------------------------------------------------

static const cmd_arg_desc_t ad_add_service[] = {
  { "name",     CMD_ARG_NONE, CMD_ARG_REQUIRED, LLM_MODEL_NAME_SZ - 1, NULL },
  { "base_url", CMD_ARG_NONE, CMD_ARG_REQUIRED, 0,                     NULL },
  { "api",      CMD_ARG_NONE, CMD_ARG_OPTIONAL, 16,                    NULL },
};

static const cmd_arg_desc_t ad_add_model[] = {
  { "type",     CMD_ARG_NONE, CMD_ARG_REQUIRED, 16,                    NULL },
  { "name",     CMD_ARG_NONE, CMD_ARG_REQUIRED, LLM_MODEL_NAME_SZ - 1, NULL },
  { "service",  CMD_ARG_NONE, CMD_ARG_REQUIRED, LLM_MODEL_NAME_SZ - 1, NULL },
  { "model_id", CMD_ARG_NONE, CMD_ARG_REQUIRED, LLM_MODEL_ID_SZ - 1,   NULL },
};

static const cmd_arg_desc_t ad_del_one[] = {
  { "name", CMD_ARG_NONE, CMD_ARG_REQUIRED, LLM_MODEL_NAME_SZ - 1, NULL },
};

static const cmd_arg_desc_t ad_set_model[] = {
  { "name",  CMD_ARG_NONE, CMD_ARG_REQUIRED, LLM_MODEL_NAME_SZ - 1, NULL },
  { "field", CMD_ARG_NONE, CMD_ARG_REQUIRED, 32,                    NULL },
  { "value", CMD_ARG_NONE, CMD_ARG_REQUIRED, LLM_MODEL_ID_SZ - 1,   NULL },
};

static const cmd_arg_desc_t ad_set_service[] = {
  { "name",     CMD_ARG_NONE, CMD_ARG_REQUIRED, LLM_MODEL_NAME_SZ - 1, NULL },
  { "field",    CMD_ARG_NONE, CMD_ARG_REQUIRED, 32,                    NULL },
  { "value",    CMD_ARG_NONE, CMD_ARG_REQUIRED, 0,                     NULL },
};

static const cmd_arg_desc_t ad_llm_service[] = {
  { "name",   CMD_ARG_NONE, CMD_ARG_REQUIRED, LLM_MODEL_NAME_SZ - 1, NULL },
  { "action", CMD_ARG_NONE, CMD_ARG_REQUIRED, 16,                    NULL },
};

static const cmd_arg_desc_t ad_llm_probe[] = {
  { "name", CMD_ARG_NONE, CMD_ARG_REQUIRED, LLM_MODEL_NAME_SZ - 1, NULL },
};

static const cmd_arg_desc_t ad_llm_test[] = {
  { "name",   CMD_ARG_NONE, CMD_ARG_REQUIRED,                LLM_MODEL_NAME_SZ - 1, NULL },
  { "prompt", CMD_ARG_NONE, CMD_ARG_OPTIONAL | CMD_ARG_REST, 0,                     NULL },
};

static const cmd_arg_desc_t ad_show_models[] = {
  { "type", CMD_ARG_NONE, CMD_ARG_OPTIONAL, 16, NULL },
};

static const cmd_arg_desc_t ad_show_model[] = {
  { "name", CMD_ARG_NONE, CMD_ARG_REQUIRED, LLM_MODEL_NAME_SZ - 1, NULL },
};

static const cmd_arg_desc_t ad_show_service[] = {
  { "name",   CMD_ARG_NONE, CMD_ARG_OPTIONAL, LLM_MODEL_NAME_SZ - 1, NULL },
  { "action", CMD_ARG_NONE, CMD_ARG_OPTIONAL, 16,                    NULL },
  { "text",   CMD_ARG_NONE, CMD_ARG_OPTIONAL, LLM_MODEL_ID_SZ - 1,   NULL },
};

static const cmd_arg_desc_t ad_show_usage[] = {
  { "view", CMD_ARG_NONE, CMD_ARG_OPTIONAL, 16, NULL },
  { "days", CMD_ARG_NONE, CMD_ARG_OPTIONAL, 8,  NULL },
};

static void
cmd_llm_root(const cmd_ctx_t *ctx)
{
  cmd_reply_usage(ctx, "llm <add|del|set|service|probe|test> ...");
}

static void
cmd_llm_add_usage(const cmd_ctx_t *ctx)
{
  cmd_reply(ctx, "usage: llm add service <name> <base_url> [openai|anthropic|google]");
  cmd_reply(ctx, "       llm add model <chat|embed|image|stt|tts> <name> <service> <model_id>");
}

static void
cmd_llm_del_usage(const cmd_ctx_t *ctx)
{
  cmd_reply(ctx, "usage: llm del service <name>  |  llm del model <name>");
}

static void
cmd_llm_set_usage(const cmd_ctx_t *ctx)
{
  cmd_reply(ctx, "usage: llm set model <name> id <model_id>");
  cmd_reply(ctx, "       llm set model <name> max_context <tokens>");
  cmd_reply(ctx, "       llm set model <name> enabled <on|off>");
  cmd_reply(ctx, "       llm set service <name> url <base_url>");
  cmd_reply(ctx, "       llm set service <name> api <openai|anthropic|google>");
}

static const cmd_decl_t llm_decl = {
  .module      = "llm",
  .name        = "llm",
  .usage       = "llm",
  .description = "LLM model registry",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_llm_root,
};

static const cmd_decl_t llm_add_decl = {
  .module      = "llm",
  .name        = "add",
  .usage       = "llm add <service|model> ...",
  .description = "Create an LLM service or model",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_llm_add_usage,
  .parent_path = "llm",
  .abbrev      = "a",
};

static const cmd_decl_t llm_add_service_decl = {
  .module      = "llm",
  .name        = "service",
  .usage       = "llm add service <name> <base_url> [openai|anthropic|google]",
  .description = "Register a provider: base URL and wire protocol (openai default)",
  .help_long   =
      "Register an LLM provider under <name>. <base_url> is stored exactly as\n"
      "given (include /v1 if the provider wants it). The protocol is openai\n"
      "(any OpenAI-compatible server, the default), anthropic, or google --\n"
      "Gemini's own API for images, its OpenAI-compatible one for the rest,\n"
      "so the base URL ends at /v1beta.\n"
      "\n"
      "Adding a service also starts a background fetch of the models it\n"
      "offers; show llm service <name> reports the result, and flags a\n"
      "provider that needs an API key. The key is the KV\n"
      "llm.service.<name>.creds.apikey; setting it re-fetches the list.\n"
      "\n"
      "Examples:\n"
      "  llm add service grok https://api.x.ai/v1\n"
      "  llm add service claude https://api.anthropic.com/v1 anthropic\n"
      "  llm add service gemini"
      " https://generativelanguage.googleapis.com/v1beta google",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_llm_add_service,
  .parent_path = "llm/add",
  .abbrev      = "s",
  .arg_desc    = ad_add_service,
  .arg_count   = (uint8_t)(sizeof(ad_add_service) / sizeof(ad_add_service[0])),
};

static const cmd_decl_t llm_add_model_decl = {
  .module      = "llm",
  .name        = "model",
  .usage       = "llm add model <chat|embed|image|stt|tts> <name> <service>"
                 " <model_id>",
  .description = "Register a model against a service",
  .help_long   =
      "Register a model under a short <name> that every other command uses.\n"
      "\n"
      "  <type>      chat, embed, image, stt (speech to text) or tts (text\n"
      "              to speech)\n"
      "  <name>      the name commands and settings refer to it by\n"
      "  <service>   a service already added with llm add service\n"
      "  <model_id>  the provider's own id; a leading models/ is dropped\n"
      "\n"
      "The id is checked against the service's fetched model list: a miss is\n"
      "a warning, not a refusal. The context window is taken from that list\n"
      "when the provider publishes one, otherwise a placeholder you can set\n"
      "with llm set model. An embed model has its output size probed once.\n"
      "To move a name to a newer model later, use llm set model <name> id.\n"
      "\n"
      "Examples:\n"
      "  llm add model chat grok grok grok-4.7\n"
      "  llm add model image noctq4 hiigara-qwenimage noctq-v40",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_llm_add_model,
  .parent_path = "llm/add",
  .abbrev      = "m",
  .arg_desc    = ad_add_model,
  .arg_count   = (uint8_t)(sizeof(ad_add_model) / sizeof(ad_add_model[0])),
};

static const cmd_decl_t llm_del_decl = {
  .module      = "llm",
  .name        = "del",
  .usage       = "llm del <service|model> <name>",
  .description = "Delete an LLM service or model",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_llm_del_usage,
  .parent_path = "llm",
  .abbrev      = "d",
};

static const cmd_decl_t llm_set_decl = {
  .module      = "llm",
  .name        = "set",
  .usage       = "llm set <model|service> <name> <field> <value>",
  .description = "Amend a registered model or service",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_llm_set_usage,
  .parent_path = "llm",
  .abbrev      = "st",
};

static const cmd_decl_t llm_set_model_decl = {
  .module      = "llm",
  .name        = "model",
  .usage       = "llm set model <name> <id <model_id>|max_context <tokens>|"
                 "enabled <on|off>>",
  .description = "Repoint a model, declare its context window, or switch it off",
  .help_long   =
      "Change one declared property of a registered model.\n"
      "\n"
      "  id <model_id>         move the name to another of the service's\n"
      "                        models. Lists and settings that use the name\n"
      "                        are kept; max_context follows when the service\n"
      "                        publishes one, and llm.model.<name>.label is\n"
      "                        cleared. Not for embed models\n"
      "  max_context <tokens>  the model's context window, from the\n"
      "                        provider's published figure (nothing probes it)\n"
      "  enabled <on|off>      off keeps the model registered, with its\n"
      "                        settings, but every request to it is refused\n"
      "\n"
      "Examples:\n"
      "  llm set model claude-opus id claude-opus-5-5\n"
      "  llm set model claude-opus max_context 200000\n"
      "  llm set model noctq4 enabled off",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_llm_set_model,
  .parent_path = "llm/set",
  .abbrev      = "m",
  .arg_desc    = ad_set_model,
  .arg_count   = (uint8_t)(sizeof(ad_set_model) / sizeof(ad_set_model[0])),
};

static const cmd_decl_t llm_set_service_decl = {
  .module      = "llm",
  .name        = "service",
  .usage       = "llm set service <name> <url|api> <value>",
  .description = "Repoint a service at a new base URL or wire protocol",
  .help_long   =
      "Change where a service lives or how it is spoken to, without\n"
      "touching its models.\n"
      "\n"
      "  url <base_url>          stored exactly as given; live traffic for\n"
      "                          every model on the service moves at once\n"
      "  api <openai|anthropic|google>\n"
      "                          the wire protocol; the model list is\n"
      "                          fetched again in the new one\n"
      "\n"
      "Examples:\n"
      "  llm set service hiigara-embed url http://gpu-host:8005/v1\n"
      "  llm set service claude api anthropic",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_llm_set_service,
  .parent_path = "llm/set",
  .abbrev      = "s",
  .arg_desc    = ad_set_service,
  .arg_count   = (uint8_t)(sizeof(ad_set_service) / sizeof(ad_set_service[0])),
};

static const cmd_decl_t llm_del_service_decl = {
  .module      = "llm",
  .name        = "service",
  .usage       = "llm del service <name>",
  .description = "Delete a service (blocked while models reference it)",
  .help_long   =
      "Remove a service and its fetched model list. Refused while any\n"
      "registered model still uses it: delete those models first.\n"
      "\n"
      "Example:\n"
      "  llm del service gemini-free",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_llm_del_service,
  .parent_path = "llm/del",
  .abbrev      = "s",
  .arg_desc    = ad_del_one,
  .arg_count   = 1,
};

static const cmd_decl_t llm_del_model_decl = {
  .module      = "llm",
  .name        = "model",
  .usage       = "llm del model <name>",
  .description = "Delete a defined model",
  .help_long   =
      "Remove a model from the registry by its <name>. Settings and command\n"
      "lists that name it (llm.model.<name>.*, plugin.ask.models, ...) are\n"
      "left alone, so adding the same name back picks them up again.\n"
      "\n"
      "Example:\n"
      "  llm del model grok",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_llm_del_model,
  .parent_path = "llm/del",
  .abbrev      = "m",
  .arg_desc    = ad_del_one,
  .arg_count   = 1,
};

static const cmd_decl_t llm_service_decl = {
  .module      = "llm",
  .name        = "service",
  .usage       = "llm service <name> refresh",
  .description = "Re-fetch the list of models a service offers",
  .help_long   =
      "Fetch the service's model list again, in the background. The only\n"
      "action is refresh. Read the result a few seconds later with\n"
      "show llm service <name> models.\n"
      "\n"
      "Example:\n"
      "  llm service gemini refresh",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_llm_service,
  .parent_path = "llm",
  .abbrev      = "sv",
  .arg_desc    = ad_llm_service,
  .arg_count   = (uint8_t)(sizeof(ad_llm_service) / sizeof(ad_llm_service[0])),
};

static const cmd_decl_t llm_probe_decl = {
  .module      = "llm",
  .name        = "probe",
  .usage       = "llm probe <name>",
  .description = "Re-probe an embed model's output dimension",
  .help_long   =
      "Ask an embed model how many numbers its vectors hold and record the\n"
      "answer. Runs in the background; the result goes to the log. Other\n"
      "kinds have nothing to probe.\n"
      "\n"
      "Example:\n"
      "  llm probe qwen3",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_llm_probe,
  .parent_path = "llm",
  .abbrev      = "pb",
  .arg_desc    = ad_llm_probe,
  .arg_count   = (uint8_t)(sizeof(ad_llm_probe) / sizeof(ad_llm_probe[0])),
};

static const cmd_decl_t llm_test_decl = {
  .module      = "llm",
  .name        = "test",
  .usage       = "llm test <name> [prompt]",
  .description = "Send a model one request and wait for the answer",
  .help_long   =
      "Send <name> one request and report the result, the time taken and\n"
      "the HTTP status. [prompt] defaults to \"ping\". A chat model answers\n"
      "the prompt, an embed model embeds it, an image model draws it (the\n"
      "image itself is not kept). Speech models cannot be tested here.\n"
      "\n"
      "The wait is 15 seconds, 30 for an image model. A model slower than\n"
      "that keeps running, and its result goes to the log instead.\n"
      "\n"
      "Examples:\n"
      "  llm test claude-opus\n"
      "  llm test q38q4 what is two plus two",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_llm_test,
  .parent_path = "llm",
  .abbrev      = "t",
  .arg_desc    = ad_llm_test,
  .arg_count   = (uint8_t)(sizeof(ad_llm_test) / sizeof(ad_llm_test[0])),
};

static const cmd_decl_t show_llm_decl = {
  .module      = "llm",
  .name        = "llm",
  .usage       = "show llm",
  .description = "Show LLM subsystem state",
  .group       = NAMESPACE_GROUP_USER,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_show_llm,
  .parent_path = "show",
  .abbrev      = "llm",
};

static const cmd_decl_t show_llm_models_decl = {
  .module      = "llm",
  .name        = "models",
  .usage       = "show llm models [type]",
  .description = "List registered LLM models, optionally one kind",
  .help_long   =
      "List every registered model with its service and provider id, or\n"
      "only one [type]: chat, embed, image, stt or tts (plurals work too).\n"
      "\n"
      "Examples:\n"
      "  show llm models\n"
      "  show llm models image",
  .group       = NAMESPACE_GROUP_USER,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_show_llm_models,
  .parent_path = "show/llm",
  .abbrev      = "m",
  .arg_desc    = ad_show_models,
  .arg_count   = (uint8_t)(sizeof(ad_show_models) / sizeof(ad_show_models[0])),
};

// Same standing as `models`: names, ids, settings and counters, and no URL
// or key — those are on `show llm service <name>`, which stays admin.
static const cmd_decl_t show_llm_model_decl = {
  .module      = "llm",
  .name        = "model",
  .usage       = "show llm model <name>",
  .description = "Show one LLM model: settings, dialect and traffic",
  .help_long   =
      "One model's card: provider id, service, status, context window,\n"
      "reply cap, the efforts it accepts, what it has learned about the\n"
      "provider's request format, and its traffic.\n"
      "\n"
      "Example:\n"
      "  show llm model claude-opus",
  .group       = NAMESPACE_GROUP_USER,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_show_llm_model,
  .parent_path = "show/llm",
  .arg_desc    = ad_show_model,
  .arg_count   = (uint8_t)(sizeof(ad_show_model) / sizeof(ad_show_model[0])),
};

static const cmd_decl_t show_llm_service_decl = {
  .module      = "llm",
  .name        = "service",
  .usage       = "show llm service [<name> [models [text]]]",
  .description = "Show LLM services: all, one, or the models one offers",
  .help_long   =
      "  show llm service                every service in a table\n"
      "  show llm service <name>         one service: address, protocol, key status\n"
      "  show llm service <name> models  what the service offers, and which\n"
      "                                  of those are registered as models\n"
      "\n"
      "Add [text] after models to list only the ids that contain it,\n"
      "upper or lower case alike. It is plain text, not a pattern.\n"
      "\n"
      "Examples:\n"
      "  show llm service\n"
      "  show llm service gemini models\n"
      "  show llm service gemini models neon",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_show_llm_service,
  .parent_path = "show/llm",
  .abbrev      = "s",
  .arg_desc    = ad_show_service,
  .arg_count   = (uint8_t)(sizeof(ad_show_service)
                 / sizeof(ad_show_service[0])),
};

static const cmd_decl_t show_llm_usage_decl = {
  .module      = "llm",
  .name        = "usage",
  .usage       = "show llm usage [models|services|uses|days [days]]",
  .description = "Show tokens used and money spent, by period",
  .help_long   =
      "Tokens and cost over today, 7 days, 30 days and all time, with what\n"
      "the last 30 days went on. Unlike the counters on show llm, these are\n"
      "kept in the database and survive a restart.\n"
      "\n"
      "  models    one line per model\n"
      "  services  one line per service\n"
      "  uses      what it was for: reply, facts, digest, ask, image, ...\n"
      "  days      one line per day\n"
      "\n"
      "Each takes a number of days to cover, 30 unless given; 1 is today.\n"
      "\n"
      "A cost is the provider's own figure where it reports one (xAI), and\n"
      "otherwise an estimate, marked ~, from llm.model.<name>.price. A dash\n"
      "means no price: our own servers. Cached is the share of the input\n"
      "the provider had already seen.\n"
      "\n"
      "Examples:\n"
      "  show llm usage\n"
      "  show llm usage models 7",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_show_llm_usage,
  .parent_path = "show/llm",
  .abbrev      = "u",
  .arg_desc    = ad_show_usage,
  .arg_count   = (uint8_t)(sizeof(ad_show_usage) / sizeof(ad_show_usage[0])),
};

void
llm_register_commands(void)
{
  cmd_register(&llm_decl);

  // add → { service, model }
  cmd_register(&llm_add_decl);
  cmd_register(&llm_add_service_decl);
  cmd_register(&llm_add_model_decl);

  // del → { service, model }
  cmd_register(&llm_del_decl);
  cmd_register(&llm_del_service_decl);
  cmd_register(&llm_del_model_decl);

  cmd_register(&llm_set_decl);
  cmd_register(&llm_set_model_decl);
  cmd_register(&llm_set_service_decl);

  // service <name> <action> (refresh)
  cmd_register(&llm_service_decl);

  // Abbrev is "pb" not "p": the llm-bot plugin claims "p" for
  // /llm personality later in init, and a collision aborts plugin load.
  cmd_register(&llm_probe_decl);
  cmd_register(&llm_test_decl);
  cmd_register(&show_llm_decl);

  // ⭐ The read-only views in this file that are not admin (operator's
  // ruling on `models`, 2026-08-23; `model` shares it; the `show llm`
  // overview joined them 2026-12-16). They print names, ids, settings,
  // counts and counters — no URL and no key, both of which live on
  // `show llm service <name>`, which stays admin. Every other command
  // registered here stays NAMESPACE_GROUP_ADMIN: a
  // parent's group does not gate a child's, since dispatch and
  // cmd_permits both read the resolved leaf (core/cmd.c) and neither
  // walks ancestors. ⚠ `user` is not `everyone` — an unidentified caller
  // is refused with not_authenticated, which is a named refusal telling
  // them to identify rather than a missing surface.
  cmd_register(&show_llm_models_decl);
  cmd_register(&show_llm_model_decl);
  cmd_register(&show_llm_service_decl);
  cmd_register(&show_llm_usage_decl);
}
