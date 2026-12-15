// botmanager — MIT
// ask command-surface plugin: a public, stateless one-shot LLM query.
//
//   !ask <query>          one prompt, to the first of the bot's models that
//                         can answer it
//   !a <query>            short alias
//   !ask -m <model> ...   pick a specific model from the per-bot allowlist
//   !ask -n <count> ...   the same question to that many models at once
//   !show ask             the request !ask would make, and under what limits
//   !show ask queue       what is running and what is waiting
//
// There is deliberately NO conversation memory and no context carry —
// each call is an independent request (this is not the `chat` method,
// which is the personality bot). Model exposure is governed by a
// per-bot allowlist (`bot.<name>.ask.allow`, inheriting the global
// `plugin.ask.allow`); embed models are never selectable.
#define ASK_CMD_INTERNAL
#include "ask_cmd.h"

#include <ctype.h>     // isspace
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>    // strtoul
#include <string.h>
#include <strings.h>   // strcasecmp

#include "colors.h"
#include "display.h"   // DISPLAY_COLS, display_fit
#include "bot.h"        // bot_inst_name

// -----------------------------------------------------------------------
// KV schema — registered once under plugin.ask.*
// -----------------------------------------------------------------------

// The plugin tier is the ROOT of a two-level resolution (plugin -> bot).
// allow is an absolute list the bot tier may only narrow (intersection);
// max_tokens / max_lines / max_cols are hard ceilings it may only lower
// (min); models, effort and prompt_prepend_file are the bot's when set and
// the plugin's otherwise. The per-bot keys are contributed at bot-create
// time — see ask_kv_bot_cb. A third, per-protocol tier existed until board
// #125 and was never set to anything but a copy of the tier above it.
//
// ⛔ The queue knobs at the bottom are the exception and they are NOT
// contributed per bot: queue shape is plugin-global infrastructure, and a
// fair-use quota that differed per bot would not be one — the same ruling
// imagine's schema carries, and the same reason.
static const plugin_kv_entry_t ask_kv_schema[] = {
  // A list, not a model: the query goes to the first entry that is
  // enabled and accepts the effort, and on to the next when that one
  // fails for a reason of its own (ask_failure_moves_on). Empty compiled
  // default, because which models exist is registry data, not code.
  { "plugin.ask.models",     KV_STR,    "",
    "Chat models for ask when no -m is given, comma-separated in order"
    " of preference; the next answers when one cannot" },
  { "plugin.ask.allow",      KV_STR,    "*",
    "Absolute allowlist of exposable chat-model names ('*' = all enabled);"
    " the bot tier may only narrow this" },
  // Effort is a membership test, never a ceiling: there is no order to
  // clamp along (q38nv takes 'xhigh' and refuses 'high'), so the lower
  // tiers narrow this list rather than lowering a number. Empty default =
  // send nothing, which leaves llm.model.<name>.reasoning_effort in
  // charge — the tuning every model already carries. A model on the
  // ask.models list that does not accept the effort is skipped.
  { "plugin.ask.effort",       KV_STR, "",
    "Default reasoning_effort for ask when no -e is given"
    " (none|minimal|low|medium|high|xhigh|max). Empty = send nothing and let"
    " the model's own llm.model.<name>.reasoning_effort decide" },
  { "plugin.ask.effort_allow", KV_STR, "*",
    "Absolute allowlist of reasoning_effort values ask may be asked for"
    " ('*' = any the model declares); the bot tier may only narrow this. A raised effort spends the operator's paid quota" },
  { "plugin.ask.max_tokens", KV_UINT32, "0",
    "Ceiling on max_tokens per ask; the bot tier may only lower it. 0 ="
    " no ask cap: the model's llm.model.<name>.max_tokens applies, and"
    " none there leaves it to the provider. Thinking spends from this, and"
    " max_lines is the flood guard, so leave it 0 unless a model runs away" },
  { "plugin.ask.max_lines",  KV_UINT32, "30",
    "Hard ceiling on reply lines per answer (flood guard); the bot tier may"
    " only lower it" },
  // Keep in step with ASK_WRAP_COLS, the emit-loop fallback.
  { "plugin.ask.max_cols",   KV_UINT32, "100",
    "Hard ceiling on reply columns before word-wrap; each wrapped fragment"
    " counts against max_lines. The bot tier may only lower it" },
  // Path is relative to the daemon CWD (build/), so reach up to the
  // project-root prompts/ dir; the bot tier may override.
  { "plugin.ask.prompt_prepend_file", KV_STR, "../prompts/ask_default.txt",
    "Path to a .txt file whose contents are prepended (as a system prompt)"
    " to every ask query; the bot tier may override" },
  // The defaults are sized for a cloud endpoint, which is what
  // plugin.ask.models is expected to name. A bot pointed at the local
  // cluster wants max_running lowered instead: vLLM never refuses, it
  // queues unbounded behind --max-num-seqs, so contention there makes
  // every concurrent request slower rather than queued — which is the
  // road to the llm.timeout_secs wall.
  { "plugin.ask.max_running", KV_UINT32, "4",
    "Queries running concurrently; the rest wait in the queue" },
  { "plugin.ask.max_queue",    KV_UINT32, "32",
    "Queries waiting behind the in-flight ones before ask refuses"
    " (0 = unbounded)" },
  { "plugin.ask.max_per_user", KV_UINT32, "2",
    "Queue entries one authenticated user may hold at once, in flight"
    " included" },
  { "plugin.ask.max_per_anonymous", KV_UINT32, "2",
    "Queue entries shared by ALL unauthenticated callers, on every method,"
    " in flight included" },
  // Plugin tier only, like the rest of the queue shape: it is the cost
  // lever — one -n spends that many calls, on whoever pays for each model.
  { "plugin.ask.max_parallel", KV_UINT32, "0",
    "Most models one ask -n may ask at once; it can never exceed the"
    " length of the ask.models list. 0 or 1 turns -n off. Each model asked"
    " is a billed call and takes an in-flight slot of its own" },
};

// -----------------------------------------------------------------------
// Per-bot KV contributor
// -----------------------------------------------------------------------
//
// Registered with core (bot_kv_contributor_register) so every bot instance
// grows its own ask.* override keys. Core invokes it at bot-create time
// and back-fills existing bots when the plugin (re)loads.

// Stable per-plugin address used as the KV-contributor registration
// cookie (register / unregister match on it).
static const char ask_kv_cookie;

// Split an ask.models value into `out`, in order. FAIL, with `why` filled,
// when the list is longer than ASK_MODELS_MAX, names a model twice, or
// carries a name too long to be a registry one. `out` then holds the
// entries before the fault, which is what a value that reached the
// database past the set-time check is used as.
static bool
ask_models_parse(const char *csv, ask_models_t *out, char *why,
    size_t why_sz)
{
  char  scratch[KV_STR_SZ];
  char *save;

  out->n = 0;
  strlcpy(scratch, csv != NULL ? csv : "", sizeof scratch);

  for(char *tok = strtok_r(scratch, ", \t", &save); tok != NULL;
      tok = strtok_r(NULL, ", \t", &save))
  {
    if(out->n == ASK_MODELS_MAX)
    {
      snprintf(why, why_sz, "at most %d models", ASK_MODELS_MAX);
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

// `set kv` refuses a list naming anything that is not a registered chat
// model, the same check imagine makes for its own (board #104). A DISABLED
// model passes: !ask skips it at request time, and switching it back on
// should not mean re-typing every list it was in. Empty passes: it
// inherits.
static bool
ask_models_check(const char *key, const char *val, char *why,
    size_t why_sz, void *data)
{
  ask_models_t list;
  llm_kind_t   kind;

  (void)key;
  (void)data;

  if(ask_models_parse(val, &list, why, why_sz) != SUCCESS)
    return(false);

  for(uint32_t i = 0; i < list.n; i++)
  {
    // llm_model_kind uses SUCCESS(=false)/FAIL(=true), and finds a model
    // whether or not it is enabled — llm_model_exists does not.
    if(llm_model_kind(list.name[i], &kind) == SUCCESS
        && kind == LLM_KIND_CHAT)
      continue;

    snprintf(why, why_sz, "'%s' is not a registered chat model"
        " (show llm lists them)", list.name[i]);
    return(false);
  }

  return(true);
}

// Every per-bot key registers as "inherit" — empty, "*" or 0 — and none is
// a copy of the plugin value. A copy taken at bot creation never hears of
// a later change to the plugin tier: it is how four bots went on asking
// models that had left the registry, and refused every !ask (board #125).
static void
ask_kv_bot_cb(const char *botname, void *user)
{
  char key[KV_KEY_SZ];

  (void)user;

  snprintf(key, sizeof(key), "bot.%s.ask.models", botname);
  kv_register(key, KV_STR, "", NULL, NULL,
      "Per-bot ask models, in order of preference (empty inherits"
      " plugin.ask.models)");
  kv_set_check(key, ask_models_check, NULL);

  snprintf(key, sizeof(key), "bot.%s.ask.allow", botname);
  kv_register(key, KV_STR, "*", NULL, NULL,
      "Per-bot ask allowlist ('*' = inherit; else narrows plugin.ask.allow)");

  snprintf(key, sizeof(key), "bot.%s.ask.effort", botname);
  kv_register(key, KV_STR, "", NULL, NULL,
      "Per-bot ask default reasoning_effort (empty inherits"
      " plugin.ask.effort; empty everywhere = the model's own default)");

  snprintf(key, sizeof(key), "bot.%s.ask.effort_allow", botname);
  kv_register(key, KV_STR, "*", NULL, NULL,
      "Per-bot ask effort allowlist ('*' = inherit; else narrows"
      " plugin.ask.effort_allow)");

  snprintf(key, sizeof(key), "bot.%s.ask.max_tokens", botname);
  kv_register(key, KV_UINT32, "0", NULL, NULL,
      "Per-bot max_tokens cap for ask (0 = inherit plugin ceiling)");

  snprintf(key, sizeof(key), "bot.%s.ask.max_lines", botname);
  kv_register(key, KV_UINT32, "0", NULL, NULL,
      "Per-bot reply-line cap for ask (0 = inherit plugin ceiling)");

  snprintf(key, sizeof(key), "bot.%s.ask.max_cols", botname);
  kv_register(key, KV_UINT32, "0", NULL, NULL,
      "Per-bot wrap-column cap for ask (0 = inherit plugin ceiling)");

  snprintf(key, sizeof(key), "bot.%s.ask.prompt_prepend_file", botname);
  kv_register(key, KV_STR, "", NULL, NULL,
      "Per-bot prepend-file path for ask (empty inherits plugin default)");
}

// -----------------------------------------------------------------------
// Resolution helpers
// -----------------------------------------------------------------------

// Read bot.<bot>.ask.<suffix>, or NULL if bot_name is absent.
static const char *
ask_kv_bot(const char *bot_name, const char *suffix)
{
  char key[KV_KEY_SZ];

  if(bot_name == NULL)
    return(NULL);

  snprintf(key, sizeof(key), "bot.%s.ask.%s", bot_name, suffix);
  return(kv_get_str(key));
}

// One cascading knob, resolved: the winning value together with the full
// KV key that produced it, so `show ask` can say which tier won.
typedef struct
{
  const char *value;           // NULL when no tier is set
  char        key[KV_KEY_SZ];  // "" when value is NULL
} ask_tiered_t;

// Resolve one cascading knob, bot tier first, recording both halves. The
// key is spelled here rather than borrowed from ask_kv_bot because the
// winner has to survive the call, and that one builds its key on the stack.
static void
ask_tier_resolve(const char *bot_name, const char *suffix, ask_tiered_t *out)
{
  const char *v;

  out->value = NULL;

  if(bot_name != NULL)
  {
    snprintf(out->key, sizeof(out->key), "bot.%s.ask.%s", bot_name, suffix);
    v = kv_get_str(out->key);

    if(v != NULL && v[0] != '\0')
    {
      out->value = v;
      return;
    }
  }

  snprintf(out->key, sizeof(out->key), "plugin.ask.%s", suffix);
  v = kv_get_str(out->key);

  if(v != NULL && v[0] != '\0')
  {
    out->value = v;
    return;
  }

  out->key[0] = '\0';
}

// Resolved per-request scope: the model list, the allowlist tiers (each a
// membership filter), and the reply ceilings. Built once per command and
// threaded through the gate + reply loop.
typedef struct
{
  ask_tiered_t  models;        // the winning list as written, and its key
  ask_models_t  list;          // the same list, parsed
  const char   *allow_plugin;  // absolute list
  const char   *allow_bot;     // narrows plugin (NULL/empty/"*" = no-op)
  ask_tiered_t  def_effort;    // bot's, else plugin's; .value NULL if neither
  const char   *effort_plugin; // the same two tiers, for -e
  const char   *effort_bot;
  uint32_t      max_lines;     // min across present tiers
  uint32_t      max_tokens;    // min across present tiers
  uint32_t      max_cols;      // min across present tiers, buffer-clamped
} ask_scope_t;

// True iff `model` is a whole comma/space-separated token of `csv`
// (case-insensitive). `csv` is left unmodified.
static bool
ask_csv_contains(const char *csv, const char *model)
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

// A tier that imposes no restriction at all: unset, empty, or "*". The
// card asks this directly — an `allowed` line under three open tiers is a
// catalogue of everything, which is what `!show llm models chat` is for.
static bool
ask_tier_open(const char *csv)
{
  return(csv == NULL || csv[0] == '\0' || strcmp(csv, "*") == 0);
}

// A single allowlist tier admits `model` when it imposes no restriction
// or explicitly lists it.
static bool
ask_tier_admits(const char *csv, const char *model)
{
  if(ask_tier_open(csv))
    return(true);

  return(ask_csv_contains(csv, model));
}

// One ceiling resolved as the minimum of the plugin value and the bot
// tier when it opts in (a tier value of 0 means "inherit, don't lower").
// Never returns below `floor`.
static uint32_t
ask_ceiling(const char *bot_name, const char *suffix, uint32_t floor)
{
  char     key[KV_KEY_SZ];
  uint32_t eff;
  uint32_t tier;

  snprintf(key, sizeof(key), "plugin.ask.%s", suffix);
  eff = (uint32_t)kv_get_uint(key);

  if(bot_name != NULL)
  {
    snprintf(key, sizeof(key), "bot.%s.ask.%s", bot_name, suffix);
    tier = (uint32_t)kv_get_uint(key);
    if(tier > 0 && (eff == 0 || tier < eff))
      eff = tier;
  }

  return(eff < floor ? floor : eff);
}

// Populate `s` for a request on bot_name, which may be absent.
static void
ask_scope_resolve(const char *bot_name, ask_scope_t *s)
{
  memset(s, 0, sizeof(*s));

  ask_tier_resolve(bot_name, "models", &s->models);

  // A FAIL here is a value that reached the database without passing
  // ask_models_check; the entries before the fault are still the
  // operator's order, and the card shows the list as resolved.
  (void)ask_models_parse(s->models.value, &s->list, NULL, 0);

  s->allow_plugin = kv_get_str("plugin.ask.allow");
  s->allow_bot    = ask_kv_bot(bot_name, "allow");

  ask_tier_resolve(bot_name, "effort", &s->def_effort);

  s->effort_plugin = kv_get_str("plugin.ask.effort_allow");
  s->effort_bot    = ask_kv_bot(bot_name, "effort_allow");

  s->max_lines  = ask_ceiling(bot_name, "max_lines",  1);
  // Floor 0, not 1: 0 is "no !ask cap, defer to the service", which the
  // engine resolves at submit (llm_max_tokens_in_force).
  s->max_tokens = ask_ceiling(bot_name, "max_tokens", 0);
  s->max_cols   = ask_ceiling(bot_name, "max_cols",   ASK_WRAP_COLS_MIN);

  // Clamp to what the emit buffer can carry: a wider setting would leave
  // ask_done's snprintf truncating each line instead of wrapping it.
  if(s->max_cols > ASK_WRAP_COLS_MAX)
    s->max_cols = ASK_WRAP_COLS_MAX;
}

// Resolve the effective prepend-file path (bot tier, then plugin) and
// slurp it into `buf` (NUL-terminated, truncated to `cap`, trailing
// newlines trimmed). Returns SUCCESS with buf populated, else FAIL with
// buf[0] == '\0'. Read fresh each call so file edits take effect live.
static bool
ask_read_prepend(const char *bot_name, char *buf, size_t cap)
{
  ask_tiered_t path;
  FILE        *fp;
  size_t       n;

  if(cap == 0)
    return(FAIL);

  buf[0] = '\0';

  ask_tier_resolve(bot_name, "prompt_prepend_file", &path);

  if(path.value == NULL)
    return(FAIL);

  fp = fopen(path.value, "r");

  if(fp == NULL)
  {
    // Debug, not warn: this is on the per-request path and a missing file
    // simply means "no system prompt" — logging every !ask would flood.
    clam(CLAM_DEBUG, ASK_CMD_CTX, "prepend file unreadable: '%s'",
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
ask_allowed(const char *model, const ask_scope_t *s)
{
  // A model on the resolved list is always reachable, even where the
  // allowlists omit it — a bot can always run its own configuration.
  for(uint32_t i = 0; i < s->list.n; i++)
    if(strcasecmp(model, s->list.name[i]) == 0)
      return(true);

  // Intersection: both tiers must admit the model.
  return(ask_tier_admits(s->allow_plugin, model) &&
         ask_tier_admits(s->allow_bot,    model));
}

// Gate a model for !ask: it must exist, be a chat model (embed models stay
// unreachable even under "*"), and either be on the resolved list (always
// self-allowed) or survive the intersection of the allow tiers.
static bool
ask_model_ok(const char *model, const ask_scope_t *s)
{
  llm_kind_t kind;

  if(model == NULL || model[0] == '\0')
    return(false);

  if(!llm_model_exists(model))
    return(false);

  // llm_model_kind uses the SUCCESS(=false)/FAIL(=true) convention, unlike
  // llm_model_exists which returns a natural bool — compare against SUCCESS
  // explicitly. A plain `!llm_model_kind(...)` inverts and rejects every
  // real model (found → SUCCESS → !false → true → "unavailable").
  if(llm_model_kind(model, &kind) != SUCCESS || kind != LLM_KIND_CHAT)
    return(false);

  return(ask_allowed(model, s));
}


// Gate an effort for !ask. Two independent membership tests and no
// ordering anywhere: the caller's allowlist says what this bot may ASK
// for, the model's declaration says what the provider will ACCEPT.
// `why` is filled only on refusal.
static bool
ask_effort_ok(llm_effort_t e, const char *model, const ask_scope_t *s,
    char *why, size_t why_sz)
{
  const char *wire = llm_effort_wire(e);
  bool        is_default;
  char        key[KV_KEY_SZ];
  const char *declared;

  if(e == LLM_EFFORT_UNSET)
    return(true);                 // nothing is sent; nothing to gate

  // The resolved default is always self-allowed, exactly as the resolved
  // model list is — a bot can always run its own configuration.
  is_default = s->def_effort.value != NULL
      && strcasecmp(wire, s->def_effort.value) == 0;

  if(!is_default
      && (!ask_tier_admits(s->effort_plugin, wire)
          || !ask_tier_admits(s->effort_bot,   wire)))
  {
    snprintf(why, why_sz, "effort '%s' is not allowed here", wire);
    return(false);
  }

  snprintf(key, sizeof(key), "llm.model.%s.efforts", model);
  declared = kv_get_str(key);

  // llm_effort_set_admits answers true on an EMPTY set — undeclared means
  // unmeasured, not forbidden (include/kv.h, the read-site rule) — so
  // there is no empty-check to write here, and writing one would refuse
  // every model whose set nobody has filled in yet.
  if(!llm_effort_set_admits(declared, e))
  {
    snprintf(why, why_sz, "%s accepts: %s", model, declared);
    return(false);
  }

  return(true);
}

// -----------------------------------------------------------------------
// Argument parsing
// -----------------------------------------------------------------------

// Append one whitespace-separated token to the query buffer with a
// single leading space before every token but the first. Silently drops
// tokens that would overflow — a truncated query beats a clobbered stack.
static void
ask_query_append(char *query, size_t cap, size_t *len, const char *tok)
{
  int wrote;

  if(*len >= cap)
    return;

  wrote = snprintf(query + *len, cap - *len, "%s%s",
      *len > 0 ? " " : "", tok);

  if(wrote > 0)
    *len += (size_t)wrote < cap - *len ? (size_t)wrote : cap - *len - 1;
}

// A whole decimal token, as -n takes it. Bounds are the caller's.
static bool
ask_parse_count(const char *tok, uint32_t *out)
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

// Split the raw argument string into the optional "-m <model>",
// "-e <effort>" and "-n <count>" selections and the residual query. Each
// flag is consumed on its first occurrence; a trailing flag with no
// following token is dropped. Anything else is query text, "-x" included —
// !ask is a natural-language surface and refusing an unknown dash-word
// would eat the question. For the same reason "-n" is a flag only when a
// number follows it: "what does -n do in grep" keeps both words.
static void
ask_parse_flags(const char *args, ask_flags_t *f, char *query,
    size_t query_cap)
{
  char   scratch[METHOD_TEXT_SZ];
  char  *save;
  size_t qlen = 0;

  snprintf(scratch, sizeof(scratch), "%s", args);
  memset(f, 0, sizeof(*f));
  query[0] = '\0';

  for(char *tok = strtok_r(scratch, " \t", &save); tok != NULL;
      tok = strtok_r(NULL, " \t", &save))
  {
    if(!f->have_model && strcmp(tok, "-m") == 0)
    {
      char *m = strtok_r(NULL, " \t", &save);

      if(m == NULL)
        continue;                    // trailing "-m" with no value: drop

      strlcpy(f->model, m, sizeof(f->model));
      f->have_model = true;
      continue;
    }

    if(!f->have_effort && strcmp(tok, "-e") == 0)
    {
      char *e = strtok_r(NULL, " \t", &save);

      if(e == NULL)
        continue;                    // trailing "-e" with no value: drop

      strlcpy(f->effort, e, sizeof(f->effort));
      f->have_effort = true;
      continue;
    }

    if(!f->have_n && strcmp(tok, "-n") == 0)
    {
      char *c = strtok_r(NULL, " \t", &save);

      if(c == NULL)
        continue;                    // trailing "-n" with no value: drop

      if(ask_parse_count(c, &f->n) == SUCCESS)
      {
        f->have_n = true;
        continue;
      }

      ask_query_append(query, query_cap, &qlen, tok);
      tok = c;                       // not a count: both words are query
    }

    ask_query_append(query, query_cap, &qlen, tok);
  }
}

// -----------------------------------------------------------------------
// Wrapped emission
// -----------------------------------------------------------------------
//
// The model cannot emit raw control bytes. Asked for "\033[1m" or "\x02"
// it reproduces the *notation* as literal text, which is what lands in the
// channel. So !ask advertises markup the model can actually type — the
// Markdown bold it already produces unprompted, plus <colour> tags — and
// color_markup_translate rewrites it into the method-agnostic markers from
// colors.h before anything below measures or emits a line. method_send()
// then translates those to the driver's native codes, so one answer
// renders correctly on IRC and on the botmanctl console alike.

// Formatting carried across wrapped lines. Every method drops formatting
// at a message boundary, so a continuation line must re-open whatever was
// still active when its predecessor broke.
typedef struct
{
  bool bold;
  char color;   // abstract marker id, or 0 for none
} ask_fmt_t;

static void
ask_fmt_apply(ask_fmt_t *fmt, char id)
{
  if(id == 'b')
    fmt->bold = !fmt->bold;

  else if(id == 'X')
  {
    fmt->bold  = false;
    fmt->color = 0;
  }

  else
    fmt->color = id;
}

// Append to a line under construction. Markers are cosmetic, so a full
// buffer drops them silently rather than truncating the answer.
static void
ask_line_put(char *line, size_t line_sz, size_t *li, const char *s)
{
  size_t n = strlen(s);

  if(*li + n >= line_sz)
    return;

  memcpy(line + *li, s, n);
  *li += n;
}

// Write `fmt` as a canonical marker sequence. Drivers have no "clear one
// attribute" code, so a state change resets and re-states everything.
static void
ask_fmt_emit(char *line, size_t line_sz, size_t *li, const ask_fmt_t *fmt)
{
  char m[3];

  ask_line_put(line, line_sz, li, "\x01X");

  if(fmt->color != 0)
  {
    m[0] = '\x01';
    m[1] = fmt->color;
    m[2] = '\0';
    ask_line_put(line, line_sz, li, m);
  }

  if(fmt->bold)
    ask_line_put(line, line_sz, li, "\x01" "b");
}

// Byte length of the next line: at most `cols` *visible* characters.
// Markers cost no columns, a multi-byte UTF-8 sequence counts as one, and
// the break prefers the last space in the window.
static size_t
ask_wrap_take(const char *s, size_t len, size_t cols)
{
  size_t i        = 0;
  size_t vis      = 0;
  size_t brk      = 0;
  bool   have_brk = false;

  while(i < len)
  {
    if(s[i] == '\x01' && i + 1 < len)
    {
      i += 2;
      continue;
    }

    if(vis == cols)
      break;

    if(s[i] == ' ')
    {
      brk      = i;
      have_brk = true;
    }

    i++;

    while(i < len && ((unsigned char)s[i] & 0xC0) == 0x80)
      i++;

    vis++;
  }

  if(i >= len)
    return(len);

  // brk == 0 would make no progress: hard-break the over-long word instead.
  return((have_brk && brk > 0) ? brk : i);
}

// -----------------------------------------------------------------------
// The queue
// -----------------------------------------------------------------------
//
// Two lists under one lock: a pending FIFO and an unordered in-flight set.
// A request is on exactly one of them from the moment the handler enqueues
// it until its completion frees it, which is what makes a per-caller quota
// simply "count your nodes in both".
//
// Nothing here ever blocks a caller. The handler appends and pumps; the
// pump submits while there are free slots; the engine's curl worker calls
// ask_done, which emits the answer, unlinks, and pumps again. ask_lock is
// never held across a cmd_reply, a KV read, or a submit.

static pthread_mutex_t ask_lock       = PTHREAD_MUTEX_INITIALIZER;

// Serialises one answer's lines against another's. A fan-out's answers
// land on different curl workers, often within the same second, and
// without this their lines interleave into nothing anyone can read.
//
// ⚠ This one IS held across cmd_reply, which ask_lock never is. That is
// safe because nothing else takes it: the only holder is ask_done's
// emission, which holds no other lock of ours while it waits, and a
// delivery path cannot re-enter ask_done on the same thread — completions
// run only on curl workers. Never take ask_lock under it.
static pthread_mutex_t ask_emit_lock  = PTHREAD_MUTEX_INITIALIZER;
static ask_req_t      *ask_queue_head = NULL;   // next to submit
static ask_req_t      *ask_queue_tail = NULL;
static ask_req_t      *ask_active     = NULL;   // in-flight set (unordered)
static uint32_t        ask_depth      = 0;      // queued, excluding in flight
static uint32_t        ask_active_n   = 0;      // in flight
static uint32_t        ask_id_seq     = 0;      // monotonic within a busy period

// A KV knob that must never be zero, since zero would stall the pump or
// deny every caller.
static uint32_t
ask_kv_count(const char *key, uint32_t fallback)
{
  uint32_t v = (uint32_t)kv_get_uint(key);

  return(v > 0 ? v : fallback);
}

// The queue identity of a caller: their authenticated username, or the one
// shared anonymous bucket. Callers must copy the result — for the anonymous
// case it is a string literal, for the other it is ctx-lifetime.
static const char *
ask_owner_of(const cmd_ctx_t *ctx)
{
  if(ctx->username != NULL && ctx->username[0] != '\0')
    return(ctx->username);

  return(ASK_ANON_OWNER);
}

// Whether `g` already has a leg in the lists ahead of `stop`, so it was
// counted there. Caller holds ask_lock.
static bool
ask_group_seen_locked(const ask_group_t *g, const ask_req_t *stop)
{
  for(const ask_req_t *r = ask_active; r != NULL; r = r->next)
  {
    if(r == stop)
      return(false);

    if(r->group == g)
      return(true);
  }

  for(const ask_req_t *r = ask_queue_head; r != NULL && r != stop;
      r = r->next)
    if(r->group == g)
      return(true);

  return(false);
}

// How many requests `owner` holds across both lists: a fan-out's legs are
// one request between them, so `-n` spends the quota once. The lists are a
// few dozen entries at most, which is what makes the rescan affordable.
// Caller holds ask_lock.
static uint32_t
ask_owner_count_locked(const char *owner)
{
  uint32_t n = 0;

  for(const ask_req_t *r = ask_active; r != NULL; r = r->next)
    if(strcasecmp(r->owner, owner) == 0
        && !ask_group_seen_locked(r->group, r))
      n++;

  for(const ask_req_t *r = ask_queue_head; r != NULL; r = r->next)
    if(strcasecmp(r->owner, owner) == 0
        && !ask_group_seen_locked(r->group, r))
      n++;

  return(n);
}

// Free one leg, and its group with the last of them. Caller must NOT hold
// ask_lock. Taken from the in-flight set if it is there; a leg that never
// reached it (refused at admission, or drained at deinit) is simply not
// found, which is the same unlink done zero times.
static void
ask_retire(ask_req_t *r)
{
  ask_req_t  **link;
  ask_group_t *g = r->group;
  bool         last;

  pthread_mutex_lock(&ask_lock);

  for(link = &ask_active; *link != NULL; link = &(*link)->next)
    if(*link == r)
    {
      *link = r->next;
      r->next = NULL;
      ask_active_n--;
      break;
    }

  last = --g->refs == 0;
  pthread_mutex_unlock(&ask_lock);

  mem_free(r);

  if(last)
    mem_free(g);
}

// Hand r to the inference engine. On SUCCESS the request owns r and
// ask_done fires exactly once on a curl worker — r must not be touched
// again here. On FAIL no callback will ever fire and r is still ours.
static bool
ask_submit_one(ask_req_t *r)
{
  llm_message_t     msgs[2];
  llm_chat_params_t p;
  size_t            n = 0;

  memset(msgs, 0, sizeof(msgs));   // header: blocks ptr must be zeroed

  // Both message bodies are the request's own storage, so they outlive
  // this frame — which they must, since the pump may run here from a curl
  // worker with the originating dispatch long gone.
  if(r->prepend[0] != '\0')
  {
    msgs[n].role    = LLM_ROLE_SYSTEM;
    msgs[n].content = r->prepend;
    n++;
  }

  msgs[n].role    = LLM_ROLE_USER;
  msgs[n].content = r->query;
  n++;

  p            = (llm_chat_params_t){ 0 };
  p.max_tokens = r->max_tokens;
  p.effort     = r->effort;
  p.purpose    = "ask";

  r->begin = time(NULL);

  // llm_chat_submit uses SUCCESS(=false)/FAIL(=true): on a successful
  // enqueue the async request OWNS r and frees it via ask_done. A plain
  // `!llm_chat_submit(...)` inverts that — it took the failure branch on
  // SUCCESS, freeing r out from under the in-flight request (use-after-
  // free + double-free in ask_done). Compare against SUCCESS explicitly.
  if(llm_chat_submit(r->models.name[r->cur], &p, msgs, n, ask_done, NULL, r)
      != SUCCESS)
    return(FAIL);

  return(SUCCESS);
}

// Move r on to the first candidate no leg of its group holds, and claim
// it. FAIL: every model on the list is spoken for, and r stays where it was.
// For an ordinary !ask that is simply the next one down the list.
static bool
ask_advance(ask_req_t *r)
{
  ask_group_t *g = r->group;

  pthread_mutex_lock(&ask_lock);

  for(uint32_t i = 0; i < r->models.n; i++)
    if((g->claimed & (1U << i)) == 0)
    {
      g->claimed |= 1U << i;
      r->cur      = i;
      pthread_mutex_unlock(&ask_lock);
      return(SUCCESS);
    }

  pthread_mutex_unlock(&ask_lock);
  return(FAIL);
}

// Record what the candidate on the wire came back with, for the line that
// says why a later one answered. Only r's owner writes or reads `tried`.
static void
ask_tried_add(ask_req_t *r, const char *what)
{
  if(r->tried[0] != '\0')
    strlcat(r->tried, " · ", sizeof r->tried);

  strlcat(r->tried, r->models.name[r->cur], sizeof r->tried);
  strlcat(r->tried, " ", sizeof r->tried);
  strlcat(r->tried, what, sizeof r->tried);
}

// Submit r on its current candidate, walking on past any the engine refuses
// on the spot — one switched off since enqueue. SUCCESS: in flight, the
// engine owns r and it must not be touched again. FAIL: nothing left to
// try, and r is still ours.
static bool
ask_submit_from(ask_req_t *r)
{
  while(ask_submit_one(r) != SUCCESS)
  {
    ask_tried_add(r, "unavailable");

    if(ask_advance(r) != SUCCESS)
      return(FAIL);
  }

  return(SUCCESS);
}

// Whether a failure is the model's to own, so the next candidate may take
// the same question. A 400 is about the request — the question, a
// parameter — and the next model would refuse it too, on somebody else's
// bill; so would any other 4xx but auth, an account out of credit (402 —
// Google's prepay ran dry 12-06), a missing model, a timeout and a rate
// limit. No status at all is a transfer that never got an answer, and a
// 2xx here is a body that could not be read.
static bool
ask_failure_moves_on(long status)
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

// Fill every free in-flight slot from the FIFO. Safe to call from any
// thread with ask_lock unheld; a request that fails to submit synchronously
// is reported, dropped, and the drain continues.
static void
ask_pump(void)
{
  char line[ASK_LINE_SZ];

  for(;;)
  {
    ask_req_t *r;
    uint32_t   max_running;

    // Read the knob outside the lock: KV has a lock of its own and this
    // one is never held across another.
    max_running = ask_kv_count("plugin.ask.max_running", 1);

    pthread_mutex_lock(&ask_lock);

    if(ask_queue_head == NULL || ask_active_n >= max_running)
    {
      // Fully idle: restart numbering so a quiet channel sees #1 again
      // rather than #4711.
      if(ask_queue_head == NULL && ask_active_n == 0)
        ask_id_seq = 0;

      pthread_mutex_unlock(&ask_lock);
      return;
    }

    r              = ask_queue_head;
    ask_queue_head = r->next;

    if(ask_queue_head == NULL)
      ask_queue_tail = NULL;

    ask_depth--;

    r->next    = ask_active;
    ask_active = r;
    ask_active_n++;

    pthread_mutex_unlock(&ask_lock);

    if(ask_submit_from(r) == SUCCESS)
      continue;                        // in flight; keep filling slots

    snprintf(line, sizeof(line), "ask: nothing would take the query — %s",
        r->tried);
    cmd_reply(&r->ctx, line);
    ask_retire(r);
  }
}

// -----------------------------------------------------------------------
// Async completion
// -----------------------------------------------------------------------

// Whether an answer has nothing the emit loop would print: empty, or
// whitespace and newlines only.
static bool
ask_blank(const char *s)
{
  for(; *s != '\0'; s++)
    if(!isspace((unsigned char)*s))
      return(false);

  return(true);
}

// Runs on a curl worker thread: emit the answer line-by-line (flood-
// capped), free the per-request closure, then release the slot it held and
// pump the next request. Light work only.
static void
ask_done(const llm_chat_response_t *resp)
{
  ask_req_t  *r = (ask_req_t *)resp->user_data;
  cmd_ctx_t   ctx;
  char        line[ASK_LINE_SZ];
  char       *text;
  size_t      text_sz;
  const char *p;
  uint32_t    max_lines;
  size_t      max_cols;
  ask_fmt_t   fmt          = { false, 0 };
  uint32_t    emitted      = 0;
  bool        flood_capped = false;
  bool        fanout;

  ctx     = r->ctx;
  ctx.msg = &r->msg;
  fanout  = r->group->legs > 1;

  if(!resp->ok || resp->content == NULL || ask_blank(resp->content))
  {
    const char *err;
    char        what[24];
    char        empty[96];

    // A 200 with nothing in `content` parses as success — the engine has
    // already WARNed why (llm_warn_empty_chat) — and the emit loop below
    // skips blank lines, so until board #127 the caller got silence. It
    // is the model's failure, and the next candidate may answer.
    if(resp->ok && resp->content != NULL)
    {
      if(resp->completion_tokens > 0)
        snprintf(empty, sizeof empty, "empty reply (%u tokens, none of"
            " them answer text)", resp->completion_tokens);
      else
        strlcpy(empty, "empty reply (no tokens)", sizeof empty);

      err = empty;
      strlcpy(what, "empty", sizeof what);
    }

    else
    {
      err = resp->error != NULL ? resp->error : "no response";

      if(resp->http_status > 0)
        snprintf(what, sizeof(what), "%ld", resp->http_status);
      else
        strlcpy(what, "no reply", sizeof what);
    }

    ask_tried_add(r, what);

    // On to the next candidate when the failure was the model's. On
    // SUCCESS the engine owns r again and this completion is over — r may
    // already be inside a second ask_done on another worker.
    if(ask_failure_moves_on(resp->http_status) && ask_advance(r) == SUCCESS
        && ask_submit_from(r) == SUCCESS)
      return;

    // One model tried: its own error, as before lists existed — unless
    // other answers are arriving beside it, when the line has to say whose
    // error it is. More than one tried: who said what, then the last error
    // in full.
    if(strstr(r->tried, " · ") == NULL && !fanout)
      snprintf(line, sizeof(line), "ask: %s", err);
    else
      snprintf(line, sizeof(line), "ask: %s — %s", r->tried, err);

    cmd_reply(&ctx, line);
    goto cleanup;
  }

  pthread_mutex_lock(&ask_emit_lock);

  // A fan-out answer opens with the model that gave it, since the reader
  // is comparing them. An ordinary one names its model only when a later
  // candidate answered, with what the ones before it said — a reader
  // weighs an answer by who gave it.
  if(fanout)
  {
    if(r->tried[0] != '\0')
      snprintf(line, sizeof(line), CLR_BOLD "▸ %s" CLR_RESET "  " CLR_GRAY
          "after %s" CLR_RESET, r->models.name[r->cur], r->tried);
    else
      snprintf(line, sizeof(line), CLR_BOLD "▸ %s" CLR_RESET,
          r->models.name[r->cur]);

    cmd_reply(&ctx, line);
  }

  else if(r->tried[0] != '\0')
  {
    snprintf(line, sizeof(line), CLR_GRAY "ask: %s — answered by %s"
        CLR_RESET, r->tried, r->models.name[r->cur]);
    cmd_reply(&ctx, line);
  }

  max_lines = r->max_lines;
  if(max_lines == 0)
    max_lines = 1;

  max_cols = r->max_cols;
  if(max_cols == 0)
    max_cols = ASK_WRAP_COLS;

  else if(max_cols > ASK_WRAP_COLS_MAX)
    max_cols = ASK_WRAP_COLS_MAX;

  // Rewrite the model's markup into abstract markers up front, so the wrap
  // below measures the answer as the channel will see it rather than
  // counting tag bytes nobody renders.
  text_sz = strlen(resp->content) + 1;
  text    = mem_alloc(ASK_CMD_CTX, "markup", text_sz);
  color_markup_translate(text, text_sz, resp->content);

  for(p = text; *p != '\0' && !flood_capped; )
  {
    const char *nl  = strchr(p, '\n');
    size_t      seg = (nl != NULL) ? (size_t)(nl - p) : strlen(p);
    size_t      off;

    // Strip a trailing CR (provider CRLF).
    if(seg > 0 && p[seg - 1] == '\r')
      seg--;

    // Word-wrap the logical line to max_cols so a long model line becomes
    // several readable IRC lines, each counting toward the flood cap. An
    // empty line (seg == 0) is skipped by the loop condition.
    for(off = 0; off < seg && !flood_capped; )
    {
      size_t take = ask_wrap_take(p + off, seg - off, max_cols);
      size_t li   = 0;

      if(emitted >= max_lines)
      {
        cmd_reply(&ctx, "…(truncated)");
        flood_capped = true;
        break;
      }

      // Re-open formatting the previous line broke in the middle of.
      if(fmt.bold || fmt.color != 0)
        ask_fmt_emit(line, sizeof(line), &li, &fmt);

      for(size_t i = 0; i < take; )
      {
        if(p[off + i] == '\x01' && i + 1 < take)
        {
          ask_fmt_apply(&fmt, p[off + i + 1]);
          ask_fmt_emit(line, sizeof(line), &li, &fmt);
          i += 2;
          continue;
        }

        if(li + 1 < sizeof(line))
          line[li++] = p[off + i];

        i++;
      }

      // Close the line explicitly: a client that carried formatting past a
      // message boundary would tint everything the bot says afterwards.
      if(fmt.bold || fmt.color != 0)
        ask_line_put(line, sizeof(line), &li, "\x01X");

      line[li] = '\0';
      cmd_reply(&ctx, line);
      emitted++;

      off += take;

      // Skip whitespace we broke on so the next line has no leading space.
      while(off < seg && p[off] == ' ')
        off++;
    }

    if(nl == NULL)
      break;

    p = nl + 1;
  }

  // The model stopped because it hit its token ceiling, not because the
  // answer was complete: signal it so the user can tell a short answer from
  // a guillotined one. Skip when we already cut the reply for IRC flood
  // (that path prints its own "…(truncated)" — a different cause).
  if(!flood_capped && resp->finish_reason != NULL
      && strcasecmp(resp->finish_reason, "length") == 0)
    cmd_reply(&ctx, r->max_tokens > 0
        ? "⋯ (answer cut off at the model's token limit — ask a"
          " narrower question or raise plugin.ask.max_tokens)"
        : "⋯ (answer cut off at the model's token limit — ask a"
          " narrower question)");

  pthread_mutex_unlock(&ask_emit_lock);
  mem_free(text);

cleanup:
  ask_retire(r);
  ask_pump();
}

// -----------------------------------------------------------------------
// Command handlers
// -----------------------------------------------------------------------

// The candidates for one request, into `out`. With `-m` that is the one
// model named, or a refusal. Without it, every entry of the resolved list
// usable at this effort, in order: an entry that is disabled, unregistered
// or refuses the effort is skipped rather than refused, since the next one
// may serve. `why` is filled only on FAIL, with the reason the first entry
// was dropped — that is the model the caller was expecting.
static bool
ask_pick_models(const ask_flags_t *f, const ask_scope_t *s, llm_effort_t e,
    ask_models_t *out, char *why, size_t why_sz)
{
  char skip[ASK_CMD_REPLY_SZ];

  out->n = 0;
  why[0] = '\0';

  if(f->have_model)
  {
    if(!ask_model_ok(f->model, s))
    {
      snprintf(why, why_sz,
          "unknown or unavailable model '%s' — try show ask", f->model);
      return(FAIL);
    }

    // Effort is gated AFTER the model: "gpl accepts: low,medium,high" is
    // nonsense advice about a model the caller cannot reach anyway.
    if(!ask_effort_ok(e, f->model, s, why, why_sz))
      return(FAIL);

    strlcpy(out->name[0], f->model, sizeof out->name[0]);
    out->n = 1;
    return(SUCCESS);
  }

  if(s->list.n == 0)
  {
    strlcpy(why, "ask: no model configured — set plugin.ask.models", why_sz);
    return(FAIL);
  }

  for(uint32_t i = 0; i < s->list.n; i++)
  {
    const char *m      = s->list.name[i];
    bool        usable = ask_model_ok(m, s);

    if(!usable)
      snprintf(skip, sizeof(skip),
          "'%s' is disabled or unregistered — try show ask", m);
    else
      usable = ask_effort_ok(e, m, s, skip, sizeof(skip));

    if(usable)
    {
      strlcpy(out->name[out->n++], m, sizeof out->name[0]);
      continue;
    }

    if(why[0] == '\0')
      strlcpy(why, skip, why_sz);
  }

  return(out->n > 0 ? SUCCESS : FAIL);
}

// Whether `-n` may run here, and the most it may ask for: FAIL, with `why`
// filled, when it is switched off, combined with -m, or out of range. The
// bound is the plugin's max_parallel and the length of the list — the list
// as configured, so a model that happens to be down does not change what a
// caller may type; it changes how many answer.
static bool
ask_check_count(const ask_flags_t *f, const ask_scope_t *s, char *why,
    size_t why_sz)
{
  uint32_t max_parallel = (uint32_t)kv_get_uint("plugin.ask.max_parallel");
  uint32_t bound;

  if(f->have_model)
  {
    strlcpy(why, "ask: -m names one model and -n asks several — use one"
        " or the other", why_sz);
    return(FAIL);
  }

  if(max_parallel <= 1)
  {
    strlcpy(why, "ask: -n is turned off here (plugin.ask.max_parallel)",
        why_sz);
    return(FAIL);
  }

  bound = max_parallel < s->list.n ? max_parallel : s->list.n;

  if(bound < 2)
  {
    strlcpy(why, "ask: -n needs two models on the list, and it has one",
        why_sz);
    return(FAIL);
  }

  if(f->n < 2 || f->n > bound)
  {
    snprintf(why, why_sz, "ask: -n takes 2 to %u here", bound);
    return(FAIL);
  }

  return(SUCCESS);
}

// "a · b · c" — the models a fan-out's legs start on, for the line that
// acknowledges it.
static void
ask_leg_names(const ask_models_t *m, uint32_t legs, char *out, size_t cap)
{
  out[0] = '\0';

  for(uint32_t i = 0; i < legs; i++)
  {
    if(i > 0)
      strlcat(out, " · ", cap);

    strlcat(out, m->name[i], cap);
  }
}

static void
ask_cmd_handler(const cmd_ctx_t *ctx)
{
  ask_req_t         *r;
  ask_req_t         *leg[ASK_MODELS_MAX];
  ask_group_t       *g;
  const char        *bot_name;
  const char        *want_effort;
  ask_scope_t        scope;
  ask_flags_t        flags;
  ask_models_t       models;
  llm_effort_t       effort;
  char               query[METHOD_TEXT_SZ];
  char               reply[ASK_CMD_REPLY_SZ];
  bool               anon;
  uint32_t           quota;
  uint32_t           held;
  uint32_t           max_queue;
  uint32_t           max_running;
  uint32_t           ahead = 0;
  uint32_t           legs  = 1;
  uint32_t           id;
  bool               waiting;
  char               names[ASK_MODELS_MAX * (ASK_MODEL_SZ + 4)];

  static const char usage[] =
      "Usage: ask [-m <model> | -n <count>] [-e <effort>] <query>"
      "  ·  show ask reports the defaults";

  if(ctx->args == NULL || ctx->args[0] == '\0')
  {
    cmd_reply(ctx, usage);
    return;
  }

  ask_parse_flags(ctx->args, &flags, query, sizeof(query));

  if(query[0] == '\0')
  {
    cmd_reply(ctx, usage);
    return;
  }

  bot_name = (ctx->bot != NULL) ? bot_inst_name(ctx->bot) : NULL;
  ask_scope_resolve(bot_name, &scope);

  want_effort = flags.have_effort ? flags.effort : scope.def_effort.value;

  if(llm_effort_from_str(want_effort, &effort) != SUCCESS)
  {
    snprintf(reply, sizeof(reply),
        "unknown effort '%s' — one of: none minimal low medium high xhigh max",
        want_effort);
    cmd_reply(ctx, reply);
    return;
  }

  if(flags.have_n
      && ask_check_count(&flags, &scope, reply, sizeof(reply)) != SUCCESS)
  {
    cmd_reply(ctx, reply);
    return;
  }

  if(ask_pick_models(&flags, &scope, effort, &models, reply, sizeof(reply))
      != SUCCESS)
  {
    cmd_reply(ctx, reply);
    return;
  }

  // As many legs as were asked for and the list can still field: a model
  // that is down or refuses the effort was dropped by the pick, and asking
  // fewer beats refusing the question.
  if(flags.have_n)
    legs = flags.n < models.n ? flags.n : models.n;

  // Everything the request will need is snapshotted here, on the dispatch
  // thread. The submit that consumes it may run much later on a curl
  // worker draining behind somebody else's completion, and no live KV or
  // prepend file is read off that thread.
  r = mem_alloc(ASK_CMD_CTX, "req", sizeof(*r));
  memset(r, 0, sizeof(*r));
  r->ctx        = *ctx;
  r->effort     = effort;
  r->max_tokens = scope.max_tokens;
  r->max_lines  = scope.max_lines;
  r->max_cols   = scope.max_cols;

  if(ctx->msg != NULL)
    r->msg = *ctx->msg;

  r->ctx.msg      = &r->msg;
  r->ctx.args     = NULL;
  r->ctx.username = NULL;
  r->ctx.parsed   = NULL;
  r->ctx.data     = NULL;

  strlcpy(r->owner, ask_owner_of(ctx), sizeof r->owner);
  strlcpy(r->query, query,             sizeof r->query);
  r->models = models;

  // Prepend-file contents become the one-shot system prompt. Resolved
  // bot tier first, then plugin, and read fresh so
  // edits to the file take effect without a reload. FAIL leaves the buffer
  // empty, which is exactly "no system message" — the return carries
  // nothing the buffer does not.
  (void)ask_read_prepend(bot_name, r->prepend, sizeof(r->prepend));

  // The legs: one copy of the request per model asked, each starting on
  // its own entry of the list. The group claims those entries up front, so
  // a leg that has to move on can only take a model nobody is using.
  g          = mem_alloc(ASK_CMD_CTX, "group", sizeof(*g));
  g->legs    = legs;
  g->refs    = legs;
  g->claimed = (1U << legs) - 1;         // legs <= ASK_MODELS_MAX < 32
  r->group   = g;
  r->cur     = 0;
  leg[0]     = r;

  for(uint32_t i = 1; i < legs; i++)
  {
    leg[i]      = mem_alloc(ASK_CMD_CTX, "req", sizeof(*r));
    *leg[i]     = *r;
    leg[i]->cur = i;
  }

  // Every knob the admission test needs is read before the lock is taken:
  // KV has a lock of its own, and ask_lock is never held across it.
  anon         = (strcasecmp(r->owner, ASK_ANON_OWNER) == 0);
  quota        = ask_kv_count(anon ? "plugin.ask.max_per_anonymous"
                                   : "plugin.ask.max_per_user", 1);
  max_queue    = (uint32_t)kv_get_uint("plugin.ask.max_queue");
  max_running = ask_kv_count("plugin.ask.max_running", 1);

  pthread_mutex_lock(&ask_lock);

  held = ask_owner_count_locked(r->owner);

  if(held >= quota)
  {
    pthread_mutex_unlock(&ask_lock);

    if(anon)
      snprintf(reply, sizeof(reply),
          "ask: %u quer%s already running for unidentified users — "
          "identify yourself for your own slot, or try again shortly",
          quota, quota == 1 ? "y is" : "ies are");
    else
      snprintf(reply, sizeof(reply),
          "ask: you already have %u quer%s in the queue — "
          "let %s finish first",
          quota, quota == 1 ? "y" : "ies", quota == 1 ? "it" : "them");

    cmd_reply(ctx, reply);

    for(uint32_t i = 0; i < legs; i++)
      ask_retire(leg[i]);

    return;
  }

  // A fan-out is admitted whole or not at all: half a comparison is not
  // what was asked for.
  if(max_queue > 0 && ask_depth + legs > max_queue)
  {
    pthread_mutex_unlock(&ask_lock);
    cmd_reply(ctx, "ask: too many questions queued right now — "
        "try again shortly");

    for(uint32_t i = 0; i < legs; i++)
      ask_retire(leg[i]);

    return;
  }

  id = ++ask_id_seq;

  for(uint32_t i = 0; i < legs; i++)
  {
    leg[i]->id = id;

    if(ask_queue_tail != NULL)
      ask_queue_tail->next = leg[i];
    else
      ask_queue_head = leg[i];

    ask_queue_tail = leg[i];
    ask_depth++;
  }

  // Everything already committed has to finish before this one starts.
  waiting = (ask_active_n + ask_depth) > max_running;

  if(waiting)
    ahead = ask_active_n + ask_depth - legs;

  pthread_mutex_unlock(&ask_lock);

  // Past the unlock no leg is ours to read — a pump on another thread may
  // already have one in flight — so this says what it has from locals.
  // A fan-out always says which models it asked: answers arrive one by
  // one, and the reader should know how many to wait for — and a -n only
  // one model could take says so, or the lone answer reads as the flag
  // having been ignored.
  if(legs > 1 || flags.have_n)
  {
    char fewer[64] = "";

    ask_leg_names(&models, legs, names, sizeof(names));

    if(legs < flags.n)
      snprintf(fewer, sizeof(fewer), " (%u of %u can take it)", legs,
          flags.n);

    // `ahead` is what was committed before this request. Fewer than the
    // slots means some legs start now and the rest wait for a free one.
    if(waiting && ahead < max_running)
      snprintf(reply, sizeof(reply), CLR_GRAY "ask #%u: asking %s%s — %u"
          " now, the rest as slots free (plugin.ask.max_running)" CLR_RESET,
          id, names, fewer, max_running - ahead);
    else if(waiting)
      snprintf(reply, sizeof(reply), CLR_GRAY "ask: queued as #%u (%u ahead)"
          " — asking %s%s" CLR_RESET, id, ahead, names, fewer);
    else
      snprintf(reply, sizeof(reply), CLR_GRAY "ask #%u: asking %s%s"
          CLR_RESET, id, names, fewer);

    cmd_reply(ctx, reply);
  }

  else if(waiting)
  {
    snprintf(reply, sizeof(reply), "ask: queued as #%u (%u ahead)", id,
        ahead);
    cmd_reply(ctx, reply);
  }

  // A leg may complete and be freed inside this call.
  ask_pump();
}

// -----------------------------------------------------------------------
// !show ask — one model, so a card and not a table
//
// A column whose value is identical on every row carries no information
// (include/display.h). The menu that stood here had three — service,
// model, model id — and every one of them was the registry restated,
// identical for every caller, describing N models when !ask will use
// exactly one. What it never said was which model, chosen by which tier,
// at what effort, under what ceilings. That is a card.
//
// `show imagine` keeps its table because the same rule comes out the
// other way there: its rows carry per-model counters and they differ.
// -----------------------------------------------------------------------

#define ASK_CARD_INDENT      2
#define ASK_CARD_LABEL       8
#define ASK_CARD_VALUE_COLS  (DISPLAY_COLS - ASK_CARD_INDENT \
                              - ASK_CARD_LABEL - 2)   // ": "
#define ASK_CARD_FIELD_SZ    128    // a registry model id, at its widest
#define ASK_CARD_CELL_SZ     256    // a fitted cell: 90 columns of UTF-8
#define ASK_CARD_ALLOWED_SZ  512
#define ASK_CARD_EFFORTS_SZ  128    // a declared effort set is a short CSV

// One card line, its value already coloured and already fitted.
static void
ask_card(const cmd_ctx_t *ctx, const char *label, const char *value)
{
  char line[ASK_LINE_SZ];

  snprintf(line, sizeof(line), "%*s%-*s: %s", ASK_CARD_INDENT, "",
      ASK_CARD_LABEL, label, value);
  cmd_reply(ctx, line);
}

// A card line whose value is one raw string: fit, then colour. Never the
// other way round — display_fit measures columns and a colour marker is
// two bytes of none (include/display.h).
static void
ask_card_text(const cmd_ctx_t *ctx, const char *label, const char *color,
    const char *text)
{
  char cell [ASK_CARD_CELL_SZ];
  char value[ASK_CMD_REPLY_SZ];

  display_fit(text, ASK_CARD_VALUE_COLS - 1, cell, sizeof(cell), "…");
  snprintf(value, sizeof(value), "%s%s" CLR_RESET, color, cell);
  ask_card(ctx, label, value);
}

// What the card needs out of the registry, gathered in the single pass
// llm_model_iterate gives us.
//
// ⚠ The callback below runs under the registry's read lock. It touches
// neither the engine nor KV — both take locks of their own, and the one
// that matters here is the read lock a nested llm_model_exists would take
// recursively. Everything else this card prints is read after the walk.
typedef struct
{
  bool found;                           // registered at all
  bool usable;                          // enabled, and a chat model
  char service [ASK_CARD_FIELD_SZ];
  char model_id[ASK_CARD_FIELD_SZ];
} ask_card_entry_t;

typedef struct
{
  const ask_scope_t *scope;
  ask_card_entry_t   entry[ASK_MODELS_MAX];          // one per list name
  char               allowed[ASK_CARD_ALLOWED_SZ];   // space-separated names
  uint32_t           n_allowed;
} ask_card_state_t;

static void
ask_card_model_cb(const char *name, llm_kind_t kind,
    const char *service_name, const char *model_id,
    uint32_t embed_dim, uint32_t max_context, float default_temp,
    bool enabled, void *user)
{
  ask_card_state_t  *st = (ask_card_state_t *)user;
  const ask_scope_t *s  = st->scope;

  (void)embed_dim;
  (void)max_context;
  (void)default_temp;

  for(uint32_t i = 0; i < s->list.n; i++)
  {
    ask_card_entry_t *e = &st->entry[i];

    if(e->found || strcasecmp(name, s->list.name[i]) != 0)
      continue;

    e->found  = true;
    e->usable = enabled && kind == LLM_KIND_CHAT;
    strlcpy(e->service,  service_name != NULL ? service_name : "",
        sizeof e->service);
    strlcpy(e->model_id, model_id != NULL ? model_id : "",
        sizeof e->model_id);
  }

  if(kind != LLM_KIND_CHAT || !enabled || !ask_allowed(name, s))
    return;

  st->n_allowed++;

  if(st->allowed[0] != '\0')
    strlcat(st->allowed, " ", sizeof st->allowed);

  strlcat(st->allowed, name, sizeof st->allowed);
}

// `model` — the first entry of the list: the name, the id it stands for,
// and the service that serves it. An entry !ask will skip is the case
// worth spelling out — a dead name in a model KV is how a deleted gf35,
// and later gfll and g25f, kept bots refusing every !ask for months.
static void
ask_card_model(const cmd_ctx_t *ctx, const ask_card_entry_t *e,
    const char *model)
{
  char cell [ASK_CARD_FIELD_SZ];
  char value[ASK_CMD_REPLY_SZ];
  int  left;

  if(model == NULL)
  {
    ask_card(ctx, "model", CLR_RED "(none configured)" CLR_RESET);
    return;
  }

  if(!e->usable)
  {
    snprintf(value, sizeof(value), CLR_WHITE "%s" CLR_RESET "   " CLR_YELLOW
        "⚠ %s — ask skips it" CLR_RESET, model,
        e->found ? "disabled" : "not registered");
    ask_card(ctx, "model", value);
    return;
  }

  // The id is the elastic cell and pays for whatever the name and the
  // service spend; three spaces and the separator are the rest.
  left = ASK_CARD_VALUE_COLS - (int)display_vis_len(model) - 3 - 5
      - (int)display_vis_len(e->service);

  display_fit(e->model_id, left > 8 ? left : 8, cell, sizeof(cell), "…");

  snprintf(value, sizeof(value), CLR_WHITE "%s" CLR_RESET "   " CLR_GRAY
      "%s" CLR_RESET "  ·  " CLR_CYAN "%s" CLR_RESET, model, cell,
      e->service);
  ask_card(ctx, "model", value);
}

// `then` — the rest of the list, in the order !ask falls through to it. An
// entry it will skip is red and crossed: the list still reads as written,
// which is what the operator has to edit.
static void
ask_card_then(const cmd_ctx_t *ctx, const ask_card_state_t *st)
{
  const ask_models_t *list = &st->scope->list;
  char                value[ASK_CMD_REPLY_SZ];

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

  ask_card(ctx, "then", value);
}

// `accepts` — the model's declared effort set, and the warning that comes
// with a set refusing `none`: omitting the field on a thinking-only model
// returns a 200 with empty content, which is the failure that went
// unnoticed for eleven hours. One derivation, two renderers — the test is
// llm_effort_set_admits, never a second copy of it.
static void
ask_card_accepts(const cmd_ctx_t *ctx, const char *model)
{
  char        key[KV_KEY_SZ];
  char        set[ASK_CARD_EFFORTS_SZ];
  char        value[ASK_CMD_REPLY_SZ];
  const char *csv;

  snprintf(key, sizeof(key), "llm.model.%s.efforts", model);
  csv = kv_get_str(key);

  // ⚠ Absent means UNDECLARED, which admits everything. A reader shown a
  // blank draws the opposite conclusion (include/kv.h, the read-site rule).
  if(csv == NULL || csv[0] == '\0')
  {
    ask_card(ctx, "accepts", CLR_GRAY "undeclared — nobody has measured this"
        " model, not \"none accepted\"" CLR_RESET);
    return;
  }

  // Space-separated so it reads as a set rather than a CSV to paste back,
  // and otherwise verbatim: an unrecognised token is the operator's typo,
  // and swallowing it here hides the refusal `!ask -e` will hand back.
  strlcpy(set, csv, sizeof set);

  for(char *p = set; *p != '\0'; p++)
    if(*p == ',')
      *p = ' ';

  snprintf(value, sizeof(value), CLR_WHITE "%s" CLR_RESET "%s", set,
      llm_effort_set_admits(csv, LLM_EFFORT_NONE) ? ""
          : "   " CLR_YELLOW "⚠ thinking-only" CLR_RESET);
  ask_card(ctx, "accepts", value);
}

// `queue` — a one-line summary, plus the three quotas that are configured
// and invisible. A caller refused with "queue full" has no way to learn the
// number otherwise. The rows themselves are `!show ask queue`.
static void
ask_card_queue(const cmd_ctx_t *ctx, uint32_t running, uint32_t max_running,
    uint32_t depth)
{
  char     value[ASK_CMD_REPLY_SZ];
  char     deep [32];
  uint32_t max_queue;

  max_queue = (uint32_t)kv_get_uint("plugin.ask.max_queue");

  if(max_queue > 0)
    snprintf(deep, sizeof(deep), "%u deep", max_queue);
  else
    strlcpy(deep, "unbounded", sizeof deep);

  snprintf(value, sizeof(value),
      "%s  (%u/%u running, %u waiting)   " CLR_GRAY
      "quotas %u/user · %u/anon · %s" CLR_RESET,
      running > 0 ? CLR_YELLOW "busy" CLR_RESET : "idle",
      running, max_running, depth,
      ask_kv_count("plugin.ask.max_per_user", 1),
      ask_kv_count("plugin.ask.max_per_anonymous", 1),
      deep);
  ask_card(ctx, "queue", value);
}

static void
show_ask_handler(const cmd_ctx_t *ctx)
{
  ask_card_state_t  st;
  ask_scope_t       scope;
  const char       *bot_name;
  const char       *model;
  char              value[ASK_CMD_REPLY_SZ];
  uint32_t          running;
  uint32_t          depth;
  uint32_t          max_running;

  bot_name     = (ctx->bot != NULL) ? bot_inst_name(ctx->bot) : NULL;
  max_running = ask_kv_count("plugin.ask.max_running", 1);
  ask_scope_resolve(bot_name, &scope);

  pthread_mutex_lock(&ask_lock);
  running = ask_active_n;
  depth   = ask_depth;
  pthread_mutex_unlock(&ask_lock);

  memset(&st, 0, sizeof(st));
  st.scope = &scope;
  llm_model_iterate(ask_card_model_cb, &st);

  model = scope.list.n > 0 ? scope.list.name[0] : NULL;

  cmd_reply(ctx, CLR_BOLD "ask" CLR_RESET
      "  ·  one-shot LLM query, no memory");

  ask_card_model(ctx, &st.entry[0], model);

  if(scope.list.n > 1)
    ask_card_then(ctx, &st);

  if(model != NULL)
    ask_card_text(ctx, "from", CLR_GRAY, scope.models.key);

  // ⛔ No value when nothing is set: printing one the plugin would not
  // send is worse than printing none. Each model's own
  // llm.model.<name>.reasoning_effort decides in that case.
  if(scope.def_effort.value == NULL)
    ask_card(ctx, "effort", CLR_GRAY "unset — each model's own default" CLR_RESET);

  else
  {
    snprintf(value, sizeof(value), CLR_WHITE "%s" CLR_RESET "   " CLR_GRAY
        "from %s" CLR_RESET, scope.def_effort.value, scope.def_effort.key);
    ask_card(ctx, "effort", value);
  }

  // For the first entry !ask will actually send to, which is the one
  // whose refusal a caller of -e meets first.
  for(uint32_t i = 0; i < scope.list.n; i++)
    if(st.entry[i].usable)
    {
      ask_card_accepts(ctx, scope.list.name[i]);
      break;
    }

  // Ceilings a caller hits without ever being told the number.
  if(scope.max_tokens > 0)
    snprintf(value, sizeof(value), "%u tokens  ·  %u lines  ·  %u columns",
        scope.max_tokens, scope.max_lines, scope.max_cols);
  else
    snprintf(value, sizeof(value), "model's default tokens  ·  %u lines  ·  %u"
        " columns", scope.max_lines, scope.max_cols);

  ask_card(ctx, "limits", value);

  // -n's range here: the plugin's cap, bounded by the list it draws from.
  {
    uint32_t mp    = (uint32_t)kv_get_uint("plugin.ask.max_parallel");
    uint32_t bound = mp < scope.list.n ? mp : scope.list.n;

    if(bound >= 2)
    {
      snprintf(value, sizeof(value), "-n 2…%u" CLR_GRAY "  ·  that many"
          " models at once, from the list" CLR_RESET, bound);
      ask_card(ctx, "parallel", value);
    }

    else
      ask_card(ctx, "parallel", CLR_GRAY "off  ·  plugin.ask.max_parallel"
          CLR_RESET);
  }

  // The constraint, not a catalogue. With every tier open there is nothing
  // here a caller does not already have from `!show llm models chat`, so
  // the line says nothing at all — which is the behaviour that makes it
  // worth having the day an operator narrows one.
  if(!ask_tier_open(scope.allow_plugin) || !ask_tier_open(scope.allow_bot))
  {
    if(st.n_allowed == 0)
      ask_card(ctx, "allowed", CLR_RED "(nothing — every tier excludes"
          " every model)" CLR_RESET);
    else
      ask_card_text(ctx, "allowed", CLR_WHITE, st.allowed);
  }

  ask_card_queue(ctx, running, max_running, depth);
  ask_card_text(ctx, "others", CLR_CYAN,
      "show llm models chat  ·  show ask queue");
}

// -----------------------------------------------------------------------
// !show ask queue — what is running and what is waiting
//
// A second view rather than a tail on the card, because the two answer
// different questions — *what would happen if I asked* and *what is
// happening now* — and only the second changes between two reads a second
// apart.
// -----------------------------------------------------------------------

// Copy the first ASK_PREVIEW_CHARS bytes of the query into out, flattening
// control characters to spaces (a query is single-line here) and appending
// an ellipsis when it was longer than the window. ASCII-oriented: a
// truncation may land mid-UTF-8, which at worst garbles one preview glyph
// — acceptable for a status line.
static void
ask_query_preview(const char *query, char *out, size_t out_sz)
{
  size_t i;

  for(i = 0; i < ASK_PREVIEW_CHARS && query[i] != '\0'; i++)
  {
    unsigned char c = (unsigned char)query[i];

    out[i] = (c < 0x20) ? ' ' : (char)c;
  }

  if(query[i] != '\0' && i + 4 <= out_sz)
  {
    memcpy(out + i, "\xe2\x80\xa6", 3);   // U+2026 HORIZONTAL ELLIPSIS
    i += 3;
  }

  out[i] = '\0';
}

// Caller holds ask_lock.
static void
ask_snap(const ask_req_t *r, ask_snap_t *out)
{
  out->id    = r->id;
  out->begin = r->begin;
  strlcpy(out->owner,  r->owner,                   sizeof out->owner);
  strlcpy(out->model,  r->models.name[r->cur],     sizeof out->model);
  strlcpy(out->effort, llm_effort_wire(r->effort), sizeof out->effort);
  ask_query_preview(r->query, out->text, sizeof(out->text));
}

// One fixed-width cell plus the grid's separator. The cell arrives already
// coloured: markers count no columns, so padding sees through them.
static void
ask_q_cell(char *line, size_t cap, const char *text, int width, bool right)
{
  char cell[ASK_CELL_SZ];

  strlcpy(cell, text, sizeof cell);

  if(right)
    display_align_right(cell, sizeof cell, width);
  else
    display_align_left(cell, sizeof cell, width);

  display_cat(line, cap, cell);
  display_cat(line, cap, "  ");
}

static void
ask_q_head(const cmd_ctx_t *ctx, int w_model)
{
  char line[ASK_CMD_REPLY_SZ];

  // Indent first, emphasis second: cmd_reply_table_head reads the margin
  // off the head with strspn, and a leading colour marker would hide it.
  snprintf(line, sizeof(line), "%*s" CLR_BOLD, ASK_Q_LEAD, "");

  ask_q_cell(line, sizeof(line), "id",     ASK_Q_ID,     false);
  ask_q_cell(line, sizeof(line), "who",    ASK_Q_WHO,    false);
  ask_q_cell(line, sizeof(line), "model",  w_model,  false);
  ask_q_cell(line, sizeof(line), "effort", ASK_Q_EFFORT, false);
  ask_q_cell(line, sizeof(line), "age",    ASK_Q_AGE,    true);
  display_cat(line, sizeof(line), "query" CLR_RESET);
  cmd_reply_table_head(ctx, line);
}

// One row. `running` decides the lead glyph and whether there is an age to
// print at all — a queued request has never been submitted, so its `begin`
// is 0 and the elapsed time it would imply is fifty-six years.
static void
ask_q_row(const cmd_ctx_t *ctx, const ask_snap_t *s, bool running, time_t now,
    int w_model)
{
  char line[ASK_CMD_REPLY_SZ];
  char cell[ASK_CELL_SZ];
  int  left;

  snprintf(line, sizeof(line), "%s ",
      running ? CLR_GREEN "▸" CLR_RESET : " ");

  snprintf(cell, sizeof(cell), CLR_GRAY "#%u" CLR_RESET, s->id);
  ask_q_cell(line, sizeof(line), cell, ASK_Q_ID, false);

  snprintf(cell, sizeof(cell), CLR_CYAN "%s" CLR_RESET, s->owner);
  ask_q_cell(line, sizeof(line), cell, ASK_Q_WHO, false);

  snprintf(cell, sizeof(cell), CLR_WHITE "%s" CLR_RESET, s->model);
  ask_q_cell(line, sizeof(line), cell, w_model, false);

  // An unset effort is not a missing reading: it means the request omits
  // the field and the model's own reasoning_effort decides.
  if(s->effort[0] != '\0')
    snprintf(cell, sizeof(cell), "%s", s->effort);
  else
    strlcpy(cell, CLR_GRAY "—" CLR_RESET, sizeof cell);

  ask_q_cell(line, sizeof(line), cell, ASK_Q_EFFORT, false);

  if(running && s->begin > 0 && now >= s->begin)
    snprintf(cell, sizeof(cell), "%lds", (long)(now - s->begin));
  else
    strlcpy(cell, CLR_GRAY "—" CLR_RESET, sizeof cell);

  ask_q_cell(line, sizeof(line), cell, ASK_Q_AGE, true);

  // Measured rather than assumed: display_align_left lets a cell wider than
  // its column win, by design, so a long nick shifts everything right of it
  // and the query is what pays.
  // ⚠ One column off the budget for the ellipsis: display_fit reserves its
  // mark out of the BYTE budget, not the column budget, and a last cell has
  // no padding to absorb the extra.
  left = DISPLAY_COLS - (int)display_vis_len(line) - 1;

  display_fit(s->text, left > 1 ? left : 1, cell, sizeof(cell), "…");
  display_cat(line, sizeof(line), cell);
  cmd_reply(ctx, line);
}

static void
show_ask_queue_handler(const cmd_ctx_t *ctx)
{
  ask_snap_t active[ASK_SHOW_MAX];
  ask_snap_t queued[ASK_SHOW_MAX];
  uint32_t   n_active = 0;
  uint32_t   n_queued = 0;
  uint32_t   depth;
  uint32_t   running;
  uint32_t   max_running;
  time_t     now;
  char       line[ASK_CMD_REPLY_SZ];
  int        w_model = ASK_Q_MODEL;

  max_running = ask_kv_count("plugin.ask.max_running", 1);
  now          = time(NULL);

  // Snapshot under the lock, emit after releasing it — cmd_reply re-enters
  // the delivery path, so the mutex is never held across a send.
  pthread_mutex_lock(&ask_lock);

  running = ask_active_n;
  depth   = ask_depth;

  for(const ask_req_t *r = ask_active; r != NULL && n_active < ASK_SHOW_MAX;
      r = r->next)
    ask_snap(r, &active[n_active++]);

  for(const ask_req_t *r = ask_queue_head; r != NULL && n_queued < ASK_SHOW_MAX;
      r = r->next)
    ask_snap(r, &queued[n_queued++]);

  pthread_mutex_unlock(&ask_lock);

  snprintf(line, sizeof(line), CLR_BOLD "ask" CLR_RESET "  ·  queue   "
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

  ask_q_head(ctx, w_model);

  for(uint32_t i = 0; i < n_active; i++)
    ask_q_row(ctx, &active[i], true, now, w_model);

  for(uint32_t i = 0; i < n_queued; i++)
    ask_q_row(ctx, &queued[i], false, now, w_model);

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

static const char ask_cmd_help[] =
    "Ask a chat model a single question and print the answer.\n"
    "\n"
    "  ask <query>          one-shot query to the bot's models, in order\n"
    "  a <query>            short alias\n"
    "  ask -m <model> ...   ask exactly that model, from the allowlist\n"
    "  ask -e <effort> ...  how hard that model thinks before answering\n"
    "  ask -n <count> ...   the same question to that many models at once\n"
    "  show ask             the request ask would make on this bot\n"
    "  show ask queue       what is running and what is waiting\n"
    "\n"
    "A flag may appear anywhere in the line; everything left over is the\n"
    "query, so a question may safely begin with a dash. -n counts as a\n"
    "flag only when a number follows it.\n"
    "\n"
    "Without -m the question goes to the first model on the bot's list\n"
    "(show ask prints it). If that model is down or busy, the next one\n"
    "answers and the reply says so. With -m it is that model or nothing.\n"
    "\n"
    "With -n the question goes to the first <count> models on the list at\n"
    "once, and each answer opens with the model that gave it. A model that\n"
    "is down hands its place to the next one no other answer is using.\n"
    "<count> is 2 or more, at most the length of the list and the\n"
    "plugin.ask.max_parallel cap (show ask prints the range; 0 or 1 there\n"
    "means -n is off). It cannot be combined with -m. The whole request\n"
    "counts once against your queue entries.\n"
    "\n"
    "Effort is one of none, minimal, low, medium, high, xhigh, max — but each\n"
    "model declares which of those it accepts, and the set is NOT a range:\n"
    "a model offering low and high does not thereby offer medium. Read the\n"
    "set before you are refused by it:\n"
    "\n"
    "  show ask               the set for the model THIS bot would use\n"
    "  show llm model <name>  any model's set, on its \"effort\" line\n"
    "\n"
    "A model whose set reads \"anything (undeclared)\" has declared\n"
    "nothing, which admits every effort — it does not refuse them all.\n"
    "\n"
    "Answers are STATELESS — no memory is kept and no conversation\n"
    "history is carried between calls (this is not the chat bot).\n"
    "\n"
    "Queries run a few at a time and the rest queue, each tagged with an\n"
    "id. You may hold two queue entries at once; everyone who has not\n"
    "identified shares two between them.\n"
    "\n"
    "Examples:\n"
    "  ask why is the sky blue\n"
    "  a -m claude-opus summarize the CAP theorem\n"
    "  ask -e high derive the CAP theorem from first principles\n"
    "  ask -n 3 is a hot dog a sandwich\n"
    "  show ask";

static const cmd_decl_t ask_decl = {
  .module      = ASK_CMD_CTX,
  .name        = "ask",
  .usage       = "ask [-m <model> | -n <count>] [-e <effort>] <query>",
  .description = "One-shot LLM query (stateless, no memory)",
  .help_long   = ask_cmd_help,
  .group       = NAMESPACE_GROUP_EVERYONE,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = ask_cmd_handler,
  .abbrev      = "a",
};

static const cmd_decl_t show_ask_decl = {
  .module      = ASK_CMD_CTX,
  .name        = "ask",
  .usage       = "show ask",
  .description = "Report the model, effort and limits ask would use here",
  .group       = NAMESPACE_GROUP_EVERYONE,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = show_ask_handler,
  .parent_path = "show",
};

static const cmd_decl_t show_ask_queue_decl = {
  .module      = ASK_CMD_CTX,
  .name        = "queue",
  .usage       = "show ask queue",
  .description = "List the ask queries running and waiting",
  .group       = NAMESPACE_GROUP_EVERYONE,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = show_ask_queue_handler,
  .parent_path = "show/ask",
  .abbrev      = "q",
};

static bool
ask_cmd_init(void)
{
  if(cmd_register(&ask_decl) != SUCCESS)
    return(FAIL);

  if(cmd_register(&show_ask_decl) != SUCCESS)
  {
    cmd_unregister_path("ask");
    return(FAIL);
  }

  // A child rather than an argument: the queue is a different question
  // from the setup, and only this one changes between two reads a second
  // apart. cmd_unregister_path("show/ask") takes the subtree with it.
  if(cmd_register(&show_ask_queue_decl) != SUCCESS)
  {
    cmd_unregister_path("ask");
    cmd_unregister_path("show/ask");
    return(FAIL);
  }

  // The plugin tier came from the descriptor's schema, registered by the
  // loader before init. Every bot grows its own ask.* override tier; core
  // back-fills existing bots immediately, so a hot-reload re-attaches the
  // keys. No method callback: there is no per-method tier (board #125).
  kv_set_check("plugin.ask.models", ask_models_check, NULL);

  bot_kv_contributor_register(ask_kv_bot_cb, NULL, (void *)&ask_kv_cookie);

  clam(CLAM_INFO, ASK_CMD_CTX, "ask command plugin initialized");
  return(SUCCESS);
}

static void
ask_cmd_deinit(void)
{
  ask_req_t *r;

  bot_kv_contributor_unregister((void *)&ask_kv_cookie);

  cmd_unregister_path("ask");
  cmd_unregister_path("show/ask");

  // Drop the queued (not-yet-submitted) closures we still own. An in-flight
  // request is owned by the engine: its callback frees it, and the engine's
  // unmap listener NULLs that callback when this mapping goes away — so the
  // in-flight set is deliberately left alone here. Freeing it would race the
  // window between this deinit and the unload, where a completion can still
  // land in live code holding a freed request.
  pthread_mutex_lock(&ask_lock);

  r = ask_queue_head;

  while(r != NULL)
  {
    ask_req_t   *next = r->next;
    ask_group_t *g    = r->group;

    // A fan-out may have legs in flight as well as queued: the group goes
    // with its last leg, whichever list that leg was on.
    mem_free(r);

    if(--g->refs == 0)
      mem_free(g);

    r = next;
  }

  ask_queue_head = NULL;
  ask_queue_tail = NULL;
  ask_depth      = 0;
  pthread_mutex_unlock(&ask_lock);

  clam(CLAM_INFO, ASK_CMD_CTX, "ask command plugin deinitialized");
}

const plugin_desc_t bm_plugin_desc = {
  .api_version     = PLUGIN_API_VERSION,
  .name            = "ask_cmd",
  .version         = "2.0",
  .type            = PLUGIN_MISC,
  .kind            = "ask",
  .provides        = { { .name = "cmd_ask" } },
  .provides_count  = 1,
  .requires        = {
    { .name = "bot_chat" },
    { .name = "inference" },
  },
  .requires_count  = 2,
  .kv_schema       = ask_kv_schema,
  .kv_schema_count = sizeof(ask_kv_schema) / sizeof(ask_kv_schema[0]),
  .init            = ask_cmd_init,
  .start           = NULL,
  .stop            = NULL,
  .deinit          = ask_cmd_deinit,
  .ext             = NULL,
};
