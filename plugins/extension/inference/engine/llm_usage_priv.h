#ifndef BM_LLM_USAGE_PRIV_H
#define BM_LLM_USAGE_PRIV_H

// What requests used and cost, kept for good: read off each reply
// (llm_usage_rule.c), added up per day in the llm_usage table (llm_usage.c)
// and drawn by /show llm usage (llm_usage_show.c). The counters on
// /show llm are the plugin's own and start again at every reload.

#include "cmd.h"
#include "json.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// One nano-dollar is the unit money is stored in: $0.02 per million
// tokens is 20 of them a token.
#define LLM_USD_NANO  1000000000ULL

typedef struct
{
  uint32_t in;            // the whole prompt, its cached part included
  uint32_t cached;        // how much of `in` the provider had cached
  uint32_t out;           // thinking included
  bool     billed;        // the provider said what it charged:
  uint64_t billed_nano;   // and this is it
} llm_usage_t;

// USD per million tokens, from llm.model.<name>.price.
typedef struct
{
  double in;
  double out;
  double cached;
} llm_price_t;

// Read one `usage` object in any of the dialects the engine speaks. A
// field it does not carry leaves `u` as it was, because Anthropic's stream
// reports the prompt and the answer in separate events. NULL is a no-op.
void llm_usage_read(struct json_object *usage, llm_usage_t *u);

// The same, from a whole reply body or one streamed frame.
void llm_usage_read_body(const char *body, size_t len, llm_usage_t *u);

// "in,out[,cached]". Without the third, cached input costs the same as
// the rest. FAIL on anything else; an empty string is not a price.
bool llm_price_parse(const char *s, llm_price_t *out);

uint64_t llm_usage_cost(const llm_usage_t *u, const llm_price_t *p);

struct llm_request;

// Table, then the periodic write. From start(): the price KVs and the
// database must both be up.
void llm_usage_start(void);

// Count one finished request. Takes no database connection, so it is safe
// on the thread that carries every web request.
void llm_usage_record(const struct llm_request *req, bool ok, uint64_t ms);

// Write what has been counted since the last write. Waits on the
// database: a task worker or a command's thread only. What cannot be
// written is kept for the next one.
void llm_usage_flush(void);

// Stop the periodic write and make the last one. Call it once no request
// is left to finish.
void llm_usage_stop(void);

void cmd_show_llm_usage(const cmd_ctx_t *ctx);

#define LLM_USAGE_PURPOSE_SZ  24

#ifdef LLM_USAGE_INTERNAL

#include "task.h"

#define LLM_USAGE_FLUSH_MS    60000
#define LLM_USAGE_DAY_SZ      11      // "YYYY-MM-DD"

// No reply is this large. A count past it is a broken reply, and dropping
// it keeps one from owning every total after it.
#define LLM_USAGE_TOKENS_MAX  1000000000LL
#define LLM_USAGE_TICKS_MAX   100000000000000LL   // $10,000
#define LLM_USAGE_TICKS_NANO  10                  // xAI's tick is 1e-10 USD
#define LLM_PRICE_MAX         100000.0

typedef struct
{
  uint64_t requests;
  uint64_t errors;
  uint64_t tokens_in;
  uint64_t tokens_cached;
  uint64_t tokens_out;
  uint64_t ok_ms;         // over the requests that succeeded
  uint64_t cost_nano;     // billed where the provider said, else estimated
  uint64_t billed_nano;   // the part of cost_nano that was billed
  uint64_t unpriced;      // succeeded, with neither a bill nor a price
} llm_usage_sum_t;

// One llm_usage row waiting to be written. The list is kept in key order:
// two writers then take the table's row locks in the same order, so
// neither can wait on the other.
typedef struct llm_usage_row
{
  char             day[LLM_USAGE_DAY_SZ];
  char             service[64];
  char             model[64];
  char             kind[16];
  char             purpose[LLM_USAGE_PURPOSE_SZ];
  llm_usage_sum_t  sum;
  struct llm_usage_row *next;
} llm_usage_row_t;

#endif // LLM_USAGE_INTERNAL

#endif // BM_LLM_USAGE_PRIV_H
