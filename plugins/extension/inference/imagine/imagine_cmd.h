#ifndef BM_CMD_IMAGINE_H
#define BM_CMD_IMAGINE_H

// Command-surface plugin exposing a public, stateless text-to-image
// generation: `!imagine <prompt>` (alias `!ig`) runs a prompt against a
// resolved image model through the inference engine, decodes the base64
// the model returns, writes it into a KV-configured web-served directory,
// and replies with a public URL. Without `-m` the prompt goes to the first
// model on the bot's list that can draw it, and on to the next when one is
// down; `-m <model>` names exactly one, from a per-bot allowlist;
// `-n <count>` draws the prompt on that many models at once
// (plugin.imagine.max_parallel bounds it, and 0 or 1 turns it off).
//
// Nothing on this path blocks. The handler resolves policy, enqueues, and
// returns; the engine's curl worker delivers the bytes to a completion
// that replies and pumps the next request. A FIFO bounds how much work is
// outstanding, and a per-caller quota keeps one talkative user from owning
// it — the bot answers `!ping` instantly with ten renders in the air.

#ifdef IMAGINE_CMD_INTERNAL

#include "clam.h"
#include "cmd.h"
#include "common.h"
#include "plugin.h"
#include "alloc.h"
#include "method.h"
#include "userns.h"
#include "kv.h"
#include "util.h"
#include "display.h"

#include "inference.h"

#include <pthread.h>
#include <time.h>
#include <uuid/uuid.h>

#define IMG_CMD_CTX        "imagine"
#define IMG_CMD_REPLY_SZ   640
#define IMG_PREPEND_SZ     1024   // cap on style-prepend bytes
#define IMG_PROMPT_SZ      1200   // cap on the assembled prompt sent to the model
#define IMG_PATH_SZ        768    // output_dir / public_base
#define IMG_MODEL_SZ       64     // logical model name (llm registry handle)
#define IMG_MODEL_ID_SZ    128    // a registry model id, at its widest
#define IMG_SIZE_SZ        32     // "1024x1024" and friends
#define IMG_FILENAME_SZ    64     // "imagine-<uuid>.png"
#define IMG_FULLPATH_SZ    (IMG_PATH_SZ + IMG_FILENAME_SZ + 2)  // dir + '/' + file
#define IMG_MODELS_MAX     4      // entries in an imagine.models list
#define IMG_TRIED_SZ       256    // "noctq4 no reply · gemini-x 503"
#define IMG_URL_LINE_SZ    (IMG_FULLPATH_SZ + IMG_MODEL_SZ + IMG_TRIED_SZ + 40)
                                  // "[#N model Ms — tried] " + URL
#define IMG_PREVIEW_CHARS  30     // prompt chars shown per queue row
#define IMG_SHOW_MAX       24     // queue rows listed before "+N more"

// Every unauthenticated caller shares one queue identity, on every method.
// The quota is a fair-use rule and an anonymous caller is by definition
// not someone we can tell apart, so they share a bucket sized by
// plugin.imagine.max_per_anonymous. A registered user who happens to be
// named this simply shares that bucket — harmless, and cheaper than a
// reserved-name rule nobody would remember.
#define IMG_ANON_OWNER     "anonymous"

// An imagine.models list, parsed: registry names in the order they are tried.
typedef struct
{
  char     name[IMG_MODELS_MAX][IMG_MODEL_SZ];
  uint32_t n;
} img_models_t;

// One !imagine invocation, which is one or more legs (`-n`). Every leg is a
// queue entry of its own and points here; the group is what the per-caller
// quota counts, what the legs share an id through, and which models are
// spoken for — a leg whose model fails takes the next one NO leg holds, so
// a fan-out keeps its count without drawing on any model twice.
//
// `claimed` is a bit per index into the legs' shared `models` list. It and
// `refs` (legs not yet freed) are written under img_lock only; the last
// leg to go frees the group.
typedef struct
{
  uint32_t legs;       // as launched; 1 = an ordinary !imagine
  uint32_t claimed;
  uint32_t refs;
} img_group_t;

// Per-request closure, and a node in exactly one of the two lists below:
// the pending FIFO, or the in-flight set. The command context and message
// are copied in so the reply survives past the originating dispatch frame,
// and every resolved policy value is snapshotted at enqueue so the curl
// worker thread reads no live KV.
//
// `models` is every candidate, and `cur` the one on the wire, an index
// `group` has claimed for this leg. `limit` is each candidate's
// llm.model.<name>.max_running, snapshotted at enqueue because the pump
// reads it under img_lock, which is never held across a KV read. `cur` is
// written under img_lock, because `!show imagine queue` reads it from
// another thread; `tried` is what each model before `cur` answered, read
// and written only by the request's owner.
typedef struct img_req
{
  struct img_req *next;                    // FIFO / in-flight link
  img_group_t    *group;                   // shared by every leg; never NULL
  cmd_ctx_t       ctx;
  method_msg_t    msg;
  char            owner      [USERNS_USER_SZ];  // caller, or IMG_ANON_OWNER
  img_models_t    models;
  uint32_t        limit[IMG_MODELS_MAX];   // per models entry; 0 = none
  uint32_t        cur;
  char            tried      [IMG_TRIED_SZ];
  char            size       [IMG_SIZE_SZ];     // "" = provider default
  char            prompt     [IMG_PROMPT_SZ];
  char            output_dir [IMG_PATH_SZ];
  char            public_base[IMG_PATH_SZ];
  uint32_t        id;                      // monotonic within a busy period
  time_t          begin;                   // first submit, for elapsed reporting
} img_req_t;

// What submitting a leg on its current model came to. SENT is 0 so a
// two-state test reads "sent or not"; PARKED and NONE both leave the leg
// with the caller, and the caller owes each something different: a parked
// leg is back in the FIFO and only wants a pump, a NONE leg has run out of
// models and must be reported and retired.
typedef enum
{
  IMG_SUB_SENT = 0,   // in flight; the engine owns the leg
  IMG_SUB_PARKED,     // its model is at its limit: back at the FIFO head
  IMG_SUB_NONE        // every candidate refused on the spot
} img_submit_t;

// One cascading knob, resolved: the winning value together with the full
// KV key that produced it, so `show imagine` can say which tier won.
typedef struct
{
  const char *value;           // NULL when no tier is set
  char        key[KV_KEY_SZ];  // "" when value is NULL
} imagine_tiered_t;

// Resolved per-request scope: the model list, the two allowlist tiers
// (each a membership filter), and the effective size.
typedef struct
{
  imagine_tiered_t  models;        // the winning list as written, and its key
  img_models_t      list;          // the same list, parsed
  const char       *allow_plugin;  // absolute list
  const char       *allow_bot;     // narrows plugin (NULL/empty/"*" = no-op)
  imagine_tiered_t  size;          // bot's, else plugin's; .value NULL if neither
} imagine_scope_t;

// One queue entry captured under the lock for display, so `!show imagine`
// never holds the lock across a reply.
//
// `begin` is stamped at SUBMIT, not at enqueue, so a request still waiting
// carries 0 — which is the difference between an age and a dash on screen,
// and the reason the renderer never subtracts from it blindly.
typedef struct
{
  uint32_t id;
  char     owner[USERNS_USER_SZ];
  char     model[IMG_MODEL_SZ];
  time_t   begin;                          // 0 while queued
  char     text[IMG_PREVIEW_CHARS + 4];    // preview + "…" + NUL
} img_snap_t;

// What the card needs out of the registry, per list entry: the model's id,
// the service that serves it, and whether !imagine will send to it.
//
// ⛔ This is NOT a row collector any more. `show imagine` listed every
// image model until 2026-08-23 and the operator ruled the list redundant:
// `show llm models image` already draws that table, with per-model
// counters, and both cards now point at it instead. What is left here is
// one by-name lookup, which the registry has no shim for.
//
// An entry is captured before any kind or enabled filter, so one naming a
// disabled model — or a chat model — reports as such rather than as
// missing.
typedef struct
{
  bool found;                       // registered at all
  bool usable;                      // enabled, and an image model
  char service [IMG_MODEL_SZ];
  char model_id[IMG_MODEL_ID_SZ];
} img_model_entry_t;

typedef struct
{
  const imagine_scope_t *scope;
  img_model_entry_t      entry[IMG_MODELS_MAX];   // one per list name
} img_model_lookup_t;

// Column widths for the queue table. `who` fits an IRC nick, `age` a
// three-digit second count, and `prompt` is elastic — it takes whatever is
// left of DISPLAY_COLS.
#define IMG_Q_LEAD    2
#define IMG_Q_ID      4     // "#128"
#define IMG_Q_WHO    12
#define IMG_Q_MODEL   7     // the floor; the queue view measures its rows
#define IMG_Q_AGE     5     // "132s"

// A fitted cell: display_fit bounds it by columns, this bounds it by
// bytes, and 90 columns of UTF-8 fits inside either way.
#define IMG_CELL_SZ      256

// A card line carries its value plus the indent, the label and ": ".
#define IMG_CARD_LINE_SZ (IMG_CMD_REPLY_SZ + 64)

// Card geometry, shared by every `  label   : value` line above it.
#define IMG_CARD_INDENT      2
#define IMG_CARD_LABEL       8
#define IMG_CARD_VALUE_COLS  (DISPLAY_COLS - IMG_CARD_INDENT \
                              - IMG_CARD_LABEL - 2)   // ": "

static void imagine_pump(void);
static void imagine_done(const llm_image_response_t *resp);
static bool imagine_cmd_init(void);
static void imagine_cmd_deinit(void);

#endif // IMAGINE_CMD_INTERNAL

#endif // BM_CMD_IMAGINE_H
