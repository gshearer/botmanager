// botmanager — MIT
// imagine command-surface plugin: public, stateless text-to-image.
//
//   !imagine <prompt>          generate with the first of the bot's image
//                              models that can draw it
//   !ig <prompt>               short alias
//   !imagine -m <model> ...    exactly that model, from the per-bot allowlist
//   !imagine -n <count> ...    the same prompt on that many models at once
//   !show imagine              the request !imagine would make
//   !show imagine queue        what is running and what is waiting
//   !show imagine history      the last ten requests finished
//
// The bot owns hosting: the image model is asked for base64 bytes, which
// this command decodes, writes into a KV-configured web directory
// (plugin.imagine.output_dir), and serves back as a public URL
// (plugin.imagine.public_base). Model exposure is governed by a per-bot
// allowlist (`bot.<name>.imagine.allow`, inheriting `plugin.imagine.allow`);
// only image-kind models are ever selectable.
#define IMAGINE_CMD_INTERNAL
#include "imagine_cmd.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>    // strtoul
#include <string.h>
#include <strings.h>   // strcasecmp

#include <inttypes.h>

#include "colors.h"
#include "bot.h"        // bot_inst_name

// -----------------------------------------------------------------------
// KV schema — registered once under plugin.imagine.*
// -----------------------------------------------------------------------

// The plugin tier is the ROOT of a two-level resolution (plugin -> bot)
// for the policy knobs (model list, allowlist, image size, style prepend).
// A third, per-method tier existed until §IMAGINE-ALIGN-1 and was never
// set to anything but a copy of the tier above it — the shape !ask shed in
// board #125. Hosting and queue shape are plugin-global infrastructure and
// are not contributed per-bot: a fair-use quota that differed per bot would
// not be one.
static const plugin_kv_entry_t imagine_kv_schema[] = {
  // A list, not a model: the prompt goes to the first entry that is
  // enabled, and on to the next when that one fails for a reason of its
  // own (imagine_failure_moves_on). Empty compiled default, because which
  // models exist is registry data, not code.
  { "plugin.imagine.models",      KV_STR,    "",
    "Image models for imagine when no -m is given, comma-separated in"
    " order of preference; the next draws when one cannot" },
  { "plugin.imagine.allow",       KV_STR,    "*",
    "Absolute allowlist of exposable image-model names ('*' = all enabled);"
    " the bot tier may only narrow this" },
  { "plugin.imagine.size",        KV_STR,    "",
    "Requested image dimensions (e.g. 1024x1024); empty asks the provider"
    " for its own default; the bot tier may override" },
  { "plugin.imagine.output_dir",  KV_STR,    "",
    "Local filesystem directory (web-served) that generated images are"
    " written to" },
  { "plugin.imagine.public_base", KV_STR,    "",
    "Public URL base that maps to output_dir (e.g. https://host/images/ig)" },
  // The total across every model. Each model's own limit is
  // llm.model.<name>.max_running (a local GPU server's 1), so this can sit
  // above it and let cloud renders run beside a local one.
  { "plugin.imagine.max_running", KV_UINT32, "1",
    "Image generations running concurrently across all models; the rest"
    " wait in the queue. Each model's llm.model.<name>.max_running bounds"
    " its own share" },
  { "plugin.imagine.max_queue",   KV_UINT32, "16",
    "Requests waiting behind the in-flight ones before imagine refuses"
    " (0 = unbounded)" },
  { "plugin.imagine.max_per_user", KV_UINT32, "1",
    "Queue entries one authenticated user may hold at once, in flight"
    " included" },
  { "plugin.imagine.max_per_anonymous", KV_UINT32, "1",
    "Queue entries shared by ALL unauthenticated callers, on every method,"
    " in flight included" },
  // Plugin tier only, like the rest of the queue shape: it is the cost
  // lever — one -n spends that many renders, on whoever pays for each.
  { "plugin.imagine.max_parallel", KV_UINT32, "0",
    "Most models one imagine -n may draw on at once; it can never exceed"
    " the length of the imagine.models list. 0 or 1 turns -n off. Each"
    " model is a render (billed, for a cloud one) and takes an in-flight"
    " slot of its own" },
  { "plugin.imagine.prompt_prepend_file", KV_STR, "",
    "Path to a .txt file whose contents are prepended (as a style preamble)"
    " to every imagine prompt; the bot tier may override" },
};

// -----------------------------------------------------------------------
// Per-bot KV contributor
// -----------------------------------------------------------------------
//
// Registered with core (bot_kv_contributor_register) so every bot instance
// grows its own imagine.* override keys, mirroring the ask plugin. Only the
// policy knobs cascade; hosting and queue shape stay plugin-global.

// Stable per-plugin address used as the KV-contributor registration cookie.
static const char imagine_kv_cookie;

// Split an imagine.models value into `out`, in order. FAIL, with `why`
// filled, when the list is longer than IMG_MODELS_MAX, names a model twice,
// or carries a name too long to be a registry one. `out` then holds the
// entries before the fault, which is what a value that reached the
// database past the set-time check is used as.
static bool
imagine_models_parse(const char *csv, img_models_t *out, char *why,
    size_t why_sz)
{
  char  scratch[KV_STR_SZ];
  char *save;

  out->n = 0;
  strlcpy(scratch, csv != NULL ? csv : "", sizeof scratch);

  for(char *tok = strtok_r(scratch, ", \t", &save); tok != NULL;
      tok = strtok_r(NULL, ", \t", &save))
  {
    if(out->n == IMG_MODELS_MAX)
    {
      snprintf(why, why_sz, "at most %d models", IMG_MODELS_MAX);
      return(FAIL);
    }

    for(uint32_t i = 0; i < out->n; i++)
      if(strcasecmp(out->name[i], tok) == 0)
      {
        snprintf(why, why_sz, "'%s' is listed twice", tok);
        return(FAIL);
      }

    if(strlcpy(out->name[out->n], tok, sizeof out->name[0])
        >= sizeof out->name[0])
    {
      snprintf(why, why_sz, "'%.40s…' is too long to be a model name", tok);
      return(FAIL);
    }

    out->n++;
  }

  return(SUCCESS);
}

// `set kv` refuses a list naming anything that is not a registered image
// model (board #104): 'flux2' sat in the old plugin.imagine.default for six
// days behind per-bot overrides, and only `show imagine` knew. A DISABLED
// model passes, as it does for !ask: !imagine skips it at request time, and
// switching it back on should not mean re-typing every list it was in.
// Empty passes — it is how the plugin tier ships and how the bot inherits.
static bool
imagine_models_check(const char *key, const char *val, char *why,
    size_t why_sz, void *data)
{
  img_models_t list;
  llm_kind_t   kind;

  (void)key;
  (void)data;

  if(imagine_models_parse(val, &list, why, why_sz) != SUCCESS)
    return(false);

  for(uint32_t i = 0; i < list.n; i++)
  {
    // llm_model_kind uses SUCCESS(=false)/FAIL(=true), and finds a model
    // whether or not it is enabled — llm_model_exists does not.
    if(llm_model_kind(list.name[i], &kind) == SUCCESS
        && kind == LLM_KIND_IMAGE)
      continue;

    snprintf(why, why_sz, "'%s' is not a registered image model"
        " (show llm lists them)", list.name[i]);
    return(false);
  }

  return(true);
}

// Every per-bot key registers as "inherit" — empty or "*" — and none is a
// copy of the plugin value. A copy taken at bot creation never hears of a
// later change to the plugin tier: karan went on naming a disabled flux2k
// while the plugin tier had moved to noctq4.
static void
imagine_kv_bot_cb(const char *botname, void *user)
{
  char key[KV_KEY_SZ];

  (void)user;

  snprintf(key, sizeof(key), "bot.%s.imagine.models", botname);
  kv_register(key, KV_STR, "", NULL, NULL,
      "Per-bot imagine models, in order of preference (empty inherits"
      " plugin.imagine.models)");
  kv_set_check(key, imagine_models_check, NULL);

  snprintf(key, sizeof(key), "bot.%s.imagine.allow", botname);
  kv_register(key, KV_STR, "*", NULL, NULL,
      "Per-bot imagine allowlist ('*' = inherit; else narrows plugin tier)");

  snprintf(key, sizeof(key), "bot.%s.imagine.size", botname);
  kv_register(key, KV_STR, "", NULL, NULL,
      "Per-bot image size for imagine (empty inherits plugin.imagine.size)");

  snprintf(key, sizeof(key), "bot.%s.imagine.prompt_prepend_file", botname);
  kv_register(key, KV_STR, "", NULL, NULL,
      "Per-bot style-prepend path for imagine (empty inherits plugin default)");
}

// -----------------------------------------------------------------------
// Resolution helpers
// -----------------------------------------------------------------------

// Read bot.<bot>.imagine.<suffix>, or NULL if bot_name is absent.
static const char *
imagine_kv_bot(const char *bot_name, const char *suffix)
{
  char key[KV_KEY_SZ];

  if(bot_name == NULL)
    return(NULL);

  snprintf(key, sizeof(key), "bot.%s.imagine.%s", bot_name, suffix);
  return(kv_get_str(key));
}

// True iff `model` is a whole comma/space-separated token of `csv`.
static bool
imagine_csv_contains(const char *csv, const char *model)
{
  char  scratch[KV_STR_SZ];
  char *save;

  snprintf(scratch, sizeof(scratch), "%s", csv);

  for(char *tok = strtok_r(scratch, ", \t", &save); tok != NULL;
      tok = strtok_r(NULL, ", \t", &save))
    if(strcasecmp(tok, model) == 0)
      return(true);

  return(false);
}

// A tier that imposes no restriction at all: unset, empty, or "*".
static bool
imagine_tier_open(const char *csv)
{
  return(csv == NULL || csv[0] == '\0' || strcmp(csv, "*") == 0);
}

// A single allowlist tier admits `model` when it imposes no restriction
// or explicitly lists it.
static bool
imagine_tier_admits(const char *csv, const char *model)
{
  if(imagine_tier_open(csv))
    return(true);

  return(imagine_csv_contains(csv, model));
}

// Resolve one cascading knob, bot tier first, recording both the winning
// value and the key that produced it. The key is spelled here rather than
// borrowed from imagine_kv_bot because the winner has to survive the call,
// and that one builds its key on the stack.
static void
imagine_tier_resolve(const char *bot_name, const char *suffix,
    imagine_tiered_t *out)
{
  const char *v;

  out->value  = NULL;
  out->key[0] = '\0';

  if(bot_name != NULL)
  {
    snprintf(out->key, sizeof(out->key), "bot.%s.imagine.%s", bot_name,
        suffix);
    v = kv_get_str(out->key);

    if(v != NULL && v[0] != '\0')
    {
      out->value = v;
      return;
    }
  }

  snprintf(out->key, sizeof(out->key), "plugin.imagine.%s", suffix);
  v = kv_get_str(out->key);

  if(v != NULL && v[0] != '\0')
  {
    out->value = v;
    return;
  }

  out->key[0] = '\0';
}

// Populate `s` for a request on bot_name, which may be absent.
static void
imagine_scope_resolve(const char *bot_name, imagine_scope_t *s)
{
  memset(s, 0, sizeof(*s));

  imagine_tier_resolve(bot_name, "models", &s->models);

  // A FAIL here is a value that reached the database without passing
  // imagine_models_check; the entries before the fault are still the
  // operator's order, and the card shows the list as resolved.
  (void)imagine_models_parse(s->models.value, &s->list, NULL, 0);

  s->allow_plugin = kv_get_str("plugin.imagine.allow");
  s->allow_bot    = imagine_kv_bot(bot_name, "allow");

  imagine_tier_resolve(bot_name, "size", &s->size);
}

// Resolve the effective style-prepend path (bot tier, then plugin) and
// slurp it into `buf` (NUL-terminated, truncated to `cap`, trailing
// newlines trimmed). Returns SUCCESS with buf populated, else FAIL with
// buf[0] == '\0'. Read fresh each call so file edits take effect live.
static bool
imagine_read_prepend(const char *bot_name, char *buf, size_t cap)
{
  imagine_tiered_t path;
  FILE            *fp;
  size_t           n;

  if(cap == 0)
    return(FAIL);

  buf[0] = '\0';

  imagine_tier_resolve(bot_name, "prompt_prepend_file", &path);

  if(path.value == NULL)
    return(FAIL);

  fp = fopen(path.value, "r");

  if(fp == NULL)
  {
    clam(CLAM_DEBUG, IMG_CMD_CTX, "prepend file unreadable: '%s'",
        path.value);
    return(FAIL);
  }

  n = fread(buf, 1, cap - 1, fp);
  fclose(fp);
  buf[n] = '\0';

  while(n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r'))
    buf[--n] = '\0';

  return(n > 0 ? SUCCESS : FAIL);
}

// The allowlist half of the gate, for a model already known to exist and
// to be of the right kind. It is split out because llm_model_iterate runs
// its callback under the registry's read lock, so a row collected there
// must be gated without calling back into the engine.
static bool
imagine_allowed(const char *model, const imagine_scope_t *s)
{
  // A model on the resolved list is always reachable, even where the
  // allowlists omit it — a bot can always run its own configuration.
  for(uint32_t i = 0; i < s->list.n; i++)
    if(strcasecmp(model, s->list.name[i]) == 0)
      return(true);

  // Intersection: both tiers must admit the model.
  return(imagine_tier_admits(s->allow_plugin, model) &&
         imagine_tier_admits(s->allow_bot,    model));
}

// Gate a model for !imagine: it must exist, be an image model (chat/embed
// models stay unreachable even under "*"), and either be on the resolved
// list (always self-allowed) or survive the intersection of the allow
// tiers.
static bool
imagine_model_ok(const char *model, const imagine_scope_t *s)
{
  llm_kind_t kind;

  if(model == NULL || model[0] == '\0')
    return(false);

  if(!llm_model_exists(model))
    return(false);

  // llm_model_kind uses SUCCESS(=false)/FAIL(=true), unlike llm_model_exists
  // which returns a natural bool — compare against SUCCESS explicitly.
  if(llm_model_kind(model, &kind) != SUCCESS || kind != LLM_KIND_IMAGE)
    return(false);

  return(imagine_allowed(model, s));
}

// -----------------------------------------------------------------------
// The queue
// -----------------------------------------------------------------------
//
// Two lists under one lock: a pending FIFO, and the set of requests
// currently in flight. A request is in exactly one of them from the moment
// the handler enqueues it until its completion frees it, which is what
// makes a per-caller quota simply "count your nodes in both".
//
// Nothing here ever blocks a caller. The handler appends and pumps; the
// pump submits while there are free slots; the engine's curl worker calls
// imagine_done, which replies, unlinks, and pumps again. img_lock is never
// held across a cmd_reply, a KV read, or a submit.

static pthread_mutex_t img_lock      = PTHREAD_MUTEX_INITIALIZER;
static img_req_t      *img_queue_head = NULL;   // next to submit
static img_req_t      *img_queue_tail = NULL;
static img_req_t      *img_active     = NULL;   // in-flight set (unordered)
static uint32_t        img_depth      = 0;      // queued, excluding in flight
static uint32_t        img_active_n   = 0;      // in flight
static uint32_t        img_id_seq     = 0;      // monotonic within a busy period

// A KV knob that must never be zero, since zero would stall the pump or
// deny every caller.
static uint32_t
imagine_kv_count(const char *key, uint32_t fallback)
{
  uint32_t v = (uint32_t)kv_get_uint(key);

  return(v > 0 ? v : fallback);
}

// Reply to the user who made request r. r->ctx.msg already points at the
// embedded method_msg copy, so this is valid on any thread once the
// originating dispatch frame is gone.
static void
imagine_reply(const img_req_t *r, const char *text)
{
  cmd_reply(&r->ctx, text);
}

// The queue identity of a caller: their authenticated username, or the one
// shared anonymous bucket. Callers must copy the result — for the anonymous
// case it is a string literal, for the other it is ctx-lifetime.
static const char *
imagine_owner_of(const cmd_ctx_t *ctx)
{
  if(ctx->username != NULL && ctx->username[0] != '\0')
    return(ctx->username);

  return(IMG_ANON_OWNER);
}

// Whether `g` already has a leg in the lists ahead of `stop`, so it was
// counted there. Caller holds img_lock.
static bool
imagine_group_seen_locked(const img_group_t *g, const img_req_t *stop)
{
  for(const img_req_t *r = img_active; r != NULL; r = r->next)
  {
    if(r == stop)
      return(false);

    if(r->group == g)
      return(true);
  }

  for(const img_req_t *r = img_queue_head; r != NULL && r != stop;
      r = r->next)
    if(r->group == g)
      return(true);

  return(false);
}

// How many requests `owner` holds across both lists: a fan-out's legs are
// one request between them, so `-n` spends the quota once. The lists are a
// handful of entries, which is what makes the rescan affordable. Caller
// holds img_lock.
static uint32_t
imagine_owner_count_locked(const char *owner)
{
  uint32_t n = 0;

  for(const img_req_t *r = img_active; r != NULL; r = r->next)
    if(strcasecmp(r->owner, owner) == 0
        && !imagine_group_seen_locked(r->group, r))
      n++;

  for(const img_req_t *r = img_queue_head; r != NULL; r = r->next)
    if(strcasecmp(r->owner, owner) == 0
        && !imagine_group_seen_locked(r->group, r))
      n++;

  return(n);
}

// Record and free a group nobody holds any more. A request refused at
// admission has no `asked`, and is not history.
static void
imagine_group_end(img_group_t *g)
{
  if(g->hist.asked != 0)
    imagine_history_add(&g->hist);

  mem_free(g);
}

// Free one leg, and its group with the last of them. Caller must NOT hold
// img_lock. Taken from the in-flight set if it is there; a leg that never
// reached it (refused at admission) is simply not found.
static void
imagine_retire(img_req_t *r)
{
  img_req_t  **link;
  img_group_t *g = r->group;
  bool         last;

  pthread_mutex_lock(&img_lock);

  for(link = &img_active; *link != NULL; link = &(*link)->next)
    if(*link == r)
    {
      *link = r->next;
      r->next = NULL;
      img_active_n--;
      break;
    }

  if(r->drew)
  {
    if(g->hist.drawn++ > 0)
      strlcat(g->hist.models, ",", sizeof g->hist.models);

    strlcat(g->hist.models, r->models.name[r->cur], sizeof g->hist.models);
  }

  if(r->begin != 0 && time(NULL) - r->begin > (time_t)g->hist.secs)
    g->hist.secs = (uint32_t)(time(NULL) - r->begin);

  last = --g->refs == 0;
  pthread_mutex_unlock(&img_lock);

  mem_free(r);

  if(last)
    imagine_group_end(g);
}

// Hand r to the inference engine. On SUCCESS the request owns r and
// imagine_done fires exactly once on a curl worker — r must not be touched
// again here. On FAIL no callback will ever fire and r is still ours.
static bool
imagine_submit_one(img_req_t *r)
{
  llm_image_params_t params;

  params      = (llm_image_params_t){ 0 };
  params.n    = 1;
  params.size = (r->size[0] != '\0') ? r->size : NULL;

  // The first submit only: the caller waits for the whole walk down the
  // list, so the elapsed time it is shown is the whole walk too.
  if(r->begin == 0)
    r->begin = time(NULL);

  // llm_image_submit uses SUCCESS(=false)/FAIL(=true); a plain
  // `!llm_image_submit(...)` inverts the test and would free r out from
  // under a live request.
  if(llm_image_submit(r->models.name[r->cur], &params, r->prompt,
      imagine_done, r) != SUCCESS)
    return(FAIL);

  return(SUCCESS);
}

// Move r on to the first candidate no leg of its group holds, and claim
// it. FAIL: every model on the list is spoken for, and r stays where it was.
// For an ordinary !imagine that is simply the next one down the list.
static bool
imagine_advance(img_req_t *r)
{
  img_group_t *g = r->group;

  pthread_mutex_lock(&img_lock);

  for(uint32_t i = 0; i < r->models.n; i++)
    if((g->claimed & (1U << i)) == 0)
    {
      g->claimed |= 1U << i;
      r->cur      = i;
      pthread_mutex_unlock(&img_lock);
      return(SUCCESS);
    }

  pthread_mutex_unlock(&img_lock);
  return(FAIL);
}

// Record what the candidate on the wire came back with, for the line that
// says why a later one drew the image. Only r's owner writes or reads
// `tried`.
static void
imagine_tried_add(img_req_t *r, const char *what)
{
  if(r->tried[0] != '\0')
    strlcat(r->tried, " · ", sizeof r->tried);

  strlcat(r->tried, r->models.name[r->cur], sizeof r->tried);
  strlcat(r->tried, " ", sizeof r->tried);
  strlcat(r->tried, what, sizeof r->tried);
}

// Whether r's current model may take one more render: its
// llm.model.<name>.max_running against the legs already rendering on it,
// r itself not counted. Caller holds img_lock.
static bool
imagine_room_locked(const img_req_t *r)
{
  const char *model = r->models.name[r->cur];
  uint32_t    limit = r->limit[r->cur];
  uint32_t    busy  = 0;

  if(limit == 0)
    return(true);

  for(const img_req_t *a = img_active; a != NULL; a = a->next)
    if(a != r && strcmp(a->models.name[a->cur], model) == 0)
      busy++;

  return(busy < limit);
}

// Put in-flight leg r back at the head of the FIFO when its current model
// is full, so the slot it held goes to someone whose model has room and r
// goes first once its own frees. TRUE when it parked. Caller must NOT hold
// img_lock.
static bool
imagine_park_if_full(img_req_t *r)
{
  img_req_t **link;

  pthread_mutex_lock(&img_lock);

  if(imagine_room_locked(r))
  {
    pthread_mutex_unlock(&img_lock);
    return(false);
  }

  for(link = &img_active; *link != NULL; link = &(*link)->next)
    if(*link == r)
    {
      *link = r->next;
      img_active_n--;
      break;
    }

  r->next        = img_queue_head;
  img_queue_head = r;

  if(img_queue_tail == NULL)
    img_queue_tail = r;

  img_depth++;
  pthread_mutex_unlock(&img_lock);
  return(true);
}

// Submit in-flight leg r on its current candidate, walking on past any the
// engine refuses on the spot — one switched off since enqueue — and parking
// it when the candidate it lands on is full. Only SENT hands r to the
// engine; on either of the others r is still ours (img_submit_t).
static img_submit_t
imagine_submit_from(img_req_t *r)
{
  for(;;)
  {
    if(imagine_park_if_full(r))
      return(IMG_SUB_PARKED);

    if(imagine_submit_one(r) == SUCCESS)
      return(IMG_SUB_SENT);

    imagine_tried_add(r, "unavailable");

    if(imagine_advance(r) != SUCCESS)
      return(IMG_SUB_NONE);
  }
}

// Whether a failure is the model's to own, so the next candidate may take
// the same prompt — the rule !ask uses (ask_failure_moves_on), and for the
// same reason. A 400 is about the request: the prompt, a size, and for a
// cloud model a content refusal, which the next model would refuse too, on
// somebody else's bill. Auth, an account out of credit (402), a missing
// model, a timeout and a rate limit are the model's. No status at all is a
// transfer that never got an answer, and a 2xx here is a body that could
// not be read.
// ⚠ A free key answers every image model 429 (a billing fact, AGENTS.md):
// that moves on too, after the engine's own retries — so a free-key model
// ahead of a paid one costs the whole retry ladder on every request.
static bool
imagine_failure_moves_on(long status)
{
  if(status < 400 || status >= 500)
    return(true);

  switch(status)
  {
    case 401:
    case 402:
    case 403:
    case 404:
    case 408:
    case 429:
      return(true);

    default:
      return(false);
  }
}

// Fill every free slot from the FIFO: the first entry whose model has room,
// in order, so a render waiting on a busy B70 does not hold up a cloud one
// behind it. Safe to call from any thread with img_lock unheld; a request
// that fails to submit synchronously is reported, dropped, and the drain
// continues.
static void
imagine_pump(void)
{
  for(;;)
  {
    img_req_t  *r;
    img_req_t  *prev = NULL;
    uint32_t    max_running;
    char        line[IMG_CMD_REPLY_SZ];

    // Read the knob outside the lock: KV has a lock of its own and this
    // one is never held across another.
    max_running = imagine_kv_count("plugin.imagine.max_running", 1);

    pthread_mutex_lock(&img_lock);

    r = img_active_n < max_running ? img_queue_head : NULL;

    while(r != NULL && !imagine_room_locked(r))
    {
      prev = r;
      r    = r->next;
    }

    if(r == NULL)
    {
      // Fully idle: restart numbering so a quiet channel sees #1 again
      // rather than #4711.
      if(img_queue_head == NULL && img_active_n == 0)
        img_id_seq = 0;

      pthread_mutex_unlock(&img_lock);
      return;
    }

    if(prev != NULL)
      prev->next = r->next;
    else
      img_queue_head = r->next;

    if(img_queue_tail == r)
      img_queue_tail = prev;

    img_depth--;

    r->next    = img_active;
    img_active = r;
    img_active_n++;

    pthread_mutex_unlock(&img_lock);

    // A leg that parked went back to the head; the scan above walks past
    // it until its model frees, so the loop cannot spin on it.
    if(imagine_submit_from(r) != IMG_SUB_NONE)
      continue;

    snprintf(line, sizeof(line),
        "imagine #%u: nothing would take the prompt — %s", r->id, r->tried);
    imagine_reply(r, line);
    imagine_retire(r);
  }
}

// -----------------------------------------------------------------------
// Completion
// -----------------------------------------------------------------------

// Write `len` bytes to <dir>/<filename>. Returns SUCCESS or FAIL.
static bool
imagine_write_file(const char *dir, const char *filename,
    const void *bytes, size_t len)
{
  char   path[IMG_FULLPATH_SZ];
  FILE  *fp;
  size_t wrote;

  snprintf(path, sizeof(path), "%s/%s", dir, filename);

  fp = fopen(path, "wb");

  if(fp == NULL)
  {
    clam(CLAM_WARN, IMG_CMD_CTX, "cannot open '%s' for write", path);
    return(FAIL);
  }

  wrote = fwrite(bytes, 1, len, fp);

  if(fclose(fp) != 0 || wrote != len)
  {
    clam(CLAM_WARN, IMG_CMD_CTX, "short write to '%s' (%zu/%zu)",
        path, wrote, len);
    return(FAIL);
  }

  return(SUCCESS);
}

// The served file extension, decided by the bytes themselves.
//
// The response MIME cannot be trusted here: the OpenAI image schema has no
// field for it, so the engine reports a flat "image/png" for every
// provider — and Gemini answers this endpoint with JPEG. Naming a JPEG
// .png leaves browsers to sniff their way out of our mistake, so we sniff
// first and let the magic number name the file. `mime` is consulted only
// when the payload is something none of these signatures cover.
static const char *
imagine_ext_for(const void *bytes, size_t len, const char *mime)
{
  const unsigned char *b = bytes;

  if(len >= 8 && memcmp(b, "\x89PNG\r\n\x1a\n", 8) == 0)
    return("png");

  if(len >= 3 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF)
    return("jpg");

  if(len >= 12 && memcmp(b, "RIFF", 4) == 0 && memcmp(b + 8, "WEBP", 4) == 0)
    return("webp");

  if(len >= 6 && memcmp(b, "GIF8", 4) == 0)
    return("gif");

  if(mime != NULL && (strstr(mime, "jpeg") != NULL
      || strstr(mime, "jpg") != NULL))
    return("jpg");

  if(mime != NULL && strstr(mime, "webp") != NULL)
    return("webp");

  return("png");
}

// Runs on a curl worker thread: decode the base64 image, persist it, reply
// with the public URL, then release the slot and pump the next request.
static void
imagine_done(const llm_image_response_t *resp)
{
  img_req_t *r = (img_req_t *)resp->user_data;
  char       line[IMG_CMD_REPLY_SZ];
  char       filename[IMG_FILENAME_SZ];
  uuid_t     uu;
  char       uuid_str[NAMESPACE_UUID_SZ];
  void      *bytes;
  size_t     decoded = 0;
  long       elapsed;

  elapsed = (long)(time(NULL) - r->begin);

  if(!resp->ok || resp->b64 == NULL || resp->b64_len == 0)
  {
    const char *err = resp->error != NULL ? resp->error : "no image returned";
    char        what[24];

    if(resp->http_status > 0)
      snprintf(what, sizeof(what), "%ld", resp->http_status);
    else
      strlcpy(what, "no reply", sizeof what);

    imagine_tried_add(r, what);

    // On to the next candidate when the failure was the model's. On
    // SUCCESS the engine owns r again and this completion is over — r may
    // already be inside a second imagine_done on another worker.
    if(imagine_failure_moves_on(resp->http_status)
        && imagine_advance(r) == SUCCESS)
    {
      img_submit_t sub = imagine_submit_from(r);

      // SENT: the engine owns r again and this completion is over.
      // PARKED: r waits in the FIFO for its model, and the slot it gave
      // up goes to the next entry that can use it.
      if(sub == IMG_SUB_SENT)
        return;

      if(sub == IMG_SUB_PARKED)
      {
        imagine_pump();
        return;
      }
    }

    // One model tried: its own error, as before lists existed — unless
    // other images are arriving beside it, when the line has to say whose
    // error it is. More: who said what, then the last error in full.
    if(strstr(r->tried, " · ") == NULL && r->group->legs == 1)
      snprintf(line, sizeof(line), "imagine #%u failed: %s", r->id, err);
    else
      snprintf(line, sizeof(line), "imagine #%u failed: %s — %s", r->id,
          r->tried, err);

    imagine_reply(r, line);
    goto cleanup;
  }

  // Decode into a buffer sized at the base64 length — the decoded payload
  // is always ~3/4 of that, so this comfortably fits.
  bytes = mem_alloc(IMG_CMD_CTX, "img", resp->b64_len);

  if(util_b64_decode(resp->b64, resp->b64_len, bytes, resp->b64_len,
      &decoded) != SUCCESS || decoded == 0)
  {
    snprintf(line, sizeof(line),
        "imagine #%u: could not decode the returned image", r->id);
    imagine_reply(r, line);
    mem_free(bytes);
    goto cleanup;
  }

  uuid_generate(uu);
  uuid_unparse_lower(uu, uuid_str);
  snprintf(filename, sizeof(filename), "imagine-%s.%s", uuid_str,
      imagine_ext_for(bytes, decoded, resp->mime));

  if(imagine_write_file(r->output_dir, filename, bytes, decoded) != SUCCESS)
  {
    snprintf(line, sizeof(line),
        "imagine #%u: could not save the generated image", r->id);
    imagine_reply(r, line);
    mem_free(bytes);
    goto cleanup;
  }

  mem_free(bytes);

  {
    // The URL alone can outrun a status line, so it gets a buffer sized
    // for the configured base rather than the reply width. The model is
    // the registry name — the token -m takes, so the caller can ask again.
    // When a later candidate drew it, the same bracket says what the ones
    // before it answered: a reader weighs an image by who made it, and one
    // line keeps the link a single click.
    char url[IMG_URL_LINE_SZ];

    if(r->tried[0] != '\0')
      snprintf(url, sizeof(url), "[#%u %s %lds " CLR_GRAY "— %s" CLR_RESET
          "] %s/%s", r->id, r->models.name[r->cur], elapsed, r->tried,
          r->public_base, filename);
    else
      snprintf(url, sizeof(url), "[#%u %s %lds] %s/%s", r->id,
          r->models.name[r->cur], elapsed, r->public_base, filename);

    imagine_reply(r, url);
    r->drew = true;
  }

cleanup:
  imagine_retire(r);
  imagine_pump();
}

// -----------------------------------------------------------------------
// Argument parsing
// -----------------------------------------------------------------------

// Append one whitespace-separated token to the prompt buffer with a single
// leading space before every token but the first. Silently drops tokens
// that would overflow.
static void
imagine_prompt_append(char *prompt, size_t cap, size_t *len, const char *tok)
{
  int wrote;

  if(*len >= cap)
    return;

  wrote = snprintf(prompt + *len, cap - *len, "%s%s",
      *len > 0 ? " " : "", tok);

  if(wrote > 0)
    *len += (size_t)wrote < cap - *len ? (size_t)wrote : cap - *len - 1;
}

// A whole decimal token, as -n takes it. Bounds are the caller's.
static bool
imagine_parse_count(const char *tok, uint32_t *out)
{
  char          *end;
  unsigned long  v;

  if(tok[0] < '0' || tok[0] > '9')
    return(FAIL);

  errno = 0;
  v     = strtoul(tok, &end, 10);

  if(errno != 0 || *end != '\0' || v > UINT32_MAX)
    return(FAIL);

  *out = (uint32_t)v;
  return(SUCCESS);
}

// Split the raw argument string into the optional "-m <model>" and
// "-n <count>" selections and the residual prompt. Each is consumed on its
// first occurrence; a trailing flag with no following token is dropped.
// "-n" is a flag only when a number follows it — otherwise both words are
// prompt, as any other dash-word is.
static void
imagine_parse_flags(const char *args, char *model, size_t model_cap,
    char *prompt, size_t prompt_cap, bool *have_model, uint32_t *n,
    bool *have_n)
{
  char   scratch[METHOD_TEXT_SZ];
  char  *save;
  size_t plen = 0;

  snprintf(scratch, sizeof(scratch), "%s", args);
  model[0]    = '\0';
  prompt[0]   = '\0';
  *have_model = false;
  *have_n     = false;

  for(char *tok = strtok_r(scratch, " \t", &save); tok != NULL;
      tok = strtok_r(NULL, " \t", &save))
  {
    if(!*have_model && strcmp(tok, "-m") == 0)
    {
      char *m = strtok_r(NULL, " \t", &save);

      if(m == NULL)
        continue;                    // trailing "-m" with no value: drop

      snprintf(model, model_cap, "%s", m);
      *have_model = true;
      continue;
    }

    if(!*have_n && strcmp(tok, "-n") == 0)
    {
      char *c = strtok_r(NULL, " \t", &save);

      if(c == NULL)
        continue;                    // trailing "-n" with no value: drop

      if(imagine_parse_count(c, n) == SUCCESS)
      {
        *have_n = true;
        continue;
      }

      imagine_prompt_append(prompt, prompt_cap, &plen, tok);
      tok = c;                       // not a count: both words are prompt
    }

    imagine_prompt_append(prompt, prompt_cap, &plen, tok);
  }
}

// -----------------------------------------------------------------------
// Command handlers
// -----------------------------------------------------------------------

// The candidates for one request, into `out`. With `-m` that is the one
// model named, or a refusal. Without it, every entry of the resolved list
// that is usable, in order: one that is disabled or unregistered is skipped
// rather than refused, since the next one may serve. `why` is filled only
// on FAIL.
static bool
imagine_pick_models(bool have_model, const char *picked,
    const imagine_scope_t *s, img_models_t *out, char *why, size_t why_sz)
{
  out->n = 0;
  why[0] = '\0';

  if(have_model)
  {
    if(!imagine_model_ok(picked, s))
    {
      snprintf(why, why_sz,
          "unknown or unavailable model '%s' — try show imagine", picked);
      return(FAIL);
    }

    strlcpy(out->name[0], picked, sizeof out->name[0]);
    out->n = 1;
    return(SUCCESS);
  }

  if(s->list.n == 0)
  {
    strlcpy(why, "imagine: no model configured — set plugin.imagine.models",
        why_sz);
    return(FAIL);
  }

  for(uint32_t i = 0; i < s->list.n; i++)
    if(imagine_model_ok(s->list.name[i], s))
      strlcpy(out->name[out->n++], s->list.name[i], sizeof out->name[0]);

  if(out->n > 0)
    return(SUCCESS);

  snprintf(why, why_sz, "imagine: every model on the list is disabled or"
      " unregistered — try show imagine");
  return(FAIL);
}

// Whether `-n` may run here: FAIL, with `why` filled, when it is switched
// off, combined with -m, or out of range. The bound is the plugin's
// max_parallel and the length of the list as configured — a model that is
// down changes how many draw, not what a caller may type.
static bool
imagine_check_count(bool have_model, uint32_t n, const imagine_scope_t *s,
    char *why, size_t why_sz)
{
  uint32_t max_parallel = (uint32_t)kv_get_uint("plugin.imagine.max_parallel");
  uint32_t bound;

  if(have_model)
  {
    strlcpy(why, "imagine: -m names one model and -n draws on several — use"
        " one or the other", why_sz);
    return(FAIL);
  }

  if(max_parallel <= 1)
  {
    strlcpy(why, "imagine: -n is turned off here"
        " (plugin.imagine.max_parallel)", why_sz);
    return(FAIL);
  }

  bound = max_parallel < s->list.n ? max_parallel : s->list.n;

  if(bound < 2)
  {
    strlcpy(why, "imagine: -n needs two models on the list, and it has one",
        why_sz);
    return(FAIL);
  }

  if(n < 2 || n > bound)
  {
    snprintf(why, why_sz, "imagine: -n takes 2 to %u here", bound);
    return(FAIL);
  }

  return(SUCCESS);
}

static void
imagine_cmd_handler(const cmd_ctx_t *ctx)
{
  img_req_t      *r;
  img_req_t      *leg[IMG_MODELS_MAX];
  img_group_t    *g;
  const char     *bot_name;
  const char     *output_dir;
  const char     *public_base;
  imagine_scope_t scope;
  img_models_t    models;
  char            picked[IMG_MODEL_SZ];
  char            prompt[IMG_PROMPT_SZ];
  char            prepend[IMG_PREPEND_SZ];
  char            reply[IMG_CMD_REPLY_SZ];
  bool            have_model;
  bool            anon;
  uint32_t        quota;
  uint32_t        held;
  uint32_t        max_queue;
  uint32_t        ahead = 0;
  uint32_t        waiting_n;
  bool            last;
  uint32_t        legs  = 1;
  uint32_t        n     = 0;
  uint32_t        id;
  bool            have_n;
  bool            captured;
  char            names[IMG_MODELS_MAX * (IMG_MODEL_SZ + 4)];

  static const char usage[] =
      "Usage: imagine [-m <model> | -n <count>] <prompt>"
      "  ·  show imagine for the setup";

  if(ctx->args == NULL || ctx->args[0] == '\0')
  {
    cmd_reply(ctx, usage);
    return;
  }

  imagine_parse_flags(ctx->args, picked, sizeof(picked),
      prompt, sizeof(prompt), &have_model, &n, &have_n);

  if(prompt[0] == '\0')
  {
    cmd_reply(ctx, usage);
    return;
  }

  bot_name = (ctx->bot != NULL) ? bot_inst_name(ctx->bot) : NULL;
  imagine_scope_resolve(bot_name, &scope);

  if(have_n && imagine_check_count(have_model, n, &scope, reply,
      sizeof(reply)) != SUCCESS)
  {
    cmd_reply(ctx, reply);
    return;
  }

  if(imagine_pick_models(have_model, picked, &scope, &models, reply,
      sizeof(reply)) != SUCCESS)
  {
    cmd_reply(ctx, reply);
    return;
  }

  // As many legs as were asked for and the list can still field: a model
  // that is down was dropped by the pick, and fewer images beat none.
  if(have_n)
    legs = n < models.n ? n : models.n;

  // Hosting must be configured for a URL to be servable.
  output_dir  = kv_get_str("plugin.imagine.output_dir");
  public_base = kv_get_str("plugin.imagine.public_base");

  if(output_dir == NULL || output_dir[0] == '\0'
      || public_base == NULL || public_base[0] == '\0')
  {
    cmd_reply(ctx, "imagine: image hosting is not configured "
        "(set plugin.imagine.output_dir and plugin.imagine.public_base)");
    return;
  }

  g = mem_alloc(IMG_CMD_CTX, "group", sizeof(*g));
  imagine_history_who(ctx, &g->hist);
  strlcpy(g->hist.prompt, prompt, sizeof g->hist.prompt);

  // Fold an optional style preamble into the prompt (bot tier first).
  // A truncated prompt beats a clobbered buffer, so snprintf caps it.
  if(imagine_read_prepend(bot_name, prepend, sizeof(prepend))
      == SUCCESS)
  {
    char merged[IMG_PROMPT_SZ];

    if(snprintf(merged, sizeof(merged), "%s %s", prepend, prompt)
        >= (int)sizeof(merged))
      clam(CLAM_WARN, IMG_CMD_CTX,
          "style preamble and prompt exceed %zu bytes — prompt clipped",
          sizeof(merged));

    strlcpy(prompt, merged, sizeof(prompt));
  }

  r = mem_alloc(IMG_CMD_CTX, "req", sizeof(*r));
  memset(r, 0, sizeof(*r));
  r->ctx = *ctx;

  if(ctx->msg != NULL)
    r->msg = *ctx->msg;

  // A captured dispatch (the chat bridge running /imagine for a persona)
  // has its output retold in the persona's own words, and a retelling
  // cannot carry a link: the persona is told never to quote a tool. So
  // only what is said NOW goes to the capture — the acknowledgement
  // below — and everything the render says later, link or failure,
  // goes to the room verbatim. Clearing the id here rather than relying
  // on the capture having closed is what makes that independent of how
  // long the render takes.
  captured            = ctx->msg != NULL && ctx->msg->reply_sink_id != 0;
  r->msg.reply_sink_id = 0;

  r->ctx.msg      = &r->msg;
  r->ctx.args     = NULL;
  r->ctx.username = NULL;
  r->ctx.parsed   = NULL;
  r->ctx.data     = NULL;

  strlcpy(r->owner,       imagine_owner_of(ctx), sizeof r->owner);
  strlcpy(r->prompt,      prompt,                sizeof r->prompt);
  strlcpy(r->output_dir,  output_dir,            sizeof r->output_dir);
  strlcpy(r->public_base, public_base,           sizeof r->public_base);
  r->models = models;

  if(scope.size.value != NULL)
    strlcpy(r->size, scope.size.value, sizeof r->size);

  // Each candidate's own at-once limit, read here because the pump reads it
  // under img_lock. A model registered after enqueue simply has none.
  for(uint32_t i = 0; i < models.n; i++)
  {
    char key[KV_KEY_SZ];

    snprintf(key, sizeof(key), "llm.model.%s.max_running", models.name[i]);
    r->limit[i] = (uint32_t)kv_get_uint(key);
  }

  // The legs: one copy of the request per model, each starting on its own
  // entry of the list. The group claims those entries up front, so a leg
  // that has to move on can only take a model nobody is drawing on.
  g->legs    = legs;
  g->hist.legs = legs;
  g->refs    = legs;
  g->claimed = (1U << legs) - 1;         // legs <= IMG_MODELS_MAX < 32
  r->group   = g;
  r->cur     = 0;
  leg[0]     = r;

  for(uint32_t i = 1; i < legs; i++)
  {
    leg[i]      = mem_alloc(IMG_CMD_CTX, "req", sizeof(*r));
    *leg[i]     = *r;
    leg[i]->cur = i;
  }

  // Every knob this request needs is read before the lock is taken: KV has
  // a lock of its own, and img_lock is never held across it.
  anon         = (strcasecmp(r->owner, IMG_ANON_OWNER) == 0);
  quota        = imagine_kv_count(anon ? "plugin.imagine.max_per_anonymous"
                                       : "plugin.imagine.max_per_user", 1);
  max_queue    = (uint32_t)kv_get_uint("plugin.imagine.max_queue");

  pthread_mutex_lock(&img_lock);

  held = imagine_owner_count_locked(r->owner);

  if(held >= quota)
  {
    pthread_mutex_unlock(&img_lock);

    if(anon)
      snprintf(reply, sizeof(reply),
          "imagine: %u request%s already running for unidentified users — "
          "identify yourself for your own slot, or try again shortly",
          quota, quota == 1 ? " is" : "s are");
    else
      snprintf(reply, sizeof(reply),
          "imagine: you already have %u request%s in the queue — "
          "let %s finish first",
          quota, quota == 1 ? "" : "s", quota == 1 ? "it" : "them");

    cmd_reply(ctx, reply);

    for(uint32_t i = 0; i < legs; i++)
      imagine_retire(leg[i]);

    return;
  }

  // A fan-out is admitted whole or not at all.
  if(max_queue > 0 && img_depth + legs > max_queue)
  {
    pthread_mutex_unlock(&img_lock);
    cmd_reply(ctx, "imagine: too many images queued right now — "
        "try again shortly");

    for(uint32_t i = 0; i < legs; i++)
      imagine_retire(leg[i]);

    return;
  }

  id            = ++img_id_seq;
  ahead         = img_active_n + img_depth;
  g->hist.asked = time(NULL);

  for(uint32_t i = 0; i < legs; i++)
  {
    leg[i]->id = id;

    if(img_queue_tail != NULL)
      img_queue_tail->next = leg[i];
    else
      img_queue_head = leg[i];

    img_queue_tail = leg[i];
    img_depth++;
  }

  // The handler's own hold on the group, so it can ask after the pump how
  // many legs are still waiting: a slot is no longer the only thing a leg
  // waits for — its model may be at its own limit — and only the pump
  // knows which started. The group outlives every leg finishing meanwhile.
  g->refs++;
  pthread_mutex_unlock(&img_lock);

  // A leg may complete and be freed inside this call.
  imagine_pump();

  pthread_mutex_lock(&img_lock);

  waiting_n = 0;

  for(const img_req_t *q = img_queue_head; q != NULL; q = q->next)
    if(q->group == g)
      waiting_n++;

  last = --g->refs == 0;
  pthread_mutex_unlock(&img_lock);

  if(last)
    imagine_group_end(g);

  // No leg is ours to read any more, so this says what it has from
  // locals. A fan-out always names the models it asked, so the reader
  // knows how many links to wait for — and a -n only one model could take
  // says so.
  if(legs > 1 || have_n)
  {
    char fewer[64] = "";

    names[0] = '\0';

    for(uint32_t i = 0; i < legs; i++)
    {
      if(i > 0)
        strlcat(names, " · ", sizeof names);

      strlcat(names, models.name[i], sizeof names);
    }

    if(legs < n)
      snprintf(fewer, sizeof(fewer), " (%u of %u can draw it)", legs, n);

    // Some legs started and some wait — for a free slot, or for their
    // model, whichever is shorter. All waiting is plain queued.
    if(waiting_n > 0 && waiting_n < legs)
      snprintf(reply, sizeof(reply), CLR_GRAY "imagine #%u: drawing on %s%s"
          " — %u waiting for a slot or a busy model" CLR_RESET, id, names,
          fewer, waiting_n);
    else if(waiting_n > 0)
      snprintf(reply, sizeof(reply), CLR_GRAY "imagine: queued as #%u"
          " (%u ahead) — drawing on %s%s" CLR_RESET, id, ahead, names, fewer);
    else
      snprintf(reply, sizeof(reply), CLR_GRAY "imagine #%u: drawing on %s%s"
          CLR_RESET, id, names, fewer);

    cmd_reply(ctx, reply);
  }

  else if(waiting_n > 0)
  {
    snprintf(reply, sizeof(reply), "imagine: queued as #%u (%u ahead)", id,
        ahead);
    cmd_reply(ctx, reply);
  }

  // A capture with nothing in it reads as a command that produced no
  // output, and nothing else closes it before the render returns — so a
  // captured caller is always told the work is under way.
  else if(captured)
  {
    snprintf(reply, sizeof(reply), "imagine #%u: drawing now — the link"
        " will be posted in the channel when it is done", id);
    cmd_reply(ctx, reply);
  }
}

// -----------------------------------------------------------------------
// !show imagine — queue first, then the model menu
// -----------------------------------------------------------------------

// Copy the first IMG_PREVIEW_CHARS bytes of prompt into out, flattening
// control characters to spaces (prompts are single-line here) and appending
// an ellipsis when the prompt was longer than the window. ASCII-oriented: a
// truncation may land mid-UTF-8, which at worst garbles one preview glyph —
// acceptable for a status line.
static void
imagine_prompt_preview(const char *prompt, char *out, size_t out_sz)
{
  size_t i;

  for(i = 0; i < IMG_PREVIEW_CHARS && prompt[i] != '\0'; i++)
  {
    unsigned char c = (unsigned char)prompt[i];

    out[i] = (c < 0x20) ? ' ' : (char)c;
  }

  if(prompt[i] != '\0' && i + 4 <= out_sz)
  {
    memcpy(out + i, "\xe2\x80\xa6", 3);   // U+2026 HORIZONTAL ELLIPSIS
    i += 3;
  }

  out[i] = '\0';
}

static void
imagine_snap(const img_req_t *r, img_snap_t *out)
{
  out->id    = r->id;
  out->begin = r->begin;
  strlcpy(out->owner, r->owner, sizeof out->owner);
  strlcpy(out->model, r->models.name[r->cur], sizeof out->model);
  imagine_prompt_preview(r->prompt, out->text, sizeof(out->text));
}

// -----------------------------------------------------------------------
// !show imagine — the request, and !show imagine queue — the pipe
//
// Neither one lists models. `show imagine` listed every image model until
// 2026-08-23, and it was the wrong table in the wrong place: `show llm
// models image` already draws it with per-model counters, so this card
// names the ONE model a request would use, the settings that reach the
// wire with it, and points at that table for the rest.
//
// The queue is a second view rather than a tail on this one, because the
// two answer different questions — *what would happen if I asked* and
// *what is happening now* — and only the second changes between two reads
// a second apart.
// -----------------------------------------------------------------------

// By-name lookup of every list entry. Snapshot only: llm_model_iterate runs
// this under the registry's read lock, so it calls neither the engine nor
// KV, and it reads only its own parameters.
static void
imagine_model_cb(const char *name, llm_kind_t kind, const char *service_name,
    const char *model_id, uint32_t embed_dim, uint32_t max_context,
    float default_temp, bool enabled, void *user)
{
  img_model_lookup_t *s = (img_model_lookup_t *)user;

  (void)embed_dim;
  (void)max_context;
  (void)default_temp;

  for(uint32_t i = 0; i < s->scope->list.n; i++)
  {
    img_model_entry_t *e = &s->entry[i];

    if(e->found || strcasecmp(name, s->scope->list.name[i]) != 0)
      continue;

    e->found  = true;
    e->usable = enabled && kind == LLM_KIND_IMAGE;
    strlcpy(e->service,  service_name != NULL ? service_name : "",
        sizeof e->service);
    strlcpy(e->model_id, model_id != NULL ? model_id : "",
        sizeof e->model_id);
  }
}

// -----------------------------------------------------------------------
// The card
// -----------------------------------------------------------------------

// One card line, its value already coloured and already fitted.
static void
imagine_card(const cmd_ctx_t *ctx, const char *label, const char *value)
{
  char line[IMG_CARD_LINE_SZ];

  snprintf(line, sizeof(line), "%*s%-*s: %s", IMG_CARD_INDENT, "",
      IMG_CARD_LABEL, label, value);
  cmd_reply(ctx, line);
}

// A card line whose value is one raw string: fit, then colour. Never the
// other way round — display_fit measures columns and a colour marker is
// two bytes of none (include/display.h).
static void
imagine_card_text(const cmd_ctx_t *ctx, const char *label, const char *color,
    const char *text)
{
  char cell [IMG_CELL_SZ];
  char value[IMG_CMD_REPLY_SZ];

  display_fit(text, IMG_CARD_VALUE_COLS - 1, cell, sizeof(cell), "…");
  snprintf(value, sizeof(value), "%s%s" CLR_RESET, color, cell);
  imagine_card(ctx, label, value);
}

// `queue` — a one-line summary, plus the three quotas that are configured
// and invisible. A caller refused with "queue full" has no way to learn the
// number otherwise. The rows themselves are `!show imagine queue`.
static void
imagine_card_queue(const cmd_ctx_t *ctx, uint32_t running,
    uint32_t max_running, uint32_t depth)
{
  char     value[IMG_CMD_REPLY_SZ];
  char     deep [32];
  uint32_t max_queue;

  max_queue = (uint32_t)kv_get_uint("plugin.imagine.max_queue");

  if(max_queue > 0)
    snprintf(deep, sizeof(deep), "%u deep", max_queue);
  else
    strlcpy(deep, "unbounded", sizeof deep);

  snprintf(value, sizeof(value),
      "%s  (%u/%u running, %u waiting)   " CLR_GRAY
      "quotas %u/user · %u/anon · %s" CLR_RESET,
      running > 0 ? CLR_YELLOW "busy" CLR_RESET : "idle",
      running, max_running, depth,
      imagine_kv_count("plugin.imagine.max_per_user", 1),
      imagine_kv_count("plugin.imagine.max_per_anonymous", 1),
      deep);
  imagine_card(ctx, "queue", value);
}

// `model` — the first entry of the list: the name, the id it stands for,
// and the service that serves it. An entry !imagine will skip is worth
// spelling out: `llm add model` has no upsert, so repointing a model is a
// del + add that leaves every KV naming the old one pointing at nothing.
static void
imagine_card_model(const cmd_ctx_t *ctx, const img_model_entry_t *e,
    const char *model)
{
  char cell [IMG_MODEL_ID_SZ];
  char value[IMG_CMD_REPLY_SZ];
  int  left;

  if(model == NULL)
  {
    imagine_card(ctx, "model", CLR_RED "(none configured — set"
        " plugin.imagine.models)" CLR_RESET);
    return;
  }

  if(!e->usable)
  {
    snprintf(value, sizeof(value), CLR_WHITE "%s" CLR_RESET "   " CLR_YELLOW
        "⚠ %s — imagine skips it" CLR_RESET, model,
        e->found ? "disabled" : "not registered");
    imagine_card(ctx, "model", value);
    return;
  }

  // The id is the elastic cell and pays for whatever the name and the
  // service spend; three spaces and the separator are the rest.
  left = IMG_CARD_VALUE_COLS - (int)display_vis_len(model) - 3 - 5
      - (int)display_vis_len(e->service);

  display_fit(e->model_id, left > 8 ? left : 8, cell, sizeof(cell), "…");

  snprintf(value, sizeof(value), CLR_WHITE "%s" CLR_RESET "   " CLR_GRAY
      "%s" CLR_RESET "  ·  " CLR_CYAN "%s" CLR_RESET, model, cell,
      e->service);
  imagine_card(ctx, "model", value);
}

// `then` — the rest of the list, in the order !imagine falls through to
// it. An entry it will skip is red and crossed: the list still reads as
// written, which is what the operator has to edit.
static void
imagine_card_then(const cmd_ctx_t *ctx, const img_model_lookup_t *st)
{
  const img_models_t *list = &st->scope->list;
  char                value[IMG_CMD_REPLY_SZ];

  value[0] = '\0';

  for(uint32_t i = 1; i < list->n; i++)
  {
    if(i > 1)
      strlcat(value, CLR_GRAY " → " CLR_RESET, sizeof value);

    strlcat(value, st->entry[i].usable ? CLR_WHITE : CLR_RED, sizeof value);
    strlcat(value, list->name[i], sizeof value);
    strlcat(value, st->entry[i].usable ? "" : " ✗", sizeof value);
    strlcat(value, CLR_RESET, sizeof value);
  }

  imagine_card(ctx, "then", value);
}

// `style` — the prepend file, which silently rewrites every prompt this
// bot sends and is otherwise reported nowhere. Its content is not shown:
// it is a paragraph, and the path is what an operator needs to go edit.
// ⚠ Read fresh at request time, so an unreadable path is a per-request
// DEBUG line and nothing else — this is the only place it surfaces.
static void
imagine_card_style(const cmd_ctx_t *ctx, const char *bot_name)
{
  imagine_tiered_t style;
  char             cell [IMG_CELL_SZ];
  char             value[IMG_CMD_REPLY_SZ];
  FILE            *fp;
  bool             readable;

  imagine_tier_resolve(bot_name, "prompt_prepend_file", &style);

  if(style.value == NULL)
    return;                    // nothing prepended; nothing to report

  fp       = fopen(style.value, "r");
  readable = fp != NULL;

  if(fp != NULL)
    fclose(fp);

  display_fit(style.value, IMG_CARD_VALUE_COLS - 24, cell, sizeof(cell), "…");

  snprintf(value, sizeof(value), "%s%s" CLR_RESET "   " CLR_GRAY "from %s"
      CLR_RESET "%s", readable ? CLR_WHITE : CLR_RED, cell, style.key,
      readable ? "" : "   " CLR_RED "⚠ unreadable" CLR_RESET);
  imagine_card(ctx, "style", value);
}

static void
show_imagine_handler(const cmd_ctx_t *ctx)
{
  imagine_scope_t    scope;
  img_model_lookup_t models;
  const char        *bot_name;
  const char        *first;
  uint32_t           depth;
  uint32_t           running;
  uint32_t           max_running;

  bot_name     = (ctx->bot != NULL) ? bot_inst_name(ctx->bot) : NULL;
  max_running = imagine_kv_count("plugin.imagine.max_running", 1);
  imagine_scope_resolve(bot_name, &scope);

  memset(&models, 0, sizeof(models));
  models.scope = &scope;
  llm_model_iterate(imagine_model_cb, &models);

  pthread_mutex_lock(&img_lock);
  running = img_active_n;
  depth   = img_depth;
  pthread_mutex_unlock(&img_lock);

  cmd_reply(ctx, CLR_BOLD "imagine" CLR_RESET
      "  ·  text-to-image over the inference engine");

  first = scope.list.n > 0 ? scope.list.name[0] : NULL;
  imagine_card_model(ctx, &models.entry[0], first);

  if(scope.list.n > 1)
    imagine_card_then(ctx, &models);

  if(first != NULL)
    imagine_card_text(ctx, "from", CLR_GRAY, scope.models.key);

  // ⛔ Never a dimension the plugin would not send: an empty size means
  // the request omits the field entirely and the provider chooses.
  // ⚠ size and the style prepend are the WHOLE of what this plugin puts on
  // the wire beyond the prompt — llm_image_params_t carries size, n (fixed
  // at 1) and a timeout, and has nowhere to put steps, seed or guidance.
  imagine_card_text(ctx, "size", CLR_WHITE,
      scope.size.value != NULL ? scope.size.value : "provider default");

  imagine_card_style(ctx, bot_name);

  // -n's range here: the plugin's cap, bounded by the list it draws from.
  {
    uint32_t mp    = (uint32_t)kv_get_uint("plugin.imagine.max_parallel");
    uint32_t bound = mp < scope.list.n ? mp : scope.list.n;
    char     value[IMG_CMD_REPLY_SZ];

    if(bound >= 2)
    {
      snprintf(value, sizeof(value), "-n 2…%u" CLR_GRAY "  ·  that many"
          " models at once, from the list" CLR_RESET, bound);
      imagine_card(ctx, "parallel", value);
    }

    else
      imagine_card(ctx, "parallel", CLR_GRAY "off  ·"
          "  plugin.imagine.max_parallel" CLR_RESET);
  }

  imagine_card_queue(ctx, running, max_running, depth);
  imagine_card_text(ctx, "others", CLR_CYAN,
      "show llm models image  ·  show imagine queue  ·  show imagine history");
}

// -----------------------------------------------------------------------
// The queue view
// -----------------------------------------------------------------------

void
imagine_cell(char *line, size_t cap, const char *text, int width, bool right)
{
  char cell[IMG_CELL_SZ];

  strlcpy(cell, text, sizeof cell);

  if(right)
    display_align_right(cell, sizeof cell, width);
  else
    display_align_left(cell, sizeof cell, width);

  display_cat(line, cap, cell);
  display_cat(line, cap, "  ");
}

static void
imagine_q_head(const cmd_ctx_t *ctx, int w_model)
{
  char line[IMG_CMD_REPLY_SZ];

  // Indent first, emphasis second: cmd_reply_table_head reads the margin
  // off the head with strspn, and a leading colour marker would hide it.
  snprintf(line, sizeof(line), "%*s" CLR_BOLD, IMG_Q_LEAD, "");

  imagine_cell(line, sizeof(line), "id",    IMG_Q_ID,    false);
  imagine_cell(line, sizeof(line), "who",   IMG_Q_WHO,   false);
  imagine_cell(line, sizeof(line), "model", w_model, false);
  imagine_cell(line, sizeof(line), "age",   IMG_Q_AGE,   true);
  display_cat(line, sizeof(line), "prompt" CLR_RESET);
  cmd_reply_table_head(ctx, line);
}

// One row. `running` decides the lead glyph and whether there is an age to
// print at all — a queued request has never been submitted, so its `begin`
// is 0 and the elapsed time it would imply is fifty-six years.
static void
imagine_q_row(const cmd_ctx_t *ctx, const img_snap_t *s, bool running,
    time_t now, int w_model)
{
  char line[IMG_CMD_REPLY_SZ];
  char cell[IMG_CELL_SZ];
  int  left;

  snprintf(line, sizeof(line), "%s ",
      running ? CLR_GREEN "▸" CLR_RESET : " ");

  snprintf(cell, sizeof(cell), CLR_GRAY "#%u" CLR_RESET, s->id);
  imagine_cell(line, sizeof(line), cell, IMG_Q_ID, false);

  snprintf(cell, sizeof(cell), CLR_CYAN "%s" CLR_RESET, s->owner);
  imagine_cell(line, sizeof(line), cell, IMG_Q_WHO, false);

  snprintf(cell, sizeof(cell), CLR_WHITE "%s" CLR_RESET, s->model);
  imagine_cell(line, sizeof(line), cell, w_model, false);

  if(running && s->begin > 0 && now >= s->begin)
    snprintf(cell, sizeof(cell), "%lds", (long)(now - s->begin));
  else
    strlcpy(cell, CLR_GRAY "—" CLR_RESET, sizeof cell);

  imagine_cell(line, sizeof(line), cell, IMG_Q_AGE, true);

  // Measured rather than assumed: display_align_left lets a cell wider than
  // its column win, by design, so a long nick shifts everything right of it
  // and the prompt is what pays.
  // ⚠ One column off the budget for the ellipsis: display_fit reserves its
  // mark out of the BYTE budget, not the column budget, and a last cell has
  // no padding to absorb the extra.
  left = DISPLAY_COLS - (int)display_vis_len(line) - 1;

  display_fit(s->text, left > 1 ? left : 1, cell, sizeof(cell), "…");
  display_cat(line, sizeof(line), cell);
  cmd_reply(ctx, line);
}

static void
show_imagine_queue_handler(const cmd_ctx_t *ctx)
{
  img_snap_t active[IMG_SHOW_MAX];
  img_snap_t queued[IMG_SHOW_MAX];
  uint32_t   n_active = 0;
  uint32_t   n_queued = 0;
  uint32_t   depth;
  uint32_t   running;
  uint32_t   max_running;
  time_t     now;
  char       line[IMG_CMD_REPLY_SZ];
  int        w_model = IMG_Q_MODEL;

  max_running = imagine_kv_count("plugin.imagine.max_running", 1);
  now          = time(NULL);

  // Snapshot under the lock, emit after releasing it — cmd_reply re-enters
  // the delivery path, so the mutex is never held across a send.
  pthread_mutex_lock(&img_lock);

  running = img_active_n;
  depth   = img_depth;

  for(const img_req_t *r = img_active; r != NULL && n_active < IMG_SHOW_MAX;
      r = r->next)
    imagine_snap(r, &active[n_active++]);

  for(const img_req_t *r = img_queue_head; r != NULL && n_queued < IMG_SHOW_MAX;
      r = r->next)
    imagine_snap(r, &queued[n_queued++]);

  pthread_mutex_unlock(&img_lock);

  snprintf(line, sizeof(line), CLR_BOLD "imagine" CLR_RESET "  ·  queue   "
      CLR_GRAY "%u/%u running, %u waiting" CLR_RESET,
      running, max_running, depth);
  cmd_reply(ctx, line);

  if(n_active == 0 && n_queued == 0)
  {
    cmd_reply(ctx, "  " CLR_GRAY "(nothing in the pipe)" CLR_RESET);
    return;
  }

  // The model column is as wide as its longest entry: a fan-out puts
  // several long cloud names in the table at once, and a fixed width let
  // each one shove its own row out of line.
  for(uint32_t i = 0; i < n_active; i++)
    if((int)strlen(active[i].model) > w_model)
      w_model = (int)strlen(active[i].model);

  for(uint32_t i = 0; i < n_queued; i++)
    if((int)strlen(queued[i].model) > w_model)
      w_model = (int)strlen(queued[i].model);

  imagine_q_head(ctx, w_model);

  for(uint32_t i = 0; i < n_active; i++)
    imagine_q_row(ctx, &active[i], true, now, w_model);

  for(uint32_t i = 0; i < n_queued; i++)
    imagine_q_row(ctx, &queued[i], false, now, w_model);

  // ⛔ Never silently: a cut-off list reads as "that is all of them".
  if(depth > n_queued)
  {
    snprintf(line, sizeof(line), "  " CLR_GRAY "… +%u more waiting" CLR_RESET,
        depth - n_queued);
    cmd_reply(ctx, line);
  }
}

// -----------------------------------------------------------------------
// Plugin lifecycle
// -----------------------------------------------------------------------

static const char imagine_cmd_help[] =
    "Generate an image from a text prompt and print a public URL.\n"
    "\n"
    "  imagine <prompt>          generate with the bot's image models, in order\n"
    "  ig <prompt>               short alias\n"
    "  imagine -m <model> ...    exactly that model, from the allowlist\n"
    "  imagine -n <count> ...    the same prompt on that many models at once\n"
    "  show imagine              the model and settings in force\n"
    "  show imagine queue        what is running and what is waiting\n"
    "  show imagine history      the last ten requests finished\n"
    "\n"
    "The bot hosts the result: the image is written to a web-served\n"
    "directory and the reply is a link to it. Requires an operator to have\n"
    "configured plugin.imagine.output_dir and plugin.imagine.public_base.\n"
    "\n"
    "Without -m the prompt goes to the first model on the bot's list (show\n"
    "imagine prints it). If that model is down or busy, the next one draws\n"
    "it and the reply says so. A model that refuses the prompt is not\n"
    "skipped past. With -m it is that model or nothing.\n"
    "\n"
    "With -n the prompt goes to the first <count> models on the list at\n"
    "once, and each link names the model that drew it. A model that is\n"
    "down hands its place to the next one no other render is using.\n"
    "<count> is 2 or more, at most the length of the list and the\n"
    "plugin.imagine.max_parallel cap (show imagine prints the range; 0 or\n"
    "1 there means -n is off). It cannot be combined with -m, and the\n"
    "whole request counts once against your queue entry.\n"
    "\n"
    "Renders run a few at a time and the rest queue, each tagged with an\n"
    "id. You may hold one queue entry at a time; everyone who has not\n"
    "identified shares a single entry between them.\n"
    "\n"
    "Examples:\n"
    "  imagine a red panda in a chef hat\n"
    "  ig -m noctq4 a neon city skyline at dusk\n"
    "  ig -n 3 a lighthouse in a thunderstorm\n"
    "  show imagine\n"
    "  show imagine queue\n"
    "  show imagine hist";

// NL hint. The model writes the prompt itself, so the one thing worth
// teaching is that a request about the bot ("a selfie") is not a prompt:
// an image model handed "me" draws a stranger. ⚠ That lesson lives in
// `when` and NOT in an example: a selfie example with a concrete look was
// copied verbatim on the first live probe, so every bot would have worn
// the same face.
static const cmd_nl_slot_t imagine_nl_slots[] = {
  { .name = "description", .type = CMD_NL_ARG_FREE,
      .flags = CMD_NL_SLOT_REQUIRED | CMD_NL_SLOT_REMAINDER },
};

static const cmd_nl_example_t imagine_nl_examples[] = {
  { .utterance  = "draw a red panda in a chef hat",
    .invocation = "/imagine a red panda in a chef hat, cartoon style" },
  { .utterance  = "paint me a lighthouse in a storm",
    .invocation = "/imagine a lighthouse on a cliff in a thunderstorm, "
                  "crashing waves, oil painting" },
};

static const cmd_nl_t imagine_nl = {
  .when          = "Someone asks you to draw, paint, render or picture "
                   "something — a scene, a person, or yourself (a selfie or "
                   "portrait). Write the prompt as a full visual "
                   "description: subject, look, setting, style. Never pass "
                   "along a bare \"selfie\" or \"me\"; describe how you "
                   "picture yourself. The picture arrives later as a link.",
  .syntax        = "/imagine <description>",
  .slots         = imagine_nl_slots,
  .slot_count    = (uint8_t)(sizeof(imagine_nl_slots)
                   / sizeof(imagine_nl_slots[0])),
  .examples      = imagine_nl_examples,
  .example_count = (uint8_t)(sizeof(imagine_nl_examples)
                   / sizeof(imagine_nl_examples[0])),
};

static const cmd_decl_t imagine_decl = {
  .module      = IMG_CMD_CTX,
  .name        = "imagine",
  .usage       = "imagine [-m <model> | -n <count>] <prompt>",
  .description = "Text-to-image generation (stateless)",
  .help_long   = imagine_cmd_help,
  .group       = NAMESPACE_GROUP_EVERYONE,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = imagine_cmd_handler,
  .nl          = &imagine_nl,
  .abbrev      = "ig",
};

static const cmd_decl_t show_imagine_decl = {
  .module      = IMG_CMD_CTX,
  .name        = "imagine",
  .usage       = "show imagine",
  .description = "Report the model and settings imagine would use here",
  .group       = NAMESPACE_GROUP_EVERYONE,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = show_imagine_handler,
  .parent_path = "show",
};

static const cmd_decl_t show_imagine_queue_decl = {
  .module      = IMG_CMD_CTX,
  .name        = "queue",
  .usage       = "show imagine queue",
  .description = "List the imagine renders running and waiting",
  .group       = NAMESPACE_GROUP_EVERYONE,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = show_imagine_queue_handler,
  .parent_path = "show/imagine",
  .abbrev      = "q",
};

static const cmd_decl_t show_imagine_history_decl = {
  .module      = IMG_CMD_CTX,
  .name        = "history",
  .usage       = "show imagine history",
  .description = "List the last ten imagine requests finished",
  .help_long   =
      "The last ten finished requests, newest first: how long ago, who asked,\n"
      "the model that drew it, how many pictures came back, how long it took\n"
      "and the prompt. A -n request is one line however many models drew it:\n"
      "\"noctq4 +2\" is noctq4 and two more, and \"2/3\" means one failed.\n"
      "\n"
      "Requests made in any channel are listed. One made in a private message\n"
      "is listed only to the person who made it, identified, in a private\n"
      "message. What is still drawing is under show imagine queue.",
  .group       = NAMESPACE_GROUP_EVERYONE,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = show_imagine_history_handler,
  .parent_path = "show/imagine",
  .abbrev      = "hist",
};

static bool
imagine_cmd_init(void)
{
  if(cmd_register(&imagine_decl) != SUCCESS)
    return(FAIL);

  if(cmd_register(&show_imagine_decl)
      != SUCCESS)
  {
    cmd_unregister_path("imagine");
    return(FAIL);
  }

  // A child rather than an argument: the queue is a different question
  // from the setup, and only this one changes between two reads a second
  // apart. cmd_unregister_path("show/imagine") takes the subtree with it.
  if(cmd_register(&show_imagine_queue_decl) != SUCCESS
      || cmd_register(&show_imagine_history_decl) != SUCCESS)
  {
    cmd_unregister_path("imagine");
    cmd_unregister_path("show/imagine");
    return(FAIL);
  }

  // The plugin tier came from the descriptor's schema, registered by the
  // loader before init. Every bot grows its own imagine.* override tier;
  // core back-fills existing bots immediately, so a hot-reload re-attaches
  // the keys. No method callback: there is no per-method tier.
  kv_set_check("plugin.imagine.models", imagine_models_check, NULL);

  bot_kv_contributor_register(imagine_kv_bot_cb, NULL,
      (void *)&imagine_kv_cookie);

  clam(CLAM_INFO, IMG_CMD_CTX, "imagine command plugin initialized");
  return(SUCCESS);
}

static void
imagine_cmd_deinit(void)
{
  img_req_t *r;

  bot_kv_contributor_unregister((void *)&imagine_kv_cookie);

  cmd_unregister_path("imagine");
  cmd_unregister_path("show/imagine");

  // Drop the queued (not-yet-submitted) closures we still own. An in-flight
  // request is owned by the engine: its callback frees it, and the engine's
  // unmap listener NULLs that callback when this mapping goes away — so the
  // in-flight set is deliberately left alone here. Freeing it would race the
  // window between this deinit and the unload, where a completion can still
  // land in live code holding a freed request.
  pthread_mutex_lock(&img_lock);

  r = img_queue_head;

  while(r != NULL)
  {
    img_req_t   *next = r->next;
    img_group_t *g    = r->group;

    // A fan-out may have legs in flight as well as queued: the group goes
    // with its last leg, whichever list that leg was on.
    mem_free(r);

    if(--g->refs == 0)
      mem_free(g);

    r = next;
  }

  img_queue_head = NULL;
  img_queue_tail = NULL;
  img_depth      = 0;
  pthread_mutex_unlock(&img_lock);

  clam(CLAM_INFO, IMG_CMD_CTX, "imagine command plugin deinitialized");
}

const plugin_desc_t bm_plugin_desc = {
  .api_version     = PLUGIN_API_VERSION,
  .name            = "imagine_cmd",
  .version         = "2.0",
  .type            = PLUGIN_MISC,
  .kind            = "imagine",
  .provides        = { { .name = "cmd_imagine" } },
  .provides_count  = 1,
  .requires        = {
    { .name = "bot_chat" },
    { .name = "inference" },
  },
  .requires_count  = 2,
  .kv_schema       = imagine_kv_schema,
  .kv_schema_count = sizeof(imagine_kv_schema) / sizeof(imagine_kv_schema[0]),
  .init            = imagine_cmd_init,
  .start           = imagine_history_start,
  .stop            = NULL,
  .deinit          = imagine_cmd_deinit,
  .ext             = NULL,
};
