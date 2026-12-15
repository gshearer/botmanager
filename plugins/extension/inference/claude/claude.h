// claude.h -- Claude Code bridge (misc plugin, registers /claude)
//
// Exposes a single user command, /claude [--context <name>] <prompt>,
// gated to the owner identity. It starts the `claude` CLI and answers at
// once; what the CLI prints is posted to the method the command came from
// (IRC channel, DM, or botmanctl socket) when it ends.
//
// A session is a transient systemd user unit, botman-claude-<context>,
// running scripts/claude-session.sh. The daemon holds no pipe and no child:
// it learns the outcome from files under ~/.local/share/botmanager/claude/,
// which a periodic task watches while any session is live. So a crash, a
// restart or a plugin reload costs a session nothing, and the next start()
// picks it up from its record.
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
#include "namespace.h"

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

// Session files: "<$HOME>/<CLAUDE_STATE_REL>/<context>.<ext>".
#define CLAUDE_STATE_REL           ".local/share/botmanager/claude"
#define CLAUDE_PATH_SZ             512

#define CLAUDE_POLL_MS             2000
#define CLAUDE_START_GRACE_SEC     30    // unit up, runner not locked yet
#define CLAUDE_DELIVER_SETTLE_SEC  5     // method up, channels not joined yet
#define CLAUDE_SEND_TRIES          3     // refusals by a method that is up
#define CLAUDE_LAUNCH_TIMEOUT_SEC  20

// Exit status of a session whose runner died without writing one.
#define CLAUDE_RC_LOST             (-1)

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

typedef enum
{
  CLAUDE_SLOT_FREE = 0,
  CLAUDE_SLOT_STARTING,   // claimed by a command thread, not launched yet
  CLAUDE_SLOT_RUNNING,    // its unit is up; the poll task watches it
  CLAUDE_SLOT_DONE        // ended; its reply is waiting to be posted
} claude_slot_state_t;

// One context's session. The command thread owns a slot while it is
// STARTING and the poll task owns it from RUNNING on; every read and write
// of the table itself is under claude_lock.
typedef struct
{
  claude_slot_state_t state;
  char    context[CLAUDE_CONTEXT_NAME_SZ];
  char    method[METHOD_NAME_SZ];      // instance to reply through
  char    target[METHOD_CHANNEL_SZ];   // route, channel or nick; "" = nobody
  char    model[128];
  char    effort[32];
  time_t  started;
  time_t  finished;      // when the poll first saw it had ended
  time_t  avail_since;   // first tick the method was seen up; 0 = not yet
  int64_t timeout;
  int64_t daemon;        // pid of the daemon that launched it
  int     rc;            // exit status, or CLAUDE_RC_LOST
  uint8_t send_fails;    // sends refused while the method was up
  bool    route;         // target is a driver route: good for one daemon's life
  bool    settle;        // wait CLAUDE_DELIVER_SETTLE_SEC after the method is up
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
  char    runner_path[PATH_MAX]; // absolute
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

// Global keys: they describe the daemon's host. Read when needed.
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
  { "plugin.claude.runner_path", KV_STR, "../scripts/claude-session.sh",
    "The script a session's unit runs. A relative path resolves against"
    " the daemon's own directory.",
    NULL },
  { "plugin.claude.deliver_ttl_sec", KV_INT32, "600",
    "Seconds a finished session's reply waits for its channel to be"
    " reachable before it is dropped (0 = wait forever). The output"
    " stays on disk either way.",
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
