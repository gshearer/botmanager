// botmanager — MIT
// Reading a provider's usage report and pricing it. No state and no I/O.

#define LLM_USAGE_INTERNAL
#include "llm_usage_priv.h"

#include "common.h"
#include "util.h"

#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

// The first of `names` the object carries as a sane count. The list ends
// at NULL.
static bool
llm_usage_count(struct json_object *obj, const char *const *names,
    int64_t max, int64_t *out)
{
  for(; *names != NULL; names++)
    if(json_get_int64(obj, *names, out) && *out >= 0 && *out <= max)
      return(true);

  return(false);
}

void
llm_usage_read(struct json_object *usage, llm_usage_t *u)
{
  static const char *const n_in[]     = { "prompt_tokens", "input_tokens",
      "total_input_tokens", NULL };
  static const char *const n_out[]    = { "completion_tokens",
      "output_tokens", "total_output_tokens", NULL };
  static const char *const n_total[]  = { "total_tokens", NULL };
  static const char *const n_read[]   = { "cache_read_input_tokens", NULL };
  static const char *const n_write[]  = { "cache_creation_input_tokens",
      NULL };
  static const char *const n_cached[] = { "cached_tokens", NULL };
  static const char *const n_gcache[] = { "total_cached_tokens", NULL };
  static const char *const n_ticks[]  = { "cost_in_usd_ticks", NULL };

  struct json_object *details;
  int64_t             in;
  int64_t             out;
  int64_t             v;
  bool                has_in;
  bool                has_out;

  if(usage == NULL)
    return;

  has_in  = llm_usage_count(usage, n_in,  LLM_USAGE_TOKENS_MAX, &in);
  has_out = llm_usage_count(usage, n_out, LLM_USAGE_TOKENS_MAX, &out);

  // Gemini and xAI leave thinking out of the completion count and in the
  // total, and it is billed as output. Everywhere else the two agree.
  if(has_in && has_out
      && llm_usage_count(usage, n_total, LLM_USAGE_TOKENS_MAX, &v)
      && v > in + out)
    out = v - in;

  if(has_out)
    u->out = (uint32_t)out;

  if(has_in)
  {
    details = json_get_obj(usage, "prompt_tokens_details");

    if(details == NULL)
      details = json_get_obj(usage, "input_tokens_details");

    if((details != NULL
          && llm_usage_count(details, n_cached, LLM_USAGE_TOKENS_MAX, &v))
        || llm_usage_count(usage, n_gcache, LLM_USAGE_TOKENS_MAX, &v))
      u->cached = (uint32_t)v;

    // Anthropic's input_tokens counts only what no cache touched.
    if(llm_usage_count(usage, n_read, LLM_USAGE_TOKENS_MAX, &v))
    {
      u->cached = (uint32_t)v;
      in       += v;
    }

    if(llm_usage_count(usage, n_write, LLM_USAGE_TOKENS_MAX, &v))
      in += v;

    u->in = (uint32_t)in;
  }

  if(llm_usage_count(usage, n_ticks, LLM_USAGE_TICKS_MAX, &v))
  {
    u->billed      = true;
    u->billed_nano = (uint64_t)v / LLM_USAGE_TICKS_NANO;
  }
}

// The end of the object opening at `p`, one past its brace, or NULL when
// it never closes.
static const char *
llm_usage_object_end(const char *p, const char *end)
{
  bool     quoted = false;
  uint32_t depth  = 0;

  for(; p < end; p++)
  {
    if(quoted)
    {
      if(*p == '\\' && p + 1 < end)
        p++;

      else if(*p == '"')
        quoted = false;

      continue;
    }

    if(*p == '"')
      quoted = true;

    else if(*p == '{')
      depth++;

    else if(*p == '}' && --depth == 0)
      return(p + 1);
  }

  return(NULL);
}

// Cut out the one object rather than parse the reply: an image's body is
// megabytes of base64 around it. The key cannot match inside an answer's
// text, where its quotes arrive escaped.
void
llm_usage_read_body(const char *body, size_t len, llm_usage_t *u)
{
  static const char key[] = "\"usage\"";

  const char         *end = body + len;
  const char         *p   = util_memstr(body, len, key);
  const char         *stop;
  struct json_object *usage;

  if(p == NULL)
    return;

  p = util_skip_to_value(p + sizeof key - 1, end);

  // Null on every frame of a stream but the last.
  if(p == NULL || p >= end || *p != '{')
    return;

  stop = llm_usage_object_end(p, end);

  if(stop == NULL)
    return;

  usage = json_parse_buf(p, (size_t)(stop - p), "llm:usage");
  llm_usage_read(usage, u);
  json_object_put(usage);
}

bool
llm_price_parse(const char *s, llm_price_t *out)
{
  double v[3];
  size_t n = 0;

  if(s == NULL)
    return(FAIL);

  for(;;)
  {
    char *stop;

    errno = 0;
    v[n]  = strtod(s, &stop);

    if(stop == s || errno != 0 || !isfinite(v[n]) || v[n] < 0.0
        || v[n] > LLM_PRICE_MAX)
      return(FAIL);

    n++;
    s = stop + strspn(stop, " \t");

    if(*s == '\0')
      break;

    if(*s != ',' || n == 3)
      return(FAIL);

    s++;
  }

  if(n < 2)
    return(FAIL);

  out->in     = v[0];
  out->out    = v[1];
  out->cached = n == 3 ? v[2] : v[0];
  return(SUCCESS);
}

// Dollars per million tokens is micro-dollars per token.
uint64_t
llm_usage_cost(const llm_usage_t *u, const llm_price_t *p)
{
  uint32_t cached = u->cached < u->in ? u->cached : u->in;
  double   micro  = (double)(u->in - cached) * p->in
      + (double)cached * p->cached + (double)u->out * p->out;

  return((uint64_t)(micro * 1000.0 + 0.5));
}
