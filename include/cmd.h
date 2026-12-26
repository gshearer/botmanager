#ifndef BM_CMD_H
#define BM_CMD_H

#include <stdbool.h>
#include <stdint.h>

#include "bot.h"
#include "method.h"
#include "nl.h"
#include "namespace.h"

#define CMD_NAME_SZ      32
// "cmd." + a name + ".in_voice" + NUL.
#define CMD_FEAT_KEY_SZ  (CMD_NAME_SZ + 16)
#define CMD_MODULE_SZ    32
#define CMD_USAGE_SZ     128
#define CMD_PREFIX_SZ    8
#define CMD_MAX_ARGS     8
#define CMD_ARG_SZ       256

// Maximum entries scanned in a kind_filter array. The array itself is
// NULL-terminated; this cap exists only to bound resolution and
// help-listing loops against pathologically long filters.
#define CMD_KIND_FILTER_MAX 8

typedef struct cmd_def cmd_def_t;

// Controls where a command may be used. Scope is enforced during
// dispatch — a violation produces an error reply on the originating
// channel/DM. Operator commands bypass scope checks.
typedef enum
{
  CMD_SCOPE_ANY     = 0,  // usable in both public and private contexts
  CMD_SCOPE_PRIVATE = 1,  // private messages only (e.g., identify)
  CMD_SCOPE_PUBLIC  = 2,  // public channels only
} cmd_scope_t;

typedef enum
{
  CMD_ARG_NONE,       // no validation (any non-empty string)
  CMD_ARG_ALNUM,      // alphanumeric + underscores (validate_alnum)
  CMD_ARG_DIGITS,     // digits only (validate_digits)
  CMD_ARG_HOSTNAME,   // hostname chars (validate_hostname)
  CMD_ARG_PORT,       // port number 1-65535 (validate_port)
  CMD_ARG_CHANNEL,    // IRC channel name (validate_irc_channel)
  CMD_ARG_CUSTOM      // custom validator function
} cmd_arg_type_t;

#define CMD_ARG_REQUIRED  0x00   // argument must be present (default)
#define CMD_ARG_OPTIONAL  0x01   // argument may be omitted
#define CMD_ARG_REST      0x02   // capture remainder of line (last arg only)

typedef bool (*cmd_arg_validator_t)(const char *str);

// One positional argument descriptor. maxlen is bounded by the token
// row the argument lands in: 0 means the CMD_ARG_SZ - 1 default, and
// anything larger is refused at registration rather than truncated.
// Input over it is refused too — the parser never trims a token to fit.
// It is a LENGTH, not a buffer size: where the consumer stores the token
// in a char[X_SZ], the descriptor says X_SZ - 1. A bare X_SZ admits one
// character past what that field holds, and the copy at the far end is
// the thing that loses it.
typedef struct
{
  const char           *name;      // display name for error messages
  cmd_arg_type_t        type;      // validation type
  uint8_t               flags;     // CMD_ARG_REQUIRED, CMD_ARG_OPTIONAL, CMD_ARG_REST
  size_t                maxlen;    // max length (0 = CMD_ARG_SZ - 1)
  cmd_arg_validator_t   custom;    // validator (CMD_ARG_CUSTOM only)
} cmd_arg_desc_t;

// Pre-parsed argument result passed to the command callback.
typedef struct
{
  const char *argv[CMD_MAX_ARGS];  // pointers into parsed token buffers
  uint8_t     argc;                // number of arguments actually parsed
} cmd_args_t;

// Natural-language hinting:
// A command becomes visible to the NL bridge by attaching a cmd_nl_t
// to its registration. The struct carries:
//   - an intent phrase ("when should the LLM pick this verb")
//   - a canonical syntax line ("/weather <zipcode|city>")
//   - per-slot semantic typing + optional user-default fallback flag
//   - >=2 example (utterance, invocation) pairs for few-shot priming
// All strings are static / caller-owned. The registry keeps pointers;
// it never copies.
//
// cmd_nl_t is pure declarative metadata. The chat plugin is the sole
// interpreter — it renders these hints into the LLM prompt, parses
// the model's slash line, substitutes any user-scoped defaults for
// an absent slot, and dispatches. Sponsors describe what their
// command does and how it's shaped; they do not get a callback hook
// on the NL path.

typedef enum
{
  CMD_NL_ARG_FREE      = 0,  // any text
  CMD_NL_ARG_NICK      = 1,  // username on the current method
  CMD_NL_ARG_ZIPCODE   = 2,  // 5-digit US zip
  CMD_NL_ARG_CITY      = 3,  // city name (sponsor's command body normalizes)
  CMD_NL_ARG_LOCATION  = 4,  // zip OR city OR landmark (most weather-shaped)
  CMD_NL_ARG_DURATION  = 5,  // "5m", "1h", "90s"
  CMD_NL_ARG_DATE      = 6,  // ISO or natural date
  CMD_NL_ARG_INT       = 7,
  CMD_NL_ARG_URL       = 8,
  CMD_NL_ARG_TOPIC     = 9,  // freeform phrase, e.g., search term
} cmd_nl_arg_type_t;

// cmd_nl_slot_t.flags — OR-combinable bits. uint16_t to leave room for
// future knobs without another widening. Bit 0x0002 is intentionally
// reserved (used to be FROM_DOSSIER); do not reuse without thought.
#define CMD_NL_SLOT_REQUIRED      0x0000  // default (pedagogical alias)
#define CMD_NL_SLOT_OPTIONAL      0x0001  // LLM may omit this slot
#define CMD_NL_SLOT_REMAINDER     0x0004  // consumes the remainder of line
#define CMD_NL_SLOT_USER_DEFAULT  0x0008  // if omitted, a reasonable
                                          // default is derivable from the
                                          // asking user's profile; the
                                          // chat plugin decides how

typedef struct
{
  const char        *name;   // slot label, e.g., "location"
  cmd_nl_arg_type_t  type;
  uint16_t           flags;  // CMD_NL_SLOT_*
} cmd_nl_slot_t;

// Alias for the shared nl_example_t (include/nl.h). Kept as a named
// typedef so existing designated-initializer sites (.utterance /
// .invocation) keep working unchanged.
typedef nl_example_t cmd_nl_example_t;

// Top-level NL hint attached to a command registration.
//
// ⚠ BUDGET: `when` + `syntax` + every example must fit ONE 1024-byte
// stanza in the chat plugin's COMMANDS builder. A declaration that
// overflows it costs its own entry — the command becomes invisible to
// the model while remaining perfectly typeable — and the only notice is
// a WARN naming it. Keep `when` to a couple of sentences and let the
// examples carry the grammar; they teach better than prose does.
typedef struct
{
  const char              *when;           // one-line intent phrase
  const char              *syntax;         // LLM-facing usage line
  const cmd_nl_slot_t     *slots;          // may be NULL if no slots
  uint8_t                  slot_count;
  const cmd_nl_example_t  *examples;       // REQUIRED; >=2 entries
  uint8_t                  example_count;

  // NL-bridge dispatch rewrite. Used only when the LLM is taught
  // (via syntax/examples) to emit a leaf-name slash-command whose real
  // dispatcher path is deeper than the root.
  //
  //   NULL     — bridge uses the emitted leaf name + LLM args verbatim
  //              (current behavior; top-level commands leave this NULL).
  //   non-NULL — bridge synthesises "<prefix><dispatch_text> <args>"
  //              into the dispatched text, with "$bot" in dispatch_text
  //              replaced by bot_inst_name(inst). Must parse from the
  //              root via the existing cmd_dispatch subcommand resolver.
  //
  // Kept in sync with the command's parent_path at registration, e.g.:
  //   registered at parent="show/bot", leaf name "model"
  //   dispatch_text = "show bot $bot model"
  const char              *dispatch_text;
} cmd_nl_t;

// Defined below, beside the feature bits it carries; named here because
// both cmd_ctx_t and cmd_decl_t hold one and both precede it.
typedef struct cmd_feat cmd_feat_t;

// What a command's output MEANS. Without it an answer and a refusal are
// the same thing to a consumer — one line of text — and the only consumer
// that cannot recover from the confusion is a language model, which will
// relay a usage line to a channel because relaying is what it was asked
// to do and the usage line is the only material it was given.
//
// It rides on the ctx rather than on the handler's return, because a
// command that answers from a curl completion has already returned by the
// time it knows: an async command deep-copies the ctx alongside its
// request (method_msg_t does the same for reply_sink_id), sets the result
// on that copy, and cmd_reply reads it off whichever ctx it is handed.
//
// OK is 0, so a two-state test separates an answer from a refusal and
// loses only WHICH refusal — never the other way round.
//
// ⭑ A command that looked and found nothing definite ("no such symbol")
// reports OK. That is a true fact about the world and the caller is
// entitled to hear it. REFUSED and DENIED are facts about US.
//
// UNSUPPORTED is the one fact about us an asker is owed: without it "I
// can't do that kind of repeat" reaches them as a glitch worth retrying.
// It is the only refusal whose text a persona is shown.
typedef enum
{
  CMD_RESULT_OK      = 0,  // an answer — relay it
  CMD_RESULT_REFUSED = 1,  // bad arguments, or we could not run it at all
  CMD_RESULT_DENIED  = 2,  // caller may not do this; identifying would fix it
  CMD_RESULT_UNSUPPORTED = 3,  // we cannot do what was asked, and the line
                               // says so in words for a person: no syntax,
                               // no option, no command name
  CMD_RESULT_DONE = 4,     // the act was the answer: a bot asked for it in
                           // words adds none of its own
} cmd_result_t;

// Context passed to command callbacks. Contains everything needed
// to process the command and send a response. Tagged struct so other
// headers (e.g., bot.h) can forward-declare it without a cycle.
struct cmd_ctx
{
  bot_inst_t          *bot;       // bot instance
  const method_msg_t  *msg;       // full message context
  const char          *args;      // raw arguments after command name
  const char          *username;  // authenticated username, or NULL

  // The namespace `username` is resolved against. Normally NULL, and a
  // context that carries a bot leaves it that way — core reaches
  // through the bot. cmd_dispatch_as has no bot and is handed a
  // namespace instead, so that path names it here; it is the only one
  // that has to.
  namespace_t            *ns;

  const cmd_args_t    *parsed;    // pre-parsed args, or NULL if no spec
  void                *data;      // opaque callback data from registration

  // The command's own identity, so a handler can reach the knobs its
  // registration created without restating its own name. Both are
  // plugin-owned and valid for this call only, held by the in-flight
  // guard exactly as arg_desc is.
  const char          *name;      // registered name, never NULL
  const cmd_feat_t    *feat;      // what it declared, or NULL

  // Set through cmd_result_set(), never written directly — the handler
  // holds this struct const and the accessor owns the one cast.
  cmd_result_t         result;    // CMD_RESULT_OK until a command says otherwise
};
#ifndef BM_CMD_CTX_T_DEFINED
#define BM_CMD_CTX_T_DEFINED
typedef struct cmd_ctx cmd_ctx_t;
#endif

// Invoked on a worker thread via the task system. ctx is valid for
// the duration of the callback.
typedef void (*cmd_cb_t)(const cmd_ctx_t *ctx);

// Help extender callback. Invoked by /help when the resolved command
// has remaining tokens that don't match static children. The extender
// can use the remaining args to produce context-sensitive help (e.g.
// resolving a bot instance name to enumerate kind-specific verbs).
typedef void (*cmd_help_extender_t)(const cmd_ctx_t *ctx,
    const char *rest);

// Optional behaviours a command opts into. A command that declares one
// must supply what it needs; cmd_register refuses it otherwise, so a
// half-declared feature is a load-time failure rather than a surprise at
// first use.
typedef enum
{
  CMD_FEAT_VOICE = 1u << 0,   // output may be re-spoken by the bot's persona
} cmd_feat_bits_t;

// Reached as cmd_decl_t.feat; NULL means the command opts into nothing,
// which is every command in the tree but the four misc toys. Pointed-at
// storage is kept by the registry and must outlive the registration.
struct cmd_feat
{
  uint32_t features;              // OR of cmd_feat_bits_t

  // Required when CMD_FEAT_VOICE is set. The FIXED half of the prompt
  // and nothing else -- the imperative, "Announce the result, in your
  // own voice." Whatever varies per invocation is the `facts` argument
  // to cmd_reply_voiced, because only the call site knows it.
  const char *voice_framing;
};

// Everything cmd_register needs, named. Designated-initialised at every
// site: an omitted field is zero, which is the "not used" value for all
// of them. Added fields therefore cost existing callers nothing — that
// property is the whole reason this is a struct and not sixteen
// parameters.
//
// The struct itself is read and finished with before cmd_register
// returns; what it points at is not. usage, description, help_long,
// arg_desc, kind_filter and nl are all kept by the registry, so each
// must outlive the registration — a string literal, or static storage
// the registrant owns.
typedef struct
{
  const char           *module;       // clam context + owning plugin
  const char           *name;
  const char           *usage;
  const char           *description;
  const char           *help_long;
  const char           *group;        // namespace group, e.g. "everyone"
  uint16_t              level;
  cmd_scope_t           scope;
  method_type_t         methods;      // METHOD_T_ANY, or a bitmask of types
  cmd_cb_t              cb;
  void                 *data;         // opaque, handed back to cb
  const char           *parent_path;  // NULL = register at root
  const char           *abbrev;       // NULL = no short form
  const cmd_arg_desc_t *arg_desc;
  uint8_t               arg_count;
  const char *const    *kind_filter;  // NULL-terminated method kinds
  const cmd_nl_t       *nl;           // NULL = invisible to the NL bridge
  const cmd_feat_t     *feat;         // NULL = declares no optional feature
} cmd_decl_t;

// Register a command in the unified command tree.
//
// All commands — show views, set handlers, actions — use this single
// registration function. Tree position is determined by parent_path:
//   NULL       — root-level command
//   "bot"      — child of root command "bot"
//   "irc/network" — child of "network" under root command "irc"
//
// Every command has a default group and permission level. To use the
// command, a user must be a member of the group with at least the
// specified level. Unauthenticated users can only access commands in
// the "everyone" group at level 0.
//
// methods is a bitmask of method types this command is visible on
// (METHOD_T_ANY for all, or e.g. METHOD_T_BOTMANCTL | METHOD_T_IRC).
// abbrev must be unique among siblings.
// kind_filter is a NULL-terminated array of *method* kind strings; a
// verb registered under "bot" or "show/bot" is offered to a bot when
// the filter is NULL (every bot) or names a method that bot has bound.
// nl is an optional natural-language hint.
bool cmd_register(const cmd_decl_t *decl);

// Unregister a command and its entire subtree, addressed with the same
// slash-delimited grammar cmd_register() uses for parent_path:
//   "attack"            the root command `attack`
//   "show/attack"       the `attack` child of root `show`
//   "irc/network/list"  a leaf three levels deep
// Removal is depth-first: every descendant is freed before its parent,
// so no definition is ever reparented. An unresolved path is silent --
// teardown must be idempotent, and so is a call made after cmd_exit():
// a plugin's deinit() runs long after the registry it is unregistering
// from was freed, and gets 0.
// returns: number of definitions removed; 0 if the path does not resolve
uint32_t cmd_unregister_path(const char *path);

// Drop every definition registered by code inside the address range
// [lo,hi) — one loaded object's mapping. Commands are Class A (see root
// PLIFE-3): dropping them is always correct and
// order-independent, so core reclaims whatever a plugin's deinit() left
// behind rather than letting it dangle past dlclose.
//
// Ownership is the return address captured at cmd_register(), not
// cmd_def_t.module — a module label is chosen by the registrant and
// several plugins register under names that are not their own.
// A subtree is reclaimed whole; a child owned by a *different* object
// is a layering bug and is reported, not silently kept.
// returns: number of definitions removed.
uint32_t cmd_reclaim_owned(uintptr_t lo, uintptr_t hi);

// When /help resolves to this command and there are remaining tokens
// that don't match children, the extender is called instead of showing
// "unknown command". child NULL means root-level.
//
// ⚠ Core only, today and by intent. The extender is called with
// cmd_mutex released and nothing counts it, so an extender living in a
// plugin would be a Class-B reference the quiescence barrier cannot
// see — the defect cmd_inflight_owned() exists to close for handlers.
// Both registrants in the tree are core (core/bot_cmd.c); a plugin
// registering one owes the same accounting first.
bool cmd_set_help_extender(const char *name, const char *child,
    cmd_help_extender_t ext);

// Root-level lookup.
const cmd_def_t *cmd_find(const char *name);

const cmd_def_t *cmd_find_child(const cmd_def_t *parent, const char *name);

// The definition's own kind_filter, or NULL when it is kind-agnostic.
// The returned array is the caller-owned static storage handed to
// cmd_register(); read it with CMD_KIND_FILTER_MAX as the bound.
// core/bot_cmd.c is the interpreter -- it decides which bots a filter
// admits (see include/bot.h §Method-scoped bot verbs).
const char *const *cmd_kind_filter_of(const cmd_def_t *def);

uint32_t cmd_count(void);

// Called when a bot instance is destroyed.
void cmd_bot_cleanup(bot_inst_t *inst);

// Default prefix is "!".
bool cmd_set_prefix(bot_inst_t *inst, const char *prefix);

// Returns prefix string, or "!" if not set.
const char *cmd_get_prefix(const bot_inst_t *inst);

// Dispatch a message as a potential command for a bot instance. Parses
// the command prefix and name from msg->text, verifies permissions, and
// submits a task to the work queue for non-blocking execution.
// Returns FAIL if: message does not start with the command prefix,
// command not found, permission denied, or task submission failed.
bool cmd_dispatch(bot_inst_t *inst, const method_msg_t *msg);

// Pure predicate form of the permission / scope / method-type gate that
// cmd_dispatch applies. No logging, no replies, no side effects. Callers
// that want a preflight decision (e.g. the NL bridge deciding whether to
// synthesize a command from LLM output, or the prompt assembler deciding
// whether to advertise a command to the model) use this; the actual
// denial replies remain cmd_dispatch's responsibility.
// Returns true if the caller (resolved via bot_identity_resolve) is
// permitted to run `def` in the context described by `msg`; false on
// any denial or on NULL inputs.
bool cmd_permits(bot_inst_t *inst, const method_msg_t *msg,
    const cmd_def_t *def);

// Dispatch a command on a method instance asserting an explicit caller
// identity. The permission check runs the normal group/level formula
// against that identity — no bypasses. Used for non-user-originated
// dispatch paths (e.g., botmanctl, NL bridges) where identity is
// supplied directly rather than resolved from a chat session.
// Returns SUCCESS if the command was executed (including denials that
// were surfaced as reply messages); FAIL if the command does not exist
// or wire preconditions (missing inst, malformed args) failed.
// `ns` may be NULL only for well-known system identities that the
// command system will accept as pre-authenticated (today: the literal
// owner principal with a synthetic full-membership profile).
// `reply_route` is the caller's driver-private reply address, copied
// into the synthetic message so replies produced after this call
// returns still reach the session that asked; NULL or empty leaves the
// message routed by sender as before.
bool cmd_dispatch_as(const char *cmd_name, const char *args,
    method_inst_t *inst, namespace_t *ns, const char *username,
    const char *reply_route);

// Dispatch a pre-resolved command definition. Bypasses cmd_dispatch's
// root-walk + subcommand resolution AND the permission / scope /
// method-type gates: the caller must have authorized the call itself
// (e.g. via cmd_permits against the leaf). Submits a task to the
// worker pool so the command body runs off the caller's thread.
// Use: NL bridge invoking a subcommand leaf whose admin-gated parent
// would otherwise deny the walk before the leaf's own (everyone-0)
// perms apply.
// Returns SUCCESS if a task was submitted, FAIL on NULL inputs or
// task-pool submission failure.
bool cmd_dispatch_resolved(bot_inst_t *inst, const method_msg_t *msg,
    const cmd_def_t *def, const char *args);

// Send a reply to the originator of a command. If the message came from
// a channel, replies to the channel. If it was a DM (empty channel),
// replies to the sender directly. A message carrying a live
// reply_sink_id is diverted to that sink instead — see §Reply sinks.
bool cmd_reply(const cmd_ctx_t *ctx, const char *text);

// Reply with a command's usage line behind the "usage: " prefix. A usage
// string is a caller-owned pointer with no declared cap -- CMD_USAGE_SZ
// bounds the buffers a caller may choose to BUILD one in, never the
// string a registration hands core -- so the prefix is applied against
// the length actually present. Nothing is written for a NULL or empty
// usage.
void cmd_reply_usage(const cmd_ctx_t *ctx, const char *usage);

// Reply with a multi-line text one line per reply, split on '\n' — a
// help_long, say. A single cmd_reply carrying newlines is folded onto
// one line by the IRC method and can overrun its line budget. Nothing
// is written for a NULL or empty text; a trailing newline adds no line.
void cmd_reply_lines(const cmd_ctx_t *ctx, const char *text);

// Declare what this command's output means, before the cmd_reply that
// carries it. Every reply made through this ctx from here on is tagged,
// so an async command sets it on the ctx copy it kept with its request.
//
// A command that never calls this answers CMD_RESULT_OK, which is the
// behaviour every caller had before the result existed.
void cmd_result_set(const cmd_ctx_t *ctx, cmd_result_t result);

// Reply with `plain`, in the bot's persona where this command declared
// CMD_FEAT_VOICE, its cmd.<name>.in_voice knob is on, and a mind will
// take it. Anything else falls through to cmd_reply, so the line is
// never dropped -- bot_persona_reply already answers false for "no bot,
// no mind bound, no persona_reply slot, or a mind that declined".
//
// `facts` is what varies per invocation and is NOT already legible in
// `plain` -- eightball's question, roulette's victim. NULL where `plain`
// carries the whole story, which is the common case. The mind is sent
// "<facts> <voice_framing>", or the framing alone when facts is NULL.
//
// ⚠ True from bot_persona_reply means the mind OWES the reply and will
// send it seconds from now; it is a submit, not a call. A caller that
// must be heard before some other effect lands keeps its own line and
// calls cmd_reply directly (roulette does exactly this on a real KILL).
void cmd_reply_voiced(const cmd_ctx_t *ctx, const char *plain,
    const char *facts);

// Write the knob key `def`'s registration created for CMD_FEAT_VOICE
// into `buf`. ⚠ A PREDICATE, not a lifecycle result: true means the
// command declared the feature, false means it did not and `buf` is
// empty. Do not read it as SUCCESS/FAIL, which are inverted (common.h).
bool cmd_feat_voice_key_of(const cmd_def_t *def, char *buf, size_t cap);

// The widest header cmd_reply_table_head will draw a rule under. A
// header past this keeps its rule — the rule simply stops at the
// ceiling. No table in the tree comes near it.
#define CMD_TABLE_COLS_MAX  160

// Reply with a table's header row, and the rule that runs exactly as
// far under it.
//
// Both the indent and the width are READ from `head` rather than passed
// in, so a column that widens or a label that lengthens carries the rule
// with it and the two can never fall out of step. Write `head` already
// indented and already wearing its own emphasis — CLR_BOLD is the house
// treatment — and the rule arrives in the gray display_rule draws.
//
// Two lines go out, so this must be called with no lock held that
// cmd_reply's delivery path could re-enter.
bool cmd_reply_table_head(const cmd_ctx_t *ctx, const char *head);

// §Reply sinks — divert a dispatched command's cmd_reply() output to a
// collector instead of the wire.
//
// A collector registers a callback and threads the returned id through
// method_msg_t.reply_sink_id on the message it dispatches. Every
// cmd_reply() whose ctx->msg carries that id delivers the line to the
// callback instead of method_send. The id — never a pointer — is what
// rides the message: async commands deep-copy the whole method_msg_t,
// so the id survives every async hop for free, and once the owner
// unregisters, a stale id falls through to normal wire delivery
// instead of dangling into a dead mapping.
//
// `fn` runs on whatever thread called cmd_reply (task workers, curl
// completions) and is invoked UNDER the registry lock: it must be
// fast, must not block, and must not re-enter cmd_sink_*. After
// cmd_sink_unregister() returns, fn is not running and will never run
// again for that id — that guarantee is what lets a plugin retract its
// sinks in stop() before its mapping goes away.
typedef void (*cmd_sink_fn_t)(void *data, const char *line,
    cmd_result_t result);

// Returns the new sink id (non-zero), or 0 on a NULL fn.
uint64_t cmd_sink_register(cmd_sink_fn_t fn, void *data);

// Unknown / already-removed ids are a no-op.
void cmd_sink_unregister(uint64_t id);

// Deliver one line to sink `id`. Returns false when the id is stale —
// the caller falls through to normal delivery. cmd_reply is the
// intended caller; collectors never call this themselves.
bool cmd_sink_deliver(uint64_t id, const char *line, cmd_result_t result);

// Command definition accessors (cmd_def_t is opaque outside cmd.c).

const char *cmd_get_module(const cmd_def_t *def);
const char *cmd_get_description(const cmd_def_t *def);
const char *cmd_get_usage(const cmd_def_t *def);
const char *cmd_get_help_long(const cmd_def_t *def);
const char *cmd_get_name(const cmd_def_t *def);
bool cmd_has_children(const cmd_def_t *def);
bool cmd_is_child(const cmd_def_t *def);
const cmd_def_t *cmd_get_parent(const cmd_def_t *def);
const char *cmd_get_abbrev(const cmd_def_t *def);
const char *cmd_get_group(const cmd_def_t *def);
uint16_t cmd_get_level(const cmd_def_t *def);
method_type_t cmd_get_methods(const cmd_def_t *def);
cmd_scope_t cmd_get_scope(const cmd_def_t *def);

// Returns NULL if the command is not NL-capable.
const cmd_nl_t *cmd_get_nl(const cmd_def_t *def);

// Invoke a command's callback directly with the given context. The
// caller is responsible for populating any fields the callback relies
// on (ctx->bot, ctx->args, ctx->parsed, etc.). This bypasses permission
// checks and the task queue; use it only from dispatchers that have
// already authorized the caller.
void cmd_invoke(const cmd_def_t *def, const cmd_ctx_t *ctx);

typedef void (*cmd_iter_cb_t)(const cmd_def_t *def, void *data);

// Iterate top-level root commands (parent == NULL).
void cmd_iterate_root(cmd_iter_cb_t cb, void *data);

void cmd_iterate_children(const cmd_def_t *parent, cmd_iter_cb_t cb,
    void *data);

// Commands whose handler is executing inside a mapping in [lo,hi)
// right now. A plugin's cmd_cb_t is a Class-B reference core cannot
// reclaim: cmd_reclaim_owned() frees the cmd_def_t before dlclose, but
// the function itself may be on a worker's stack, and unmapping it out
// from under one is a SIGSEGV (OBS-15). The task queue
// cannot answer this — a command task's own cb is core's cmd_task_cb,
// one pointer above the plugin's — so plugin_quiesce() polls this
// alongside it. Names the first one in `out` when out_cap > 0.
//
// The window covers the argument parse as well as the call: arg_desc
// and any cmd_arg_validator_t it names live in the same mapping.
//
// Nothing waits. What holds the mapping open meanwhile is the count
// itself (core/AGENTS.md §Patterns), so the reading is a moment's: a
// handler that returns between the call and its use is gone, which is
// exactly what quiescence polls for.
uint32_t cmd_inflight_owned(uintptr_t lo, uintptr_t hi,
    char *out, size_t out_cap);

// Audit hook: yields every pointer the command registry retains, one
// invocation per (definition, field). `subject` is the definition's
// slash-joined registration path — the same address space
// cmd_unregister_path() takes, so a leak report names its own fix.
// `ptr` may be NULL (the callback filters).
//
// Invoked UNDER cmd_mutex: the callback must be fast and must not
// re-enter any cmd_* API.
typedef void (*cmd_audit_cb_t)(const char *subject, const char *field,
    const void *ptr, void *data);

void cmd_audit_iterate(cmd_audit_cb_t cb, void *data);

// Registers the built-in root commands (/help, /show, /set). Must be
// called after bot_init().
void cmd_init(void);

typedef struct
{
  uint32_t registered;        // total command definitions
  uint64_t dispatches;        // lifetime successful dispatches
  uint64_t denials;           // lifetime permission/method-type rejections
} cmd_stats_t;

void cmd_get_stats(cmd_stats_t *out);

// Atomic reads. Either pointer may be NULL.
void cmd_get_dispatch_stats(uint64_t *dispatches, uint64_t *denials);

// Must be called after cmd_init().
void cmd_show_register(void);

// Must be called after cmd_init().
void cmd_set_register(void);

// Must be called after cmd_init(). Registers the /db admin janitoring tree.
void cmd_db_register(void);

// Unregisters all commands and frees all per-bot prefix sets.
void cmd_exit(void);

#ifdef CMD_INTERNAL

#include "common.h"
#include "clam.h"
#include "colors.h"
#include "display.h"
#include "kv.h"
#include "alloc.h"
#include "pool.h"
#include "task.h"
#include "validate.h"
#include "version.h"

// What cmd_reply_usage() writes ahead of a usage string.
#define CMD_USAGE_PREFIX "usage: "

// Upper bound on the number of definitions cmd_unregister_path() will
// remove in one call. A subtree larger than this is a registration bug,
// not a legitimate case, so the unregister refuses rather than growing.
#define CMD_UNREG_MAX_SUBTREE 64

// Deepest registration path the audit walker will reconstruct. The
// tree is three levels today (`show irc servers`); the cap only bounds
// the walk against a corrupted parent chain.
#define CMD_PATH_MAX_DEPTH 8

struct cmd_def
{
  char        module[CMD_MODULE_SZ];       // providing module name
  char        name[CMD_NAME_SZ];
  char        abbrev[CMD_NAME_SZ];         // abbreviation (may be empty)
  const char *usage;                       // single-line syntax (static)
  const char *description;                 // single-line description (static)
  const char *help_long;                   // multi-line verbose help (static, may be NULL)
  char        group[NAMESPACE_GROUP_SZ];   // required group
  uint16_t    level;                       // minimum group level
  cmd_scope_t scope;                       // public/private visibility
  cmd_cb_t    cb;
  cmd_help_extender_t help_ext;            // context-sensitive help (may be NULL)
  void       *data;                        // opaque callback data
  method_type_t methods;                   // bitmask of method types visible on
  const cmd_arg_desc_t *arg_desc;          // argument descriptors (NULL = none)
  uint8_t     arg_count;                   // number of entries in arg_desc
  const char *const *kind_filter;          // NULL-terminated method-kind array; NULL = every bot
  const cmd_nl_t *nl;                      // NL hint (static, caller-owned) or NULL
  const cmd_feat_t *feat;                  // opted-in features (static, caller-owned) or NULL
  const void *owner_pc;                    // cmd_register() call site; identifies the owning object
  cmd_def_t  *parent;                      // parent command (NULL for root)
  cmd_def_t  *children;                    // first child (subcommand)
  cmd_def_t  *sibling;                     // next sibling in parent's child list
  cmd_def_t  *next;                        // next in global list
};

typedef struct cmd_set
{
  const bot_inst_t  *inst;
  char               prefix[CMD_PREFIX_SZ];
  struct cmd_set    *next;
} cmd_set_t;

// Heap-allocated, freed after use.
typedef struct
{
  cmd_cb_t       cb;
  void          *cb_data;
  bot_inst_t    *bot;
  method_msg_t   msg;                        // copy of the message
  char           args[METHOD_TEXT_SZ];        // parsed arguments
  char           username[NAMESPACE_USER_SZ];   // authenticated username
  const char    *usage;                         // usage string (static, not copied)
  const cmd_arg_desc_t *arg_desc;               // argument descriptors (NULL = none)
  uint8_t        arg_count;                     // number of arg descriptors
  char           name[CMD_NAME_SZ];             // for the quiescence offender line
  const cmd_feat_t *feat;                       // declared features (plugin-owned) or NULL
  char           arg_bufs[CMD_MAX_ARGS][CMD_ARG_SZ]; // token storage
} cmd_task_data_t;

// One node per command handler currently executing, spliced onto the
// in-flight list by the dispatcher that runs it. The node lives in the
// CALLER'S STACK FRAME: allocation-free, cannot fail, and cannot
// overflow the way a fixed slot table would — a full table's only
// honest answer is "proceed uncounted", which is the defect itself.
// The frame outlives the call by construction.
typedef struct cmd_inflight
{
  cmd_cb_t             cb;                 // the handler running
  char                 name[CMD_NAME_SZ];  // for the offender line
  struct cmd_inflight *next;
} cmd_inflight_t;

// Bracket one handler invocation. `leave` must run on every path out,
// including the one where argument parsing refused.
static void cmd_inflight_enter(cmd_inflight_t *node, cmd_cb_t cb,
    const char *name);
static void cmd_inflight_leave(cmd_inflight_t *node);

// Reply-sink registry node. Singly linked; the list stays short (one
// live sink per in-flight captured command) so linear lookup is fine.
typedef struct cmd_sink
{
  uint64_t         id;
  cmd_sink_fn_t    fn;
  void            *data;
  struct cmd_sink *next;
} cmd_sink_t;

static cmd_def_t       *cmd_list         = NULL;
static uint32_t         cmd_def_count    = 0;
static cmd_set_t       *cmd_sets         = NULL;
static pthread_mutex_t  cmd_mutex;
static bool             cmd_ready        = false;

// Sinks get their own mutex: delivery happens per output line on hot
// reply paths and must not contend with registration traffic under
// cmd_mutex. Guards the list and the id counter; sink callbacks are
// invoked under it (see cmd_sink_register's contract in the public
// section above).
static cmd_sink_t      *cmd_sinks        = NULL;
static uint64_t         cmd_sink_next_id = 1;
static pthread_mutex_t  cmd_sink_mutex;

// The in-flight list gets its own mutex for the same reason the sinks
// do, only harder: a handler replies, and cmd_reply -> method_send ->
// clam() must never run under a lock (core/AGENTS.md). Enter and leave
// hold this for a pointer splice and nothing else; the callback itself
// runs with it released.
static cmd_inflight_t  *cmd_inflight_list    = NULL;
static pthread_mutex_t  cmd_inflight_mutex;

static cmd_set_t       *cmd_set_freelist     = NULL;
static uint32_t         cmd_set_free_count   = 0;

// Atomic, no lock needed.
static uint64_t         cmd_stat_dispatches  = 0;
static uint64_t         cmd_stat_denials     = 0;

#endif // CMD_INTERNAL

#endif // BM_CMD_H
