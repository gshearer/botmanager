// claude.h -- Claude Code bridge (misc plugin, registers /claude)
//
// Exposes a single user command, /claude [--context <name>] <prompt>,
// gated to the owner identity. Spawns the `claude` CLI via the core
// proc.c primitive, captures stdout, and replies on the originating
// method (IRC channel, DM, or botmanctl socket).
//
// A context is a project the CLI can run in: a directory plus the
// settings under plugin.claude.<context>.*. `default` always exists;
// plugin.claude.contexts names the others.
//
// Every prompt is preceded by the reply contract
// (plugin.claude.contract_path), which is true of the bridge and goes to
// every context, and then by the context's own brief
// (plugin.claude.<context>.preamble_path). The default brief is what has
// the CLI call `scripts/botman-restart.sh` when a daemon restart is
// required; the plugin takes no part in that decision.
//
// Concurrency: one session per context at a time; a second caller for the
// same context gets a busy reply. Different contexts run side by side.
//
// This header is private. The plugin interacts with the core
// exclusively through cmd / kv / method / proc / task interfaces.

#ifndef BM_PLUGIN_MISC_CLAUDE_H
#define BM_PLUGIN_MISC_CLAUDE_H

#ifdef CLAUDE_INTERNAL

#include "alloc.h"
#include "clam.h"
#include "cmd.h"
#include "common.h"
#include "kv.h"
#include "method.h"
#include "plugin.h"
#include "proc.h"
#include "task.h"
#include "userns.h"

#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/types.h>
#include <time.h>

// Log tag used by every clam() call in this plugin.
#define CLAUDE_CTX "claude"

// The context that always exists, the size of a context name with its
// NUL, and how many contexts can be listed and hold a session at once.
#define CLAUDE_CONTEXT_DEFAULT  "default"
#define CLAUDE_CONTEXT_NAME_SZ  32
#define CLAUDE_SLOT_MAX         8

// Maximum assembled-prompt length passed to the CLI argv: two preamble
// files of CLAUDE_PREAMBLE_MAX and one METHOD_TEXT_SZ line. Exceeding
// this truncates and logs a warning.
#define CLAUDE_PROMPT_SZ 20480

// Maximum preamble-file size read from disk. Anything beyond this
// is truncated with a CLAM_WARN at load time.
#define CLAUDE_PREAMBLE_MAX 8192

// Retry schedule length for post-restart delivery. Must equal the
// compile-time length of CLAUDE_DELIVERY_RETRY_DELAYS in claude.c.
#define CLAUDE_DELIVERY_MAX_ATTEMPTS 4

// Heap-allocated context passed to claude_pending_deliver through
// task_add_deferred. Carries only the attempt index; all other
// delivery state lives in KV so it survives the restart.
typedef struct
{
  int attempt;                      // 0-based index into the delays table
} claude_pending_retry_ctx_t;

// Wait rig passed through proc_spec_t.user so the calling thread
// can block on the proc.c waiter thread posting completion.
typedef struct
{
  pthread_mutex_t *m;
  pthread_cond_t  *c;
  bool             done;
  int              status;          // WEXITSTATUS when !signalled; signum otherwise
  int              signalled;
  const char      *buf;             // aliases proc_handle capture (valid until proc_free)
  size_t           len;
} claude_wait_t;

// One context's session. An empty `context` is a free slot.
typedef struct
{
  char   context[CLAUDE_CONTEXT_NAME_SZ];
  time_t started;
} claude_slot_t;

// One launch's settings, copied out of KV so a `set kv` mid-session cannot
// move a string a running session still points at.
typedef struct
{
  char    cli_path[256];
  char    model[128];            // "" omits --model
  char    effort[32];            // "" omits --effort
  char    cwd[512];
  char    preamble_path[256];
  char    contract_path[256];
  char    bctl_path[PATH_MAX];   // absolute
  int64_t yolo;
  int64_t timeout;
  int64_t cap;
} claude_settings_t;

// A parsed /claude command line.
typedef struct
{
  char        context[CLAUDE_CONTEXT_NAME_SZ];
  char        model[128];
  char        effort[32];
  bool        have_model;
  bool        have_effort;
  const char *prompt;   // into the caller's line: the first byte past the flags
  const char *error;    // static text, or NULL
} claude_args_t;

static void claude_contexts_changed(const char *key, void *data);

// Global keys: they describe the daemon's host. Read per invocation.
static const plugin_kv_entry_t claude_kv_schema[] = {
  { "plugin.claude.cli_path", KV_STR, "claude",
    "The claude CLI executable (PATH lookup if unqualified). A context"
    " may name its own in plugin.claude.<context>.cli_path.",
    NULL },
  { "plugin.claude.botmanctl_path", KV_STR, "tools/botmanctl",
    "The botmanctl binary, exported to a session as BOTMAN_CTL. A"
    " relative path resolves against the daemon's own directory.",
    NULL },
  { "plugin.claude.contract_path", KV_STR, "../prompts/claude_contract.txt",
    "The reply contract placed ahead of every prompt, in every context."
    " A relative path resolves against the daemon's own directory."
    " Empty sends none.",
    NULL },
  { "plugin.claude.stdout_cap_bytes", KV_INT32, "65536",
    "Most bytes of a session's output posted back", NULL },
  { "plugin.claude.contexts", KV_STR, "",
    "Comma-separated names of the contexts beyond 'default', which"
    " always exists. Naming one here registers its keys under"
    " plugin.claude.<name>.*; set this before setting those.",
    claude_contexts_changed },

  { "plugin.claude.pending_ttl_sec", KV_INT32, "600",
    "Seconds a stashed post-restart reply remains valid. On plugin"
    " start, stashed replies older than this are dropped with a"
    " CLAM_WARN rather than delivered.",
    NULL },

  // Runtime state (written by scripts/botman-restart.sh, cleared
  // by delivery / TTL).

  { "plugin.claude.pending.network", KV_STR, "",
    "Stashed method instance name (e.g. 'drow') for post-restart"
    " delivery. Empty when no reply is pending.",
    NULL },
  { "plugin.claude.pending.target", KV_STR, "",
    "Stashed delivery target (channel or nick) for a pending post-"
    "restart reply. Empty when no reply is pending.",
    NULL },
  { "plugin.claude.pending.text_path", KV_STR, "",
    "Path to the file holding the stashed post-restart reply body."
    " The helper writes to `.botman-claude-pending-reply` in the"
    " project root by default. File contents are read on delivery"
    " and the file is unlinked after success.",
    NULL },
  { "plugin.claude.pending.ts", KV_INT64, "0",
    "Unix seconds the pending reply was stashed. Zero means no reply"
    " is pending. Compared against plugin.claude.pending_ttl_sec on"
    " plugin start to drop stale stashes.",
    NULL },
};

// Per-context keys, registered as plugin.claude.<context>.<suffix>.
static const plugin_kv_entry_t claude_ctx_schema[] = {
  { "cwd", KV_STR, "",
    "The project directory a session of this context runs in. Required:"
    " a context with no cwd refuses to start.",
    NULL },
  { "preamble_path", KV_STR, "",
    "The project's own brief, placed after the reply contract and ahead"
    " of the prompt. A relative path resolves against cwd. Empty sends"
    " none.",
    NULL },
  { "model", KV_STR, "",
    "Model passed as --model. Empty omits the flag and the CLI uses its"
    " own default.",
    NULL },
  { "effort", KV_STR, "medium",
    "Reasoning effort passed as --effort (low, medium, high, xhigh,"
    " max). Empty omits the flag.",
    NULL },
  { "timeout_sec", KV_INT32, "1800",
    "Wall-clock limit for one session, in seconds (0 = none)", NULL },
  { "yolo", KV_INT32, "1",
    "Nonzero passes --dangerously-skip-permissions. Zero stalls on the"
    " first permission prompt, since nobody can answer one.",
    NULL },
  { "cli_path", KV_STR, "",
    "A program to run in place of plugin.claude.cli_path for this"
    " context. It gets the CLI's arguments and must behave as the CLI"
    " does: reply on stdout, exit status as the result.",
    NULL },
};

static const plugin_kv_group_t claude_kv_groups[] = {
  {
    .name         = "context",
    .description  = "A project /claude can run in",
    .key_prefix   = "plugin.claude.%s.",
    .prefix_args  = 1,
    .cmd_name     = "--context",
    .schema       = claude_ctx_schema,
    .schema_count = sizeof(claude_ctx_schema) / sizeof(claude_ctx_schema[0]),
  },
};

#endif // CLAUDE_INTERNAL

#endif // BM_PLUGIN_MISC_CLAUDE_H
