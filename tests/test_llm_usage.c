// botmanager — MIT
// Cases for reading a provider's usage report and pricing it.
//
// Both fail silently: a misread field is a wrong bill, not an error. Every
// body below is the shape that provider sends.

#include "test.h"

#include "llm_usage_priv.h"

#include "common.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#define SUITE "llm_usage"

typedef struct
{
  const char *name;
  const char *body;
  const char *want;        // "in/cached/out/billed nano, or -"
} read_case_t;

static const read_case_t read_cases[] = {
  { "openai: the cached part stays inside the input",
    "{\"choices\":[],\"usage\":{\"prompt_tokens\":100,\"completion_tokens\":"
    "20,\"total_tokens\":120,\"prompt_tokens_details\":{\"cached_tokens\":"
    "60}}}", "100/60/20/-" },
  { "gemini: thinking is only in the total",
    "{\"usage\":{\"prompt_tokens\":10,\"completion_tokens\":0,"
    "\"total_tokens\":26}}", "10/0/16/-" },
  { "xai: the bill, in ticks of 1e-10 dollars",
    "{\"usage\":{\"prompt_tokens\":5,\"completion_tokens\":2,"
    "\"total_tokens\":9,\"cost_in_usd_ticks\":37756000}}",
    "5/0/4/3775600" },
  { "anthropic: cache reads and writes are beside the input, not in it",
    "{\"usage\":{\"input_tokens\":7,\"cache_creation_input_tokens\":30,"
    "\"cache_read_input_tokens\":50,\"output_tokens\":9}}", "87/50/9/-" },
  { "google interactions: an image's output tokens",
    "{\"usage\":{\"total_input_tokens\":12,\"total_output_tokens\":1120,"
    "\"total_cached_tokens\":4,\"total_tokens\":1132}}", "12/4/1120/-" },
  { "openai images: the count follows the picture",
    "{\"data\":[{\"b64_json\":\"aGk=\"}],\"usage\":{\"input_tokens\":50,"
    "\"output_tokens\":1056,\"total_tokens\":1106,\"input_tokens_details\":"
    "{\"text_tokens\":50}}}", "50/0/1056/-" },
  { "an embedding has no output",
    "{\"data\":[],\"usage\":{\"prompt_tokens\":21,\"total_tokens\":21}}",
    "21/0/0/-" },
  { "null on every frame of a stream but the last",
    "{\"choices\":[{\"delta\":{\"content\":\"x\"}}],\"usage\":null}",
    "0/0/0/-" },
  { "an answer quoting a usage object is not one",
    "{\"content\":\"\\\"usage\\\":{\\\"prompt_tokens\\\":999}\"}",
    "0/0/0/-" },
  { "a brace inside a string does not end the object",
    "{\"usage\":{\"note\":\"}\\\"}\",\"prompt_tokens\":3}}", "3/0/0/-" },
  { "a body cut off mid-object counts nothing",
    "{\"usage\":{\"prompt_tokens\":3", "0/0/0/-" },
  { "negative and absurd counts are dropped",
    "{\"usage\":{\"prompt_tokens\":-5,\"completion_tokens\":"
    "9000000000000}}", "0/0/0/-" },
};

static void
usage_text(const llm_usage_t *u, char *out, size_t cap)
{
  char billed[24] = "-";

  if(u->billed)
    snprintf(billed, sizeof billed, "%" PRIu64, u->billed_nano);

  snprintf(out, cap, "%u/%u/%u/%s", u->in, u->cached, u->out, billed);
}

static void
read_rows(void)
{
  char got[96];

  for(size_t i = 0; i < sizeof read_cases / sizeof read_cases[0]; i++)
  {
    llm_usage_t u = { 0 };

    llm_usage_read_body(read_cases[i].body, strlen(read_cases[i].body), &u);
    usage_text(&u, got, sizeof got);
    test_check_str("read", read_cases[i].name, read_cases[i].want, got);
  }

  // Anthropic's stream: the prompt first, the answer at the end.
  {
    static const char start[] = "{\"usage\":{\"input_tokens\":40,"
        "\"cache_read_input_tokens\":2,\"output_tokens\":1}}";
    static const char delta[] = "{\"usage\":{\"output_tokens\":33}}";
    llm_usage_t       u       = { 0 };

    llm_usage_read_body(start, sizeof start - 1, &u);
    llm_usage_read_body(delta, sizeof delta - 1, &u);
    usage_text(&u, got, sizeof got);
    test_check_str("read", "a later report keeps the earlier input",
        "42/2/33/-", got);
  }
}

typedef struct
{
  const char *price;
  const char *want;        // nano-dollars for 1000 in (400 cached), 100 out
} price_case_t;

static const price_case_t price_cases[] = {
  { "4,20,0.20",      "4480000" },
  { "4, 20 , 0.2",    "4480000" },
  { "4,20",           "6000000" },
  { "0,0",            "0"       },
  { "0.02,0",         "20000"   },
  { "",               "refused" },
  { "4",              "refused" },
  { "4,20,1,2",       "refused" },
  { "4,-20",          "refused" },
  { "4,nan",          "refused" },
  { "$4,$20",         "refused" },
  { "4,20,",          "refused" },
};

static void
price_rows(void)
{
  static const llm_usage_t u = { .in = 1000, .cached = 400, .out = 100 };

  for(size_t i = 0; i < sizeof price_cases / sizeof price_cases[0]; i++)
  {
    llm_price_t p;
    char        got[32] = "refused";

    if(llm_price_parse(price_cases[i].price, &p) == SUCCESS)
      snprintf(got, sizeof got, "%" PRIu64, llm_usage_cost(&u, &p));

    test_check_str("price", price_cases[i].price, price_cases[i].want, got);
  }
}

int
main(void)
{
  read_rows();
  price_rows();

  return(test_report(SUITE));
}
