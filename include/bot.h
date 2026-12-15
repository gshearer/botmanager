#ifndef BM_BOT_H
#define BM_BOT_H

#include <stdbool.h>
#include <stdint.h>

#include "method.h"
#include "namespace.h"

#define BOT_NAME_SZ       64

// Room for every bound method kind of one bot, comma-joined. Sixteen
// bindings is bot_cfg.max_methods and the kinds are short words, so this
// is generous; bot_method_kinds() truncates rather than overflowing.
#define BOT_METHOD_KINDS_SZ  128

typedef enum
{
  BOT_CREATED,    // instance exists, configured but not started
  BOT_RUNNING,    // start() called, subscribed to methods, processing
  BOT_STOPPING    // stop() called, draining in-flight work
} bot_state_t;

typedef struct bot_inst bot_inst_t;

// Forward decl: cmd_ctx_t lives in cmd.h (tagged struct) and is
// passed through opaque where needed.
struct cmd_ctx;
#ifndef BM_CMD_CTX_T_DEFINED
#define BM_CMD_CTX_T_DEFINED
typedef struct cmd_ctx cmd_ctx_t;
#endif

// Functions a bot-behaviour plugin must implement. Stored in
// plugin_desc_t.ext for PLUGIN_BOT plugins (chat).
typedef struct
{
  const char *name;

  // Create instance-specific state. Returns opaque handle, or NULL on failure.
  void *(*create)(bot_inst_t *inst);

  void (*destroy)(void *handle);

  // The bot is already subscribed to its methods at this point.
  bool (*start)(void *handle);

  void (*stop)(void *handle);

  // Incoming message from a subscribed method. The bot plugin decides
  // what to do with the message (parse commands, forward to LLM, etc.)
  // and is responsible for submitting tasks to the work queue as
  // needed. msg is valid for the duration of the callback.
  void (*on_message)(void *handle, const method_msg_t *msg);

  // Optional: say `plain` in this bot's own voice. `instruction` tells
  // the mind what the line is FOR; `plain` is the caller's own
  // rendering, and doubles as what the mind falls back to when it
  // cannot better it. A true return moves the whole obligation to
  // reply -- exactly one, possibly long after this call returns --
  // onto the mind; false leaves it with the caller, which is why a
  // mind that declines must not have spoken. ctx is valid for this
  // call only, so a mind answering later copies what it needs.
  //
  // `tail` is the part of the line the mind may NOT write: appended
  // verbatim to whatever goes out, on every path including the
  // fallbacks. NULL or empty for a caller whose answer is entirely a
  // phrasing. See bot_persona_reply below for why it exists.
  bool (*persona_reply)(void *handle, const cmd_ctx_t *ctx,
      const char *instruction, const char *plain, const char *tail);

  // Optional: record that `text` happened, as something this bot
  // witnessed rather than something it said. `channel` is the room it
  // happened in. See bot_remember_event below for what it is for.
  bool (*remember_event)(void *handle, const char *method_kind,
      const char *channel, const char *text);
} bot_driver_t;

typedef struct
{
  uint32_t instances;         // total bot instances
  uint32_t running;           // instances in BOT_RUNNING state
  uint32_t methods;           // total bound methods across all bots
  uint32_t discovered_users;  // lifetime discovered users
  uint64_t cmd_dispatches;    // lifetime successful command dispatches
  uint64_t cmd_denials;       // lifetime permission denials
} bot_stats_t;

// name becomes KV prefix bot.<name>.*
bot_inst_t *bot_create(const bot_driver_t *drv, const char *name);

// Stops if running, unsubscribes from all methods, invokes driver
// destroy(), deletes KV namespace bot.<name>.*
bool bot_destroy(const char *name);

bot_inst_t *bot_find(const char *name);
const char *bot_inst_name(const bot_inst_t *inst);

// Can only be called while CREATED.
bool bot_bind_method(bot_inst_t *inst, const char *method_name,
    const char *method_kind);

// Can only be called while CREATED.
bool bot_unbind_method(bot_inst_t *inst, const char *method_name);

// Can only be called while CREATED. The namespace must already exist
// (use namespace_find). ns_name NULL clears.
bool bot_set_namespace(bot_inst_t *inst, const char *ns_name);

namespace_t *bot_get_namespace(const bot_inst_t *inst);

// Clear the namespace pointer on all bots bound to the named namespace.
// Used when a namespace is deleted. Works regardless of bot state.
void bot_clear_namespace(const char *ns_name);

// Stateless per-message identity resolution: exact temporary-MFA
// match first (lazy expiry — the one-time "identity expired" notice
// rides this call), then permanent MFA pattern gated on the user's
// autoidentify flag. metadata may be NULL/empty; the method context
// map is consulted for the sender in that case. Fills user_out and
// returns true when identified; false means anonymous.
bool bot_identity_resolve(bot_inst_t *inst, method_inst_t *method,
    const char *sender, const char *metadata,
    char *user_out, size_t user_sz);

// A method driver's report that it witnessed the sender behind
// `metadata` do something (seen) or leave the network (gone — IRC
// QUIT). Seen refreshes that sender's !identify login while it is
// still inside its window; gone ends it. Either may start the
// namespace's presence sweep on a worker, so both are cheap enough
// to call for every line. Call with no driver lock held.
void bot_identity_seen(bot_inst_t *inst, method_inst_t *method,
    const char *metadata);
void bot_identity_gone(bot_inst_t *inst, method_inst_t *method,
    const char *metadata);

// Attempt user discovery from an MFA string. If the bot has user
// discovery enabled (bot.<name>.userdiscovery != 0), a namespace
// bound, and the MFA string does not match any existing user, auto-
// creates a user from the handle portion of the MFA string, adds the
// MFA pattern, and returns the new username (static buffer).
const char *bot_discover_user(bot_inst_t *inst, const char *mfa_string);

// Resolves and subscribes to all bound methods, calls driver start().
// Transitions CREATED -> RUNNING.
bool bot_start(bot_inst_t *inst);

// Calls driver stop(), unsubscribes from all methods.
// Transitions RUNNING -> STOPPING -> CREATED.
bool bot_stop(bot_inst_t *inst);

bot_state_t bot_get_state(const bot_inst_t *inst);
const char *bot_state_name(bot_state_t s);

void bot_get_stats(bot_stats_t *out);

// `method_kinds` is the bot's bound method kinds, comma-joined by
// bot_method_kinds() — "" when nothing is bound. It names what the bot
// can do, which is what a listing wants; the bot plugin behind it is
// bot_driver_name() and there is only one of those.
typedef void (*bot_iter_cb_t)(const char *name, const char *method_kinds,
    bot_state_t state, uint32_t method_count,
    const char *namespace_name, uint64_t cmd_count, time_t last_activity,
    void *data);

void bot_iterate(bot_iter_cb_t cb, void *data);

// Ask the mind driving `ctx->bot` to say `plain` in its own voice --
// a command surface's opt-in to a persona-written line without
// reaching up into the plugin that owns the persona (PLUGIN.md Rule
// 2). False means nothing was said and the caller must reply for
// itself: no bot, no mind bound, no persona_reply slot, or a mind that
// declined. The driver reference is held for the length of the call
// and no longer; a mind that answers asynchronously owns that wait
// itself, exactly as it does for on_message.
//
// ⭑⭑ `tail` is the half of the line that is a FACT rather than a
// phrasing, and it is appended verbatim to whatever is sent -- the
// mind's answer, or `plain` on any path that falls back to it. Pass
// NULL when the whole line is a phrasing, which is every toy whose
// result IS its sentence.
//
// It exists because a caller cannot append to an answer that arrives
// after this returns, and asking the model to reproduce a structured
// value instead does not work: the duelling pit shipped without it and
// its bot combatant dropped the remaining-hitpoints block from about
// one line in four (board #85). A number the caller already knows must
// never make a round trip through a model to reach the channel.
//
// ⚠ It is appended AFTER the mind's markup is translated, so a tail
// may carry colour markers of its own; a model's cannot, by design.
bool bot_persona_reply(const cmd_ctx_t *ctx, const char *instruction,
    const char *plain, const char *tail);

// Tell the mind driving `botname` that something happened to it.
//
// ⭑⭑ It exists because a bot that ACTS THROUGH A COMMAND has no record
// of having acted. A command surface answers over cmd_reply /
// method_send, which never touches the bot's own message path, so
// nothing it does that way is in its memory: the duelling pit shipped a
// bot combatant that fought, won, died and was asked "gg" about a match
// it had no record of (board #86). The command surface is the only
// thing that knows the event happened, and this is how it says so.
//
// Recorded as WITNESSED, not as something the bot said — it is a fact
// about the room. That is also the only kind that comes back: a bot's
// own replies are not what recall returns.
//
// ⚠ One line per EVENT, never per step. This writes to the bot's
// conversation memory and its retrieval corpus, so a caller that logs
// every move of a game poisons both. Ask what the bot would still know
// an hour later and record that.
//
// `method_kind` is the method's kind string ("irc"), not an instance
// name. False means nothing was recorded: no such bot, no mind bound,
// or no remember_event slot. There is no delivery and nothing is said
// in the room -- this is memory, not speech.
bool bot_remember_event(const char *botname, const char *method_kind,
    const char *channel, const char *text);

// ---------------------------------------------------------------------------
// Situational providers -- what is happening TO a bot right now
// ---------------------------------------------------------------------------
//
// The PULL counterpart of bot_remember_event, and deliberately not the
// same thing. That seam answers *"what should this bot still know an
// hour from now"*; this one answers *"what is true of it at this
// instant"*, which must never be stored -- a mind that remembers a
// hitpoint total remembers a stale one, and a blow-by-blow written into
// a retrieval corpus poisons it.
//
// It exists because a bot acting through a COMMAND is invisible to
// itself twice over, and both blind spots are laws worth keeping. The
// command half of `chat` short-circuits before the conversational one,
// so even a human's `!attack <bot>` is never logged as chat; and the
// surface answers over cmd_reply, which never touches the bot's own
// message path. A bot fought a whole round in #cabal on 2026-09-03 and
// met the next question with *"I have no record of the fight"* (board
// #88). Neither law should bend for that; the state belongs in the
// prompt, fresh, and nowhere else.
//
// A provider writes at most `out_sz - 1` bytes plus a NUL into `out`
// and returns what it wrote. ⭑⭑ **Returning 0 is the usual answer** --
// nothing is happening to this bot, in this room, right now -- and the
// provider owes it CHEAPLY: this runs once per reply, on the path that
// assembles the prompt. Answer from a knob or a flag before you answer
// from a database.
//
// ⚠ It runs on whatever thread is building the prompt (for `chat`, a
// curl worker inside the retrieval callback) and holds no lock of
// core's. A provider that blocks blocks that one reply.
//
// ⚠ `method_name` is the method INSTANCE name ("hedgehogg_irc"), not
// the kind bot_remember_event takes. A room is a (method instance,
// channel) pair — a bot may hold two instances of one kind — and every
// surface that stores a room stores it that way.
typedef size_t (*bot_situation_cb_t)(const char *botname,
    const char *method_name, const char *channel,
    char *out, size_t out_sz, void *user);

// `user` is the unregistration cookie and must be unique per provider.
// Unregister before the plugin unloads, or the stored pointer dangles;
// reclaim below is the backstop, not the plan.
void bot_situation_register(bot_situation_cb_t cb, void *user);
void bot_situation_unregister(void *user);

// Every provider's answer about `botname`, one per line, into `out`.
// Returns the bytes written -- 0 means nothing is happening and the
// caller should emit no block at all rather than an empty one.
size_t bot_situation_collect(const char *botname, const char *method_name,
    const char *channel, char *out, size_t out_sz);

const char *bot_driver_name(const bot_inst_t *inst);
uint32_t bot_method_count(const bot_inst_t *inst);

// True when `kind` names a method bound to this bot, running or not.
// Case-insensitive, matching bot_resolve_method()'s kind comparison.
//
// bot_resolve_method() cannot answer this question: it hands back the
// method_inst_t, which is resolved at start time and therefore NULL for
// a CREATED bot — so a bot with a bound method reads as not having it.
bool bot_has_method_kind(const bot_inst_t *inst, const char *kind);

// Comma-joined bound method kinds ("irc, botmanctl") into `out`, each
// kind once however many instances of it are bound. Returns the byte
// length written; 0 means nothing is bound and `out` is "".
size_t bot_method_kinds(const bot_inst_t *inst, char *out, size_t out_sz);

// Find the first bot whose driver->name matches `driver_name`. Returns
// true on hit, with out_name (cap out_cap) and out_state populated.
// Used by the plugin loader to refuse unload of method/feature plugins
// while any bot still holds a pointer into the plugin's bot_driver_t.
// out_name / out_state may be NULL if the caller only needs presence.
bool bot_find_bound_to_driver(const char *driver_name,
    char *out_name, size_t out_cap, bot_state_t *out_state);

// ---------------------------------------------------------------------------
// Rebinding a bot across a plugin reload
// ---------------------------------------------------------------------------
//
// A bot holds two pointers into plugin mappings: its bot_driver_t (the
// bot plugin that gives it behaviour, e.g. chat) and, per bound method,
// a method_inst_t whose vtable belongs to a method plugin (e.g. irc).
// Neither is visible in the .provides/.requires graph, so a
// reload of either plugin would unmap code the bot is still pointing at
// — which is why both used to refuse the unload outright.
//
// These four give the loader a way to put the bot down and pick it back
// up instead. They are the reload's business alone; nothing else should
// call them.
//
//   bot_suspend_driver() — stop the driver, destroy its per-bot handle
//     and drop the vtable. Method subscriptions are left alone, so the
//     bot stays connected and merely goes deaf: bot_msg_handler drops
//     messages while the driver is NULL. Sessions survive.
//   bot_resume_driver() — re-register the driver's per-bot instance KV,
//     re-create the handle from `drv`, and start it again if the bot was
//     running. `kind` is the new plugin's kind, for the KV prefix.
//
//   bot_suspend_method() — a method's own state (the socket, the
//     connection) cannot outlive its mapping, so every RUNNING bot with
//     a bound method of that kind is stopped outright, unregistering the
//     method instance with it. A bot that is merely bound is recorded
//     too and left alone: it holds no instance, but its
//     bot.<bot>.<method>.* keys are reclaimed with the mapping just the
//     same, and only the resume puts them back.
//   bot_resume_method() — re-register the per-(bot, method) KV for every
//     suspended bot, and start the ones that were running again, which
//     re-creates the method instance from the reloaded driver and
//     reconnects it.
//
// Each returns the number of bots affected. Resuming a bot that was not
// suspended is a no-op, so a rollback may call them unconditionally.
uint32_t bot_suspend_driver(const char *driver_name);
uint32_t bot_resume_driver(const bot_driver_t *drv, const char *kind);
uint32_t bot_suspend_method(const char *method_kind);
uint32_t bot_resume_method(const char *method_kind);

// Returns the first bound method, or NULL. Useful for driver-side
// helpers (e.g. chatbot volunteer speech) that need a valid
// method_inst_t for an outbound channel send without reconstructing
// the routing layer.
//
// Both this and bot_resolve_method() return a NEW reference; release it
// with method_release() (`method.h` §Reference counting). NULL comes
// back for a binding whose instance a reload has unregistered, which is
// the same answer as no binding at all — the caller had nowhere to send.
method_inst_t *bot_first_method(const bot_inst_t *inst);

// Resolve a method instance bound to this bot from `key`, which may be
// either a method instance name (e.g. "drow") or a method kind (e.g.
// "irc"). Instance name wins when both interpretations are plausible;
// the kind match returns the first binding of that kind. Intended for
// user-facing destination specs like "<bot>:<key>:<target>" where the
// user shouldn't need to know whether they wrote an instance name or a
// kind.
method_inst_t *bot_resolve_method(const bot_inst_t *inst, const char *key);

// Called by the cmd layer on successful command dispatch: cmd_dispatch()
// (including its help redirect) and cmd_dispatch_resolved(). Not from
// core's deliver path — only the cmd layer knows a line became a command.
// cmd_dispatch_as() is bot-less by design and bumps only the process-wide
// counter.
void bot_inc_cmd_count(bot_inst_t *inst);

uint64_t bot_cmd_count(const bot_inst_t *inst);
time_t bot_last_activity(const bot_inst_t *inst);

// The most recent public (channel) line a bot witnessed, per
// (method-instance, channel). Command invocations (lines beginning with
// the bot's command prefix) are excluded, so consumers see the last
// *conversational* line — e.g. the `quote` feature immortalising whoever
// just spoke. Every bot maintains this automatically; no driver opt-in.
typedef struct
{
  char nickname[METHOD_NICKNAME_SZ];  // speaker's display nick
  char sender  [METHOD_SENDER_SZ];    // speaker's session key
  char text    [METHOD_TEXT_SZ];      // the line itself
  bool is_action;                     // true for emote/action lines
} bot_public_line_t;

// Fill `out` with the last public line witnessed by `inst` on the given
// method instance and channel. Returns false (leaving `out` untouched)
// when nothing has been seen there yet or on NULL inputs. Thread-safe.
bool bot_last_public_line(const bot_inst_t *inst,
    const method_inst_t *method, const char *channel,
    bot_public_line_t *out);

// Opaque handle from driver create(), or NULL. Used by show verb
// handlers that need to pull stats from the driver's private state
// (e.g. llm's in-flight counter).
void *bot_get_handle(const bot_inst_t *inst);

void bot_init(void);

// Register per-bot method KV keys by copying the method plugin's KV
// schema into the bot's namespace. Transforms bare suffix keys
// to bot.<botname>.<kind>.* with the same types and defaults.
// Returns 0 if plugin not found or no schema.
uint32_t bot_register_method_kv(const char *botname, const char *method_kind);

// Register a bot driver's kv_inst_schema (e.g., llm's per-instance
// keys) under "bot.<botname>." after a bot is created.
uint32_t bot_register_driver_kv(const char *botname, const char *bot_kind);

// ---------------------------------------------------------------------------
// Per-bot / per-(bot,method) KV contributors
// ---------------------------------------------------------------------------
//
// Lets a command/feature plugin layer its OWN KV keys onto every bot
// without core hardcoding plugin-specific keys (e.g. the `ask` plugin's
// `bot.<botname>.ask.*` and `bot.<botname>.<method>.ask.*` tiers). This
// keeps the layering clean: core owns the bot registry and merely invites
// registered contributors to decorate each bot / bound method.
//
//   bot_cb    — fires once per bot instance. Register `bot.<botname>.*`.
//   method_cb — fires once per (bot, bound method) pair. Register
//               `bot.<botname>.<method_kind>.*`, where `method_kind` is
//               the method plugin's kind string (e.g. "irc").
//
// Either callback may be NULL. On registration the contributor is
// immediately back-filled against every existing bot and its already-bound
// methods, so a hot-reloaded plugin re-attaches its keys. Thereafter each
// new bot and each freshly-bound method invokes every registered
// contributor. Unregister (by the same `user` cookie) before the plugin
// unloads, or the stored callback pointer dangles.
//
// Contributor callbacks MUST be self-contained (kv_register and friends);
// they must not re-enter bot APIs that take the bot lock.
typedef void (*bot_kv_bot_cb_t)(const char *botname, void *user);
typedef void (*bot_kv_method_cb_t)(const char *botname,
    const char *method_kind, void *user);

void bot_kv_contributor_register(bot_kv_bot_cb_t bot_cb,
    bot_kv_method_cb_t method_cb, void *user);
void bot_kv_contributor_unregister(void *user);

// Drop every contributor registered by code inside the address range
// [lo,hi) — one loaded object's mapping. Contributors are Class A (see
// PLIFE-3): the table retains two function pointers and a
// cookie, all of which die at dlclose, and the keys a contributor
// layered on already stand on their own.
// Returns the number of contributors removed.
uint32_t bot_reclaim_contributors_owned(uintptr_t lo, uintptr_t hi);

// The same, for the situation-provider table: one function pointer and
// a cookie per row, both dying at dlclose. Returns the number removed.
uint32_t bot_reclaim_situations_owned(uintptr_t lo, uintptr_t hi);

// Bots executing inside a driver vtable that lies in [lo,hi) right now:
// a message delivery in flight, or the deferred teardown of a driver a
// reload has already detached. Both are Class-B references core cannot
// reclaim, and unmapping on_message() out from under one is a SIGSEGV
// (SAN-18), so plugin_quiesce() polls
// this alongside the task and curl queues before it lets a dlclose
// proceed. Names the first one in `out` when out_cap > 0.
//
// The count is a moment's reading: a delivery that ends between the
// call and its use is gone. That is exactly what quiescence polls for.
uint32_t bot_driver_inflight_owned(uintptr_t lo, uintptr_t hi,
    char *out, size_t out_cap);

// Audit hooks: yield the pointers the bot registry retains on a
// plugin's behalf — the contributor table's callbacks and cookies, and
// each instance's bound driver vtable.
//
// Invoked UNDER the respective bot locks: the callback must be fast and
// must not re-enter any bot_* API.
typedef void (*bot_audit_cb_t)(const char *subject, const char *field,
    const void *ptr, void *data);

void bot_audit_iterate_contributors(bot_audit_cb_t cb, void *data);
void bot_audit_iterate_situations(bot_audit_cb_t cb, void *data);
void bot_audit_iterate_bindings(bot_audit_cb_t cb, void *data);

// Must be called after db_init().
bool bot_ensure_tables(void);

// Restore bot instances from database. Creates instances, binds
// methods, sets namespaces, and auto-starts previously running
// bots. Must be called after plugins are started and KV is loaded.
bool bot_restore(void);

// Must be called after kv_init() and kv_load().
void bot_register_config(void);

// Stops and destroys all instances.
void bot_exit(void);

// Must be called after cmd_init().
void bot_register_commands(void);

// Method-scoped bot verbs:
// A verb registers as a child of "bot" or "show/bot" via cmd_register()
// and is offered to a bot when its kind_filter is NULL or names a
// method the bot has bound. Dispatchers in core/bot_cmd.c resolve them
// with bot_has_method_kind(), so a verb is scoped by what the bot can
// do, never by the plugin that gives it a mind -- every bot shares one
// of those, which is why the mind's own verbs register kind-agnostic.

#ifdef BOT_INTERNAL

#include "common.h"
#include "clam.h"
#include "db.h"
#include "kv.h"
#include "alloc.h"
#include "plugin.h"
#include "pool.h"
#include "task.h"

typedef struct bot_method
{
  char               method_name[METHOD_NAME_SZ];
  char               method_kind[PLUGIN_NAME_SZ]; // plugin kind (e.g., "irc")
  // Written by a lifecycle operation, which walks this list with
  // bot_mutex released (bot_life_mutex is what makes the walk safe),
  // and read unlocked by /bot show and bot_resolve_method on a command
  // thread. _Atomic is the whole of what that needs: a reader wants one
  // field's current value and never a consistent pair of them.
  method_inst_t * _Atomic inst;     // resolved at start time
  _Atomic bool       subscribed;    // true if currently subscribed
  _Atomic bool       created_by_bot; // true if bot_start() created the instance
  struct bot_method *next;
} bot_method_t;

// Per-bot ring of last-witnessed public lines, keyed by (method, channel).
// Bounded and round-robin — a bot spanning more channels than slots keeps
// the most-recently-active ones. Read/written under bot_witness_lock.
#define BOT_WITNESS_MAX  16

// How many bots one reload can put down at once. A cascade that touches
// more than this on a dev instance is not a cascade, it is a restart.
#define BOT_SUSPEND_MAX  64

// bot_exit() waits this long, in 10 ms steps, for a delivery that was in
// flight when its bot was destroyed to free the instance — it does that
// under bot_mutex, so the mutex has to outlive it. Deliveries stop
// arriving the moment bot_destroy() unsubscribes, so in practice this
// costs nothing; the bound is there so a wedged delivery cannot wedge
// the shutdown.
#define BOT_EXIT_DRAIN_MS    500
#define BOT_EXIT_DRAIN_STEP  10

typedef struct
{
  bool  valid;
  char  method [METHOD_NAME_SZ];
  char  channel[METHOD_CHANNEL_SZ];
  char  nickname[METHOD_NICKNAME_SZ];
  char  sender  [METHOD_SENDER_SZ];
  char  text    [METHOD_TEXT_SZ];
  bool  is_action;
} bot_witness_t;

// What a plugin reload took away from a bot, and what it owes back.
// `driver` and `method` are never both set: a bot loses its behaviour
// or one of its methods, and the loader cycles one plugin at a time.
typedef struct
{
  bool driver;                        // bot_driver_t detached, inst->driver NULL
  bool method;                        // bot stopped for a method reload
  bool was_running;                   // ...and it was RUNNING when it happened
  char driver_name[BOT_NAME_SZ];      // driver to re-attach
  char method_kind[PLUGIN_NAME_SZ];   // method to re-bind
} bot_suspend_t;

struct bot_inst
{
  char                   name[BOT_NAME_SZ];
  // Identity a subscriber can carry without carrying the address.
  // method_deliver() fans out from a snapshot taken under its own lock,
  // so a bot destroyed in the gap would hand bot_msg_handler a freed
  // pointer; the id makes the lookup and the reference one locked step.
  // Assigned once at creation and never reused.
  uint64_t               id;
  // The vtable, the handle it belongs to, and the state readers watch.
  // All three are read without bot_mutex — by bot_driver_name(),
  // bot_get_handle() and /bot show — so all three carry their own
  // atomicity. Lifetime is a separate question, and `refs` below is its
  // answer.
  const bot_driver_t * _Atomic driver;
  void * _Atomic         handle;         // driver-specific state
  _Atomic bot_state_t    state;
  bot_method_t          *methods;        // linked list of bound methods
  uint32_t               method_count;
  namespace_t           *namespace;      // optional namespace
  // The three counters below are written from a method's delivery
  // thread and read from a command thread, so every access to them
  // goes through __atomic_* with relaxed ordering — never a plain
  // increment or load, on either side. They are display state; the
  // ordering they do not promise is ordering nothing else needs.
  uint64_t               msg_count;    // total messages received
  uint64_t               cmd_count;    // total commands dispatched
  time_t                 last_activity; // last message received
  bot_witness_t          witness[BOT_WITNESS_MAX]; // last public lines
  uint32_t               witness_next;  // round-robin insert cursor
  bot_suspend_t          susp;         // set only across a plugin reload
  // Message deliveries in flight, and what a teardown that landed
  // during one still owes. bot_msg_handler lifts (driver, handle) under
  // bot_mutex and holds a reference for the length of the callback; a
  // reload or a /bot del that arrives meanwhile detaches the vtable
  // under the same lock and leaves the rest here for whoever leaves
  // last. Nothing ever waits — see bot_release().
  uint32_t               refs;
  const bot_driver_t    *dying_drv;    // teardown owed by the last holder
  void                  *dying_handle;
  bool                   dying_stop;   // ...and stop() before destroy()
  bool                   doomed;       // unlinked; the last holder frees it
  struct bot_inst       *next;
};

typedef struct
{
  uint32_t max_methods;
} bot_cfg_t;

#endif // BOT_INTERNAL

// The registry itself — the one list of bots, its lock, and its counters.
// Separate from BOT_INTERNAL because these are *definitions*, not
// declarations: a second translation unit that defined BOT_INTERNAL would
// get its own private, permanently-empty bot list and its own mutex, and
// nothing would say so. Only bot.c may define this guard.
#ifdef BOT_REGISTRY_INTERNAL

static bot_cfg_t bot_cfg = {
  .max_methods = 16,
};

static bot_inst_t      *bot_list  = NULL;
static pthread_mutex_t  bot_mutex;

// Serialises the lifecycle operations — create, start, stop, destroy,
// bind, unbind, suspend, resume — each for its whole length. That is
// what lets every one of them make its foreign calls (the driver
// vtable, method_find/register/subscribe/unsubscribe/unregister, all of
// which log) with bot_mutex released and still find the binding list
// exactly as it left it. Recursive for the reason plugin_mutate_mutex
// is: bot_suspend_method() calls bot_stop() and bot_resume_method()
// calls bot_start() on the same thread.
//
// Order is life -> bot. Never take this while holding bot_mutex, and
// never hold bot_mutex across anything that can clam(): a clam
// destination routed to a bot resolves through bot_find().
static pthread_mutex_t  bot_life_mutex;

// Never reused, so a stale subscriber id resolves to nothing.
static uint64_t         bot_next_id = 0;

// Instances unlinked with a delivery still inside them, whose free the
// last holder owes. bot_exit() waits for this to reach zero before it
// destroys the locks that holder is about to take.
static uint32_t         bot_deferred_frees = 0;

// Guards the per-bot witness rings (written on the delivery thread, read
// from command worker threads). Static-initialised — no bot_init hook.
static pthread_mutex_t  bot_witness_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t         bot_count = 0;
static bool             bot_ready = false;

static bot_method_t    *bot_method_freelist    = NULL;
static uint32_t         bot_method_free_count  = 0;

static uint32_t         bot_stat_discoveries   = 0;

// The identify sweep's own clock (bot_restore() .. bot_exit()). Activity
// alone cannot be the clock: a channel quiet for longer than a bot's
// identtimeout would age out every login in it, present or not.
static task_handle_t    bot_identity_clock     = TASK_HANDLE_NONE;

#endif // BOT_REGISTRY_INTERNAL

#ifdef BOT_CMD_INTERNAL

#include "common.h"
#include "cmd.h"
#include "colors.h"
#include "db.h"
#include "kv.h"
#include "alloc.h"
#include "plugin.h"
#include "pool.h"
#include "validate.h"

#include <stdio.h>
#include <string.h>

typedef struct
{
  const cmd_ctx_t *ctx;
  uint32_t         count;
} bot_cmd_list_state_t;

// Accumulator for cmd_find_child_for_bot()'s child iteration. Exact
// name beats abbrev, so both are collected and the exact one wins.
typedef struct
{
  const char         *name;     // verb the caller typed
  const bot_inst_t   *inst;     // bot whose methods gate the match
  const cmd_def_t    *exact;
  const cmd_def_t    *abbrev;
} bot_cmd_child_match_t;

// State threaded through help_list_children_for_bot()'s iteration.
// A NULL `inst` means "list every child", not "a bot with no methods".
typedef struct
{
  const cmd_ctx_t  *ctx;
  const bot_inst_t *inst;
  uint32_t          count;
} help_list_ctx_t;

#endif // BOT_CMD_INTERNAL

#endif // BM_BOT_H
