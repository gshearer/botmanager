#ifndef BM_USERQUOTE_H
#define BM_USERQUOTE_H

// botmanager — MIT
// userquote: a cosmetic "quote another user" feature. Users capture a
// memorable line into a per-namespace quote book and recall it later. The
// command surface is registered globally and works from any bot on any
// method. A bare `!quote add` immortalises whoever just spoke by reading
// the dispatching bot's last-witnessed public line (bot_last_public_line
// in core) — this plugin does not observe the message stream itself.
//
// This is the successor to the old standalone "quotebot" (hedgehogg).

// ---- Public-facing: nothing. The plugin talks to the core exclusively
// through cmd_register / cmd_reply / db_* / kv_*. All declarations below
// are internal, gated on USERQUOTE_INTERNAL.

#ifdef USERQUOTE_INTERNAL

#include "clam.h"
#include "cmd.h"
#include "common.h"
#include "method.h"
#include "plugin.h"

#include <stdint.h>

// CLAM context (registered in CLAM.md).
#define UQ_CTX              "userquote"

// KV keys (registered under the plugin schema).
#define UQ_KV_TABLE         "plugin.userquote.table"
#define UQ_KV_MAX_QUOTE     "plugin.userquote.max_quote_len"
#define UQ_KV_MAX_SAYER     "plugin.userquote.max_sayer_len"

// Storage bounds. The table name is a SQL identifier, so it is validated
// as strict alnum/underscore before ever touching a query string.
#define UQ_TABLE_SZ         64
#define UQ_SAYER_SZ         64
#define UQ_QUOTER_SZ        64
#define UQ_QUOTE_SZ         1024

// A WHERE fragment naming one sayer: its fixed text, plus a name that
// escaping can at worst double.
#define UQ_SCOPE_SZ         (64 + 2 * UQ_SAYER_SZ)

// One recalled/looked-up quote row.
typedef struct
{
  int64_t id;
  char    sayer   [UQ_SAYER_SZ];
  char    quoter  [UQ_QUOTER_SZ];
  char    quote   [UQ_QUOTE_SZ];
  char    created [40];                // rendered timestamp
  char    lastview[40];                // rendered timestamp
} uq_quote_t;

// How many names a leaderboard carries, and so how many the sayer index
// sets in bold: the two views agree about who leads the book.
#define UQ_LEADERS          5

// One leaderboard entry: a name and how many quotes stand against it.
typedef struct
{
  char    name[UQ_SAYER_SZ];
  int64_t count;
} uq_tally_t;

// Aggregate telemetry for one namespace's book, or for one sayer's share
// of it. Every count is a plain row count; `span_days` is the whole
// distance between the oldest and newest capture, so it is 0 for a book
// of one.
typedef struct
{
  int64_t    total;
  int64_t    sayers;             // distinct, case-folded
  int64_t    quoters;            // distinct, case-folded
  int64_t    channels;           // distinct non-empty
  char       oldest[24];         // YYYY-MM-DD, empty when there are none
  char       newest[24];         // YYYY-MM-DD, empty when there are none
  int64_t    span_days;
  int64_t    avg_len;            // bytes
  int64_t    max_len;            // bytes
  int64_t    recent;             // captured in the last 30 days
  int64_t    unseen;             // never recalled since capture
  char       busiest[8];         // busiest calendar year, or empty
  int64_t    busiest_n;
  uq_tally_t top[UQ_LEADERS];    // the book: who is quoted most;
  uint32_t   n_top;              // one sayer: who quoted them most
} uq_stats_t;

// One sayer as the index lists them. `rank` is competition rank: equal
// counts share one, and the rank after a tie skips past it.
typedef struct
{
  char    name[UQ_SAYER_SZ];     // the book's own spelling
  int64_t count;
  int64_t rank;                  // 1 is the most quoted
} uq_sayer_t;

// Where one sayer stands in the book they are part of.
typedef struct
{
  uq_sayer_t who;                // who.count is 0 when nobody matched
  int64_t    sayers;             // how many sayers the book has
  int64_t    book;               // how many quotes the book has
} uq_standing_t;

// ---- DB layer (uq_db.c) -------------------------------------------- //

// Resolve + validate the configured table name into `out`. FAIL if the
// KV value is not a safe SQL identifier.
bool uq_table_name(char *out, size_t cap);

// Ensure the quotes table + indexes exist. Idempotent; runs once.
bool uq_schema_ensure(void);

// Insert a quote. Returns the new row id (>0) or -1 on error.
int64_t uq_db_add(uint32_t ns_id, const char *method, const char *channel,
    const char *sayer, const char *quoter, const char *quote);

// Recall a quote scoped to `ns_id`. If `id > 0`, fetch that id; else if
// `sayer` is non-empty, the least-recently-viewed quote by that sayer;
// else the least-recently-viewed quote in the namespace. On success the
// row's lastview is bumped. Returns true on hit.
bool uq_db_get(uint32_t ns_id, int64_t id, const char *sayer,
    uq_quote_t *out);

// Delete a quote by id within `ns_id`. Returns rows affected (0 or 1),
// or -1 on error.
int uq_db_del(uint32_t ns_id, int64_t id);

// Re-file every quote saved under `from` (exact name, any case — the way
// recall matches it) under `to`, within `ns_id`. Returns rows changed, or
// -1 on error.
int64_t uq_db_merge(uint32_t ns_id, const char *from, const char *to);

// Aggregate `ns_id`'s book into `out` — all of it when `sayer` is NULL,
// otherwise only the quotes saved under that name, matched the way recall
// matches it. Three reads: the aggregate row, the leaderboard, the
// busiest year. FAIL only when the store could not be read; an empty
// book, or a name nobody was quoted under, is a zeroed struct and a
// SUCCESS.
bool uq_db_stats(uint32_t ns_id, const char *sayer, uq_stats_t *out);

// Every sayer in `ns_id`'s book, alphabetical. On SUCCESS `*out` is one
// allocation of `*n` entries that the caller frees — except that an empty
// book leaves it NULL, and mem_free() aborts on NULL.
bool uq_db_sayers(uint32_t ns_id, uq_sayer_t **out, uint32_t *n);

// One sayer's row of that index, and the size of the book around it.
// FAIL only when the store could not be read.
bool uq_db_standing(uint32_t ns_id, const char *sayer, uq_standing_t *out);

// ---- Command surface (uq_cmds.c) ----------------------------------- //

bool uq_commands_register(void);
void uq_commands_unregister(void);

// ---- Telemetry surface (uq_show.c) --------------------------------- //

bool uq_show_register(void);
void uq_show_unregister(void);

#endif // USERQUOTE_INTERNAL

#endif // BM_USERQUOTE_H
