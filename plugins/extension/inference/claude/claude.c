// botmanager — MIT
// Claude Code bridge (misc plugin, registers /claude).

#define CLAUDE_INTERNAL
#include "claude.h"
#include "colors.h"
#include "display.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern char **environ;

// ------------------------------------------------------------------ //
// Forward declarations                                                //
// ------------------------------------------------------------------ //

static void  claude_cmd(const cmd_ctx_t *ctx);
static void  claude_show_cmd(const cmd_ctx_t *ctx);
static bool  claude_init(void);
static bool  claude_start(void);
static bool  claude_stop(void);
static void  claude_deinit(void);
static void  claude_pending_deliver(task_t *t);

// The post-restart delivery retry, which is this plugin's whole Class-B
// holding — a deferred task callback living in this mapping, re-armed by
// itself up to CLAUDE_DELIVERY_MAX_ATTEMPTS times over several minutes.
// Unloading with one pending leaves a task pointing into freed .text,
// which core's residual audit catches by refusing the unload after
// deinit() has already run: a zombie. claude_stop() takes it back.
//
// Atomic because the arming happens on a task worker and the sweep on
// the loader thread, and the two must not disagree about whether a task
// exists (OBS-32's rule: the flag is _Atomic
// at the declaration, and no reader changes).
static _Atomic task_handle_t                claude_deliver_task
                                                = TASK_HANDLE_NONE;
static claude_pending_retry_ctx_t *_Atomic  claude_deliver_ctx  = NULL;
static _Atomic bool                         claude_stopping     = false;

// Arm the next delivery attempt and publish its handle. Re-checks the
// stop latch after publishing: a claude_stop() that swept between the
// caller's check and this line would never see the task we just armed,
// so we take it back ourselves.
static void
claude_deliver_arm(uint32_t delay_ms, claude_pending_retry_ctx_t *r)
{
  task_handle_t h;

  claude_deliver_ctx  = r;
  claude_deliver_task = task_add_deferred("claude_deliver", TASK_ANY, 100,
      delay_ms, claude_pending_deliver, r);

  if(!claude_stopping)
    return;

  h = atomic_exchange(&claude_deliver_task, TASK_HANDLE_NONE);

  if(h != TASK_HANDLE_NONE && task_cancel(h))
  {
    claude_pending_retry_ctx_t *ctx = atomic_exchange(&claude_deliver_ctx,
        NULL);

    if(ctx != NULL)
      mem_free(ctx);
  }
}

static bool  claude_run_and_wait(const char *const *argv, const char *cwd,
                 const char *const *envp,
                 unsigned timeout_sec, size_t stdout_cap,
                 int *out_status, int *out_signalled,
                 char **out_buf, size_t *out_len);
static void  claude_on_exit(int status, int signalled,
                 const char *stdout_buf, size_t stdout_len, void *user);
static void  claude_reply_multi(method_inst_t *inst, const char *target,
                 const char *text);
static bool  claude_load_preamble(const char *cwd, const char *rel_path,
                 char *buf, size_t bufsz, size_t *out_len);
static void  claude_pending_clear(void);

// ------------------------------------------------------------------ //
// File-static state                                                   //
// ------------------------------------------------------------------ //

// Retry schedule (seconds) for post-restart delivery. Length MUST
// equal CLAUDE_DELIVERY_MAX_ATTEMPTS.
static const int CLAUDE_DELIVERY_RETRY_DELAYS[] = { 8, 20, 45, 90 };

// One entry per context with a session. Never held across clam(),
// cmd_reply() or method_send(): copy what is needed and let go.
static pthread_mutex_t claude_lock = PTHREAD_MUTEX_INITIALIZER;
static claude_slot_t   claude_slots[CLAUDE_SLOT_MAX];

// Set once start() has registered the contexts. Until then the list key's
// callback must do nothing: it also fires from inside kv_load(), where
// registering a key leaves its default dirty over the row already read.
static _Atomic bool    claude_started = false;

// Argument descriptor. CMD_ARG_REST satisfies the "required" check;
// the callback reads ctx->args directly so the full METHOD_TEXT_SZ
// payload is seen (CMD_ARG_REST's per-token copy caps at CMD_ARG_SZ).
static const cmd_arg_desc_t claude_cmd_args[] = {
  { "prompt", CMD_ARG_NONE,
    CMD_ARG_REQUIRED | CMD_ARG_REST, 0, NULL },
};

// ------------------------------------------------------------------ //
// Reply helper -- split on LF, translate markup, send each line       //
// ------------------------------------------------------------------ //
//
// The CLI cannot emit raw control bytes: asked for "\033[1m" or "\x02" it
// reproduces the *notation*, and those literal characters are what land in
// the channel. So the preamble advertises markup it can actually type --
// `**bold**` and `<red>...</red>` -- and color_markup_translate() rewrites
// it into the method-agnostic markers from colors.h. method_send() then
// resolves those to the driver's native codes, so one reply renders
// correctly on IRC and on the botmanctl console alike. The rewrite also
// drops any bare \x01 the CLI printed, so captured output cannot forge a
// marker. Both the live path and the post-restart stash come through here.

static void
claude_reply_multi(method_inst_t *inst, const char *target,
    const char *text)
{
  const char *p;

  if(inst == NULL || target == NULL || text == NULL)
    return;

  p = text;

  while(*p != '\0')
  {
    const char *nl  = strchr(p, '\n');
    size_t      len = (nl != NULL) ? (size_t)(nl - p) : strlen(p);

    if(len == 0)
      method_send(inst, target, " ");

    else
    {
      char   raw[METHOD_TEXT_SZ];
      char   marked[METHOD_TEXT_SZ];
      size_t copy = (len < sizeof(raw) - 1) ? len : sizeof(raw) - 1;

      memcpy(raw, p, copy);
      raw[copy] = '\0';

      // Never grows: every markup token is at least two bytes and
      // becomes exactly two, so an equal-sized destination suffices.
      color_markup_translate(marked, sizeof(marked), raw);

      method_send(inst, target, marked);
    }

    if(nl == NULL)
      break;

    p = nl + 1;
  }
}

// ------------------------------------------------------------------ //
// Preamble loader                                                     //
// ------------------------------------------------------------------ //

// Read the preamble file into buf (NUL-terminated), truncating if
// it exceeds bufsz - 1 and warning once. An empty rel_path, a
// missing file, or a zero-byte file is not an error: the caller
// proceeds with *out_len = 0 (no preamble).
//          successfully (possibly truncated); FAIL on non-empty
//          path with I/O errors.
static bool
claude_load_preamble(const char *cwd, const char *rel_path,
    char *buf, size_t bufsz, size_t *out_len)
{
  bool trunc;
  char path[512];
  size_t have;
  int fd;
  int n;
  size_t cap;
  *out_len = 0;
  if(bufsz > 0) buf[0] = '\0';

  if(rel_path == NULL || rel_path[0] == '\0')
    return(SUCCESS);


  // A truncated path names a different file, so refuse to open one.
  if(rel_path[0] == '/' || cwd == NULL || cwd[0] == '\0')
    n = snprintf(path, sizeof(path), "%s", rel_path);
  else
    n = snprintf(path, sizeof(path), "%s/%s", cwd, rel_path);

  if(n < 0 || (size_t)n >= sizeof(path))
  {
    clam(CLAM_WARN, "claude", "preamble path too long: %s", rel_path);
    return(FAIL);
  }

  fd = open(path, O_RDONLY | O_CLOEXEC);

  if(fd < 0)
  {
    clam(CLAM_WARN, CLAUDE_CTX,
        "preamble: cannot open '%s' (proceeding without preamble)",
        path);
    return(SUCCESS);
  }

  cap = (bufsz > 0) ? (bufsz - 1) : 0;
  have = 0;
  trunc = false;

  while(have < cap)
  {
    ssize_t n = read(fd, buf + have, cap - have);

    if(n < 0)
    {
      close(fd);
      clam(CLAM_WARN, CLAUDE_CTX, "preamble: read error on '%s'", path);
      buf[have] = '\0';
      *out_len  = have;
      return(FAIL);
    }

    if(n == 0)
      break;

    have += (size_t)n;
  }

  // Drain any trailing bytes we couldn't store; used to know whether
  // we truncated.
  if(have == cap)
  {
    char   drain[1024];
    ssize_t n;

    while((n = read(fd, drain, sizeof(drain))) > 0)
      trunc = true;
  }

  close(fd);

  buf[have] = '\0';
  *out_len  = have;

  if(trunc)
    clam(CLAM_WARN, CLAUDE_CTX,
        "preamble: '%s' exceeds %zu bytes; truncating", path, cap);

  return(SUCCESS);
}

// ------------------------------------------------------------------ //
// proc_spawn completion callback                                      //
// ------------------------------------------------------------------ //

// Fired exactly once from the waiter thread in core/proc.c after the
// child has exited and the reader has drained stdout. Copies results
// under the wait mutex and wakes the caller.
// status:     WEXITSTATUS when !signalled, else signal number
// signalled:  non-zero if the child was terminated by a signal
// stdout_buf: aliases the proc_handle's capture buffer (valid until proc_free)
static void
claude_on_exit(int status, int signalled,
    const char *stdout_buf, size_t stdout_len, void *user)
{
  claude_wait_t *w = user;

  pthread_mutex_lock(w->m);
  w->status    = status;
  w->signalled = signalled;
  w->buf       = stdout_buf;
  w->len       = stdout_len;
  w->done      = true;
  pthread_cond_broadcast(w->c);
  pthread_mutex_unlock(w->m);
}

// ------------------------------------------------------------------ //
// Subprocess wait helper                                              //
// ------------------------------------------------------------------ //

// Spawn a subprocess via proc_spawn, block the calling thread until
// on_exit posts, then hand back exit status + a heap copy of the
// captured stdout.
//
// On SUCCESS: *out_status, *out_signalled, *out_buf (NUL-terminated,
// owned by the caller, freed via mem_free), and *out_len are set;
// *out_buf is "" (not NULL) when the child produced no output.
// On FAIL: proc_spawn failed; output pointers are NOT touched.
//
//          proc_spawn itself failed.
static bool
claude_run_and_wait(const char *const *argv, const char *cwd,
    const char *const *envp,
    unsigned timeout_sec, size_t stdout_cap,
    int *out_status, int *out_signalled,
    char **out_buf, size_t *out_len)
{
  char *copy;
  size_t len;
  pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
  pthread_cond_t  c = PTHREAD_COND_INITIALIZER;
  claude_wait_t   w = {
    .m         = &m,
    .c         = &c,
    .done      = false,
    .status    = 0,
    .signalled = 0,
    .buf       = NULL,
    .len       = 0,
  };

  proc_spec_t spec = {
    .argv        = argv,
    .cwd         = cwd,
    .envp        = envp,
    .stdout_cap  = stdout_cap,
    .timeout_sec = timeout_sec,
    .on_exit     = claude_on_exit,
    .user        = &w,
  };

  proc_handle_t *h = proc_spawn(&spec);

  if(h == NULL)
  {
    pthread_mutex_destroy(&m);
    pthread_cond_destroy(&c);
    return(FAIL);
  }

  pthread_mutex_lock(&m);
  while(!w.done)
    pthread_cond_wait(&c, &m);
  pthread_mutex_unlock(&m);

  *out_status    = w.status;
  *out_signalled = w.signalled;

  len = w.len;
  copy = mem_alloc(CLAUDE_CTX, "subproc-out", len + 1);

  if(len > 0 && w.buf != NULL)
    memcpy(copy, w.buf, len);

  copy[len] = '\0';

  *out_buf = copy;
  *out_len = len;

  proc_free(h);

  pthread_mutex_destroy(&m);
  pthread_cond_destroy(&c);

  return(SUCCESS);
}

// ------------------------------------------------------------------ //
// Pending-reply KV helpers (cross-restart delivery)                   //
// ------------------------------------------------------------------ //

static void
claude_pending_clear(void)
{
  // Snapshot the path BEFORE we clear it so we can unlink the file.
  char path[512] = { 0 };
  const char *s  = kv_get_str("plugin.claude.pending.text_path");

  if(s != NULL)
    snprintf(path, sizeof(path), "%s", s);

  kv_set_int("plugin.claude.pending.ts", 0);
  kv_set("plugin.claude.pending.text_path", "");
  kv_set("plugin.claude.pending.target",    "");
  kv_set("plugin.claude.pending.network",   "");

  if(path[0] != '\0' && unlink(path) != 0)
    clam(CLAM_DEBUG, CLAUDE_CTX,
        "pending: unlink '%s' failed (harmless if already gone)",
        path);
}

// Deferred-task callback: attempt one post-restart delivery and
// either clear the stash on success or reschedule at the next
// CLAUDE_DELIVERY_RETRY_DELAYS slot. The retry context is freed
// Slurp the pending-reply file into a freshly-allocated buffer.
// Returns true on success (sets *out_text + *out_len, caller must
// mem_free *out_text), false on any failure (missing, unreadable, empty).
static bool
claude_pending_read_file(const char *path, char **out_text, size_t *out_len)
{
  int fd;
  char   *text;
  char   *chunk;
  size_t  cap  = 4096;
  size_t  have = 0;
  bool    ok = false;

  *out_text = NULL;
  *out_len  = 0;

  if(path == NULL || path[0] == '\0')
    return(false);

  fd = open(path, O_RDONLY | O_CLOEXEC);

  if(fd < 0)
    return(false);

  text = mem_alloc(CLAUDE_CTX, "pending-text", cap);

  for(;;)
  {
    ssize_t n;

    if(have + 1 >= cap)
    {
      size_t ncap = cap * 2;

      chunk = mem_alloc(CLAUDE_CTX, "pending-text", ncap);

      memcpy(chunk, text, have);
      mem_free(text);
      text = chunk;
      cap  = ncap;
    }

    n = read(fd, text + have, cap - 1 - have);

    if(n < 0)
      break;

    if(n == 0)
    {
      ok = true;
      break;
    }

    have += (size_t)n;
  }

  close(fd);

  if(ok && have > 0)
  {
    text[have] = '\0';
    *out_text  = text;
    *out_len   = have;
    return(true);
  }

  mem_free(text);
  return(false);
}

// Reschedule the next delivery attempt, or give up and clear the stash.
// Sets t->state = TASK_ENDED and frees r on the give-up path.
static void
claude_pending_send_chunks(task_t *t, claude_pending_retry_ctx_t *r,
    const char *target)
{
  int next = r->attempt + 1;
  int delay_sec;

  if(next >= CLAUDE_DELIVERY_MAX_ATTEMPTS)
  {
    clam(CLAM_WARN, CLAUDE_CTX,
        "deliver-failed: giving up on pending delivery to %s after"
        " %d attempts",
        target[0] != '\0' ? target : "<unset>",
        CLAUDE_DELIVERY_MAX_ATTEMPTS);

    claude_pending_clear();
    mem_free(r);
    t->state = TASK_ENDED;
    return;
  }

  delay_sec = CLAUDE_DELIVERY_RETRY_DELAYS[next];

  clam(CLAM_DEBUG, CLAUDE_CTX,
      "deliver-retry: attempt %d failed, rescheduling in %ds",
      r->attempt, delay_sec);

  r->attempt = next;
  claude_deliver_arm((uint32_t)delay_sec * 1000U, r);

  t->state = TASK_ENDED;
}

// Triggered as a deferred task. Decides: deliver now, retry later, or give
// up. Must set t->state = TASK_ENDED and free r on every terminal path.
static void
claude_pending_deliver(task_t *t)
{
  claude_pending_retry_ctx_t *r = t->data;
  char network[METHOD_SENDER_SZ];
  char target[METHOD_CHANNEL_SZ];
  char path[512];
  char *text = NULL;
  size_t text_len = 0;
  method_inst_t *inst;
  const char *s;
  int64_t ts;
  int64_t ttl;
  int64_t now;
  bool file_ok;

  ts = kv_get_int("plugin.claude.pending.ts");

  if(ts == 0)
  {
    clam(CLAM_DEBUG, CLAUDE_CTX,
        "deliver: pending vanished before attempt %d", r->attempt);
    mem_free(r);
    t->state = TASK_ENDED;
    return;
  }

  ttl = kv_get_int("plugin.claude.pending_ttl_sec");

  if(ttl <= 0)
    ttl = 600;

  now = (int64_t)time(NULL);

  if(now - ts > ttl)
  {
    clam(CLAM_WARN, CLAUDE_CTX,
        "deliver-stale: dropping pending reply (%lds old, ttl=%lds)",
        (long)(now - ts), (long)ttl);
    claude_pending_clear();
    mem_free(r);
    t->state = TASK_ENDED;
    return;
  }

  // Snapshot the three keys into locals so the send reads one
  // consistent set: an operator /set kv between two reads would
  // otherwise deliver half of the previous pending reply.
  network[0] = '\0';
  target[0]  = '\0';
  path[0]    = '\0';

  s = kv_get_str("plugin.claude.pending.network");
  if(s != NULL) snprintf(network, sizeof(network), "%s", s);

  s = kv_get_str("plugin.claude.pending.target");
  if(s != NULL) snprintf(target, sizeof(target), "%s", s);

  s = kv_get_str("plugin.claude.pending.text_path");
  if(s != NULL) snprintf(path, sizeof(path), "%s", s);

  inst = (network[0] != '\0') ? method_find(network) : NULL;

  file_ok = claude_pending_read_file(path, &text, &text_len);

  if(file_ok && inst != NULL && target[0] != '\0' && text_len > 0)
  {
    claude_reply_multi(inst, target, text);
    clam(CLAM_INFO, CLAUDE_CTX,
        "deliver: delivered %zu bytes to %s post-restart (attempt %d)",
        text_len, target, r->attempt);
    claude_pending_clear();
    method_release(inst);
    mem_free(text);
    mem_free(r);
    t->state = TASK_ENDED;
    return;
  }

  method_release(inst);

  if(text != NULL)
    mem_free(text);

  if(!file_ok)
  {
    clam(CLAM_WARN, CLAUDE_CTX,
        "deliver-failed: reply file '%s' unreadable or empty; clearing",
        path[0] != '\0' ? path : "<unset>");
    claude_pending_clear();
    mem_free(r);
    t->state = TASK_ENDED;
    return;
  }

  // File readable but method/target not ready yet → retry with backoff.
  claude_pending_send_chunks(t, r, target);
}

// ------------------------------------------------------------------ //
// Contexts                                                            //
// ------------------------------------------------------------------ //

// A name is a lowercase word that can sit in a KV key and a unit name,
// and is not something plugin.claude.* already means.
static bool
claude_context_name_ok(const char *s)
{
  static const char *const reserved[] = {
    "pending", "contexts", "cli_path", "botmanctl_path", "contract_path",
    "runner_path", "stdout_cap_bytes", "deliver_ttl_sec",
    "pending_ttl_sec", "cwd", "preamble_path", "model", "effort",
    "timeout_sec", "yolo", NULL,
  };
  size_t n = strlen(s);

  if(n == 0 || n >= CLAUDE_CONTEXT_NAME_SZ || s[0] < 'a' || s[0] > 'z')
    return(false);

  for(size_t i = 0; i < n; i++)
    if(!((s[i] >= 'a' && s[i] <= 'z') || (s[i] >= '0' && s[i] <= '9')
        || s[i] == '_' || s[i] == '-'))
      return(false);

  for(size_t i = 0; reserved[i] != NULL; i++)
    if(strcmp(s, reserved[i]) == 0)
      return(false);

  return(true);
}

// "default", then every valid name in plugin.claude.contexts, once each.
// Returns how many were written (at least 1, at most `max`).
static uint32_t
claude_context_list(char names[][CLAUDE_CONTEXT_NAME_SZ], uint32_t max)
{
  char        list[KV_STR_SZ];
  const char *v = kv_get_str("plugin.claude.contexts");
  char       *save;
  uint32_t    n = 0;

  strlcpy(names[n++], CLAUDE_CONTEXT_DEFAULT, CLAUDE_CONTEXT_NAME_SZ);
  strlcpy(list, v != NULL ? v : "", sizeof list);

  for(char *tok = strtok_r(list, ", \t", &save); tok != NULL && n < max;
      tok = strtok_r(NULL, ", \t", &save))
  {
    bool seen = false;

    if(!claude_context_name_ok(tok))
      continue;

    for(uint32_t i = 0; i < n; i++)
      if(strcmp(names[i], tok) == 0)
        seen = true;

    if(!seen)
      strlcpy(names[n++], tok, CLAUDE_CONTEXT_NAME_SZ);
  }

  return(n);
}

static bool
claude_context_known(const char *name)
{
  char     names[CLAUDE_SLOT_MAX][CLAUDE_CONTEXT_NAME_SZ];
  uint32_t n = claude_context_list(names, CLAUDE_SLOT_MAX);

  for(uint32_t i = 0; i < n; i++)
    if(strcmp(names[i], name) == 0)
      return(true);

  return(false);
}

// Register the keys of every listed context. Repeating it is quiet, so the
// list key's callback may call it on any change.
static void
claude_contexts_register(void)
{
  char        names[CLAUDE_SLOT_MAX][CLAUDE_CONTEXT_NAME_SZ];
  char        list[KV_STR_SZ];
  const char *v;
  char       *save;
  uint32_t    n = claude_context_list(names, CLAUDE_SLOT_MAX);

  for(uint32_t i = 0; i < n; i++)
    plugin_kv_group_register(&claude_kv_groups[0], names[i]);

  v = kv_get_str("plugin.claude.contexts");
  strlcpy(list, v != NULL ? v : "", sizeof list);

  for(char *tok = strtok_r(list, ", \t", &save); tok != NULL;
      tok = strtok_r(NULL, ", \t", &save))
    if(!claude_context_name_ok(tok))
      clam(CLAM_WARN, CLAUDE_CTX,
          "contexts: '%s' is not a usable context name; ignored", tok);
}

static void
claude_contexts_changed(const char *key, void *data)
{
  (void)key;
  (void)data;

  if(!claude_started)
    return;

  claude_contexts_register();
}

// ------------------------------------------------------------------ //
// Settings                                                            //
// ------------------------------------------------------------------ //

// One per-context string key. A key that is not registered reads as "".
static void
claude_ctx_str(const char *context, const char *suffix, char *dst,
    size_t cap)
{
  char        key[KV_KEY_SZ];
  const char *v;

  snprintf(key, sizeof key, "plugin.claude.%s.%s", context, suffix);
  v = kv_get_str(key);
  strlcpy(dst, v != NULL ? v : "", cap);
}

static int64_t
claude_ctx_int(const char *context, const char *suffix)
{
  char key[KV_KEY_SZ];

  snprintf(key, sizeof key, "plugin.claude.%s.%s", context, suffix);
  return(kv_get_int(key));
}

static void
claude_load_settings(const char *context, claude_settings_t *s)
{
  const char *v;

  claude_ctx_str(context, "cwd",           s->cwd,      sizeof s->cwd);
  claude_ctx_str(context, "preamble_path", s->preamble_path,
      sizeof s->preamble_path);
  claude_ctx_str(context, "model",         s->model,    sizeof s->model);
  claude_ctx_str(context, "effort",        s->effort,   sizeof s->effort);
  claude_ctx_str(context, "cli_path",      s->cli_path, sizeof s->cli_path);

  s->yolo    = claude_ctx_int(context, "yolo");
  s->timeout = claude_ctx_int(context, "timeout_sec");
  s->cap     = kv_get_int("plugin.claude.stdout_cap_bytes");

  if(s->timeout < 0) s->timeout = 0;
  if(s->cap     < 0) s->cap     = 0;

  if(s->cli_path[0] == '\0')
  {
    v = kv_get_str("plugin.claude.cli_path");
    strlcpy(s->cli_path, v != NULL ? v : "", sizeof s->cli_path);
  }

  v = kv_get_str("plugin.claude.contract_path");
  strlcpy(s->contract_path, v != NULL ? v : "", sizeof s->contract_path);

  // The session runs in its own cwd, so it must be handed a path that does
  // not depend on ours.
  v = kv_get_str("plugin.claude.botmanctl_path");

  if(v == NULL)
    v = "";

  if(realpath(v, s->bctl_path) == NULL)
  {
    clam(CLAM_WARN, CLAUDE_CTX, "botmanctl_path '%s': %s", v,
        strerror(errno));
    strlcpy(s->bctl_path, v, sizeof s->bctl_path);
  }
}

// "claude" for the default context and "claude[<name>]" for any other:
// the label on every status line.
static void
claude_tag(const char *context, char *dst, size_t cap)
{
  if(strcmp(context, CLAUDE_CONTEXT_DEFAULT) == 0)
    strlcpy(dst, "claude", cap);
  else
    snprintf(dst, cap, "claude[%s]", context);
}

// ------------------------------------------------------------------ //
// Session slots                                                       //
// ------------------------------------------------------------------ //

// Take the context's slot. NULL when the context already has a session
// (*elapsed says for how long) or when every slot is taken (*elapsed -1).
static claude_slot_t *
claude_slot_claim(const char *context, time_t *elapsed)
{
  claude_slot_t *found = NULL;
  claude_slot_t *spare = NULL;
  time_t         now   = time(NULL);

  pthread_mutex_lock(&claude_lock);

  for(uint32_t i = 0; i < CLAUDE_SLOT_MAX; i++)
  {
    if(strcmp(claude_slots[i].context, context) == 0)
      found = &claude_slots[i];
    else if(spare == NULL && claude_slots[i].context[0] == '\0')
      spare = &claude_slots[i];
  }

  if(found != NULL)
  {
    *elapsed = now - found->started;
    spare    = NULL;
  }
  else if(spare != NULL)
  {
    strlcpy(spare->context, context, sizeof spare->context);
    spare->started = now;
  }
  else
    *elapsed = -1;

  pthread_mutex_unlock(&claude_lock);
  return(spare);
}

static void
claude_slot_release(claude_slot_t *slot)
{
  pthread_mutex_lock(&claude_lock);
  memset(slot, 0, sizeof *slot);
  pthread_mutex_unlock(&claude_lock);
}

// ------------------------------------------------------------------ //
// --model / --effort reference lists (for /show claude)               //
// ------------------------------------------------------------------ //

// Non-exhaustive reference for operators picking --model; the claude
// CLI itself is authoritative on what a given install actually accepts.
static const char *const claude_known_models[] = {
  "claude-opus-5",
  "claude-sonnet-5",
  "claude-haiku-4-5",
  "claude-fable-5",
  "claude-opus-4-8",
  "claude-sonnet-4-6",
  NULL,
};

// Valid --effort values, per the claude CLI (see plugin.claude.effort).
static const char *const claude_known_efforts[] = {
  "low", "medium", "high", "xhigh", "max", NULL,
};

// ------------------------------------------------------------------ //
// /claude command                                                     //
// ------------------------------------------------------------------ //

// Build child environment: inherit ours, append BOTMAN_* vars. Returns a
// heap envp the caller must mem_free.
static char **
claude_build_envp(const claude_settings_t *s, const char *context,
    const char *network, const char *target,
    char *env_method, size_t env_method_sz,
    char *env_target, size_t env_target_sz,
    char *env_bctl, size_t env_bctl_sz,
    char *env_ctx, size_t env_ctx_sz)
{
  size_t env_n;
  char **envp;

  snprintf(env_method, env_method_sz, "BOTMAN_REPLY_METHOD=%s",
      network != NULL ? network : "");
  snprintf(env_target, env_target_sz, "BOTMAN_REPLY_TARGET=%s",
      target  != NULL ? target  : "");

  snprintf(env_bctl, env_bctl_sz, "BOTMAN_CTL=%s", s->bctl_path);
  snprintf(env_ctx, env_ctx_sz, "BOTMAN_CLAUDE_CONTEXT=%s", context);

  env_n = 0;

  while(environ[env_n] != NULL)
    env_n++;

  envp = mem_alloc(CLAUDE_CTX, "envp", (env_n + 5) * sizeof(*envp));

  for(size_t i = 0; i < env_n; i++)
    envp[i] = environ[i];

  envp[env_n]     = env_method;
  envp[env_n + 1] = env_target;
  envp[env_n + 2] = env_bctl;
  envp[env_n + 3] = env_ctx;
  envp[env_n + 4] = NULL;

  return(envp);
}

// Route the captured subprocess output back to the caller. Returns without
// sending when a restart stashed the reply for post-restart delivery --
// which only a `default` session can do, so only its reply is held back.
static void
claude_route_reply(const cmd_ctx_t *ctx, const char *context,
    method_inst_t *inst, const char *target, int status, int signalled,
    const char *buf, size_t buflen, time_t session_t0)
{
  char    tag[CLAUDE_CONTEXT_NAME_SZ + 16];
  char    err[sizeof tag + 64];
  int64_t pending_ts = kv_get_int("plugin.claude.pending.ts");

  claude_tag(context, tag, sizeof tag);

  if(pending_ts >= (int64_t)session_t0
      && strcmp(context, CLAUDE_CONTEXT_DEFAULT) == 0)
  {
    clam(CLAM_INFO, CLAUDE_CTX,
        "restart in progress (pending.ts=%lld); suppressing live reply",
        (long long)pending_ts);
    return;
  }

  if(signalled)
  {
    snprintf(err, sizeof(err), "%s: killed by signal %d", tag, status);
    cmd_reply(ctx, err);
    clam(CLAM_WARN, CLAUDE_CTX,
        "%s: killed by signal %d (captured %zu bytes)", tag, status, buflen);
    return;
  }

  if(status != 0)
  {
    snprintf(err, sizeof(err), "%s: exit %d%s",
        tag, status, buflen > 0 ? " (output follows)" : "");
    cmd_reply(ctx, err);

    if(buflen > 0)
      claude_reply_multi(inst, target, buf);

    clam(CLAM_WARN, CLAUDE_CTX,
        "%s: exit %d (captured %zu bytes)", tag, status, buflen);
    return;
  }

  if(buflen == 0)
  {
    snprintf(err, sizeof(err), "%s: (no output)", tag);
    cmd_reply(ctx, err);
    clam(CLAM_INFO, CLAUDE_CTX, "%s: no output captured", tag);
    return;
  }

  claude_reply_multi(inst, target, buf);
  clam(CLAM_INFO, CLAUDE_CTX,
      "%s: reply sent (%zu bytes) to %s", tag, buflen, target);
}

// Contract, then the context's brief, then the user's words.
static void
claude_assemble_prompt(const claude_settings_t *s, const char *user_prompt,
    char *prompt, size_t prompt_sz, size_t *contract_len, size_t *brief_len)
{
  char contract[CLAUDE_PREAMBLE_MAX];
  char brief[CLAUDE_PREAMBLE_MAX];
  int  written;

  claude_load_preamble(NULL, s->contract_path, contract, sizeof contract,
      contract_len);
  claude_load_preamble(s->cwd, s->preamble_path, brief, sizeof brief,
      brief_len);

  written = snprintf(prompt, prompt_sz, "%s%s%s%s%s",
      contract, *contract_len > 0 ? "\n" : "",
      brief,    *brief_len    > 0 ? "\n" : "",
      user_prompt);

  if(written < 0 || (size_t)written >= prompt_sz)
    clam(CLAM_WARN, CLAUDE_CTX,
        "prompt: assembled prompt exceeds %zu bytes; truncated",
        prompt_sz - 1);
}

// Build argv for the claude CLI. argv[] must have at least 10 slots.
static void
claude_build_argv(const claude_settings_t *s, const char *prompt,
    const char **argv)
{
  int a = 0;

  argv[a++] = s->cli_path;
  argv[a++] = "-p";
  argv[a++] = prompt;

  if(s->yolo != 0)
    argv[a++] = "--dangerously-skip-permissions";

  if(s->model[0] != '\0')
  {
    argv[a++] = "--model";
    argv[a++] = s->model;
  }

  if(s->effort[0] != '\0')
  {
    argv[a++] = "--effort";
    argv[a++] = s->effort;
  }

  argv[a]   = NULL;
}

// One "--flag value" pair at the cursor. NULL when `p` does not open with
// `flag` as a whole word; otherwise the cursor past the value.
static const char *
claude_take_flag(const char *p, const char *flag, char *dst, size_t cap,
    const char **error)
{
  size_t flen = strlen(flag);
  size_t vlen;
  size_t copy;

  if(strncmp(p, flag, flen) != 0
      || (p[flen] != ' ' && p[flen] != '\t' && p[flen] != '\0'))
    return(NULL);

  p   += flen;
  p   += strspn(p, " \t");
  vlen = strcspn(p, " \t");

  // An over-long value is cut, and then fails as an unknown name.
  if(vlen == 0)
    *error = "claude: --context, --model and --effort each need a value";
  else
  {
    copy = vlen < cap ? vlen : cap - 1;
    memcpy(dst, p, copy);
    dst[copy] = '\0';
  }

  return(p + vlen);
}

// Flags lead; the prompt is everything after them, untouched. A flag is
// recognised by position and nowhere else, so a prompt may talk about
// --model freely, and a bare "--" lets one begin with it.
static void
claude_parse_args(const char *args, claude_args_t *out)
{
  const char *p = args;
  const char *next;

  memset(out, 0, sizeof *out);
  strlcpy(out->context, CLAUDE_CONTEXT_DEFAULT, sizeof out->context);

  while(out->error == NULL)
  {
    p += strspn(p, " \t");

    if((next = claude_take_flag(p, "--context", out->context,
        sizeof out->context, &out->error)) != NULL)
      p = next;

    else if((next = claude_take_flag(p, "--model", out->model,
        sizeof out->model, &out->error)) != NULL)
    {
      p = next;
      out->have_model = true;
    }

    else if((next = claude_take_flag(p, "--effort", out->effort,
        sizeof out->effort, &out->error)) != NULL)
    {
      p = next;
      out->have_effort = true;
    }

    else
      break;
  }

  if(strncmp(p, "--", 2) == 0
      && (p[2] == ' ' || p[2] == '\t' || p[2] == '\0'))
    p += 2 + strspn(p + 2, " \t");

  out->prompt = p;
}

// ------------------------------------------------------------------ //
// /show claude                                                        //
// ------------------------------------------------------------------ //

#define CLAUDE_SHOW_LINE_SZ  640
#define CLAUDE_SHOW_CELL_SZ  256

// Column widths. cwd is last and takes what is left of DISPLAY_COLS.
#define CLAUDE_W_LEAD     2
#define CLAUDE_W_CONTEXT  9
#define CLAUDE_W_STATE    13
#define CLAUDE_W_MODEL    17
#define CLAUDE_W_EFFORT   7
#define CLAUDE_W_TIMEOUT  7

// One fixed-width cell plus the grid's separator. The cell arrives already
// coloured: markers count no columns, so padding sees through them.
static void
claude_show_cell(char *line, size_t cap, const char *text, int width,
    bool right)
{
  char cell[CLAUDE_SHOW_CELL_SZ];

  strlcpy(cell, text, sizeof cell);

  if(right)
    display_align_right(cell, sizeof cell, width);
  else
    display_align_left(cell, sizeof cell, width);

  display_cat(line, cap, cell);
  display_cat(line, cap, "  ");
}

static void
claude_show_head(const cmd_ctx_t *ctx)
{
  char line[CLAUDE_SHOW_LINE_SZ];

  // Indent first, emphasis second: cmd_reply_table_head reads the margin
  // off the head, and a leading colour marker would hide it.
  snprintf(line, sizeof line, "%*s" CLR_BOLD, CLAUDE_W_LEAD, "");

  claude_show_cell(line, sizeof line, "context", CLAUDE_W_CONTEXT, false);
  claude_show_cell(line, sizeof line, "state",   CLAUDE_W_STATE,   false);
  claude_show_cell(line, sizeof line, "model",   CLAUDE_W_MODEL,   false);
  claude_show_cell(line, sizeof line, "effort",  CLAUDE_W_EFFORT,  false);
  claude_show_cell(line, sizeof line, "timeout", CLAUDE_W_TIMEOUT, true);
  display_cat(line, sizeof line, "cwd" CLR_RESET);
  cmd_reply_table_head(ctx, line);
}

// One context. `started` is when its session began, or 0 when it has none.
static void
claude_show_row(const cmd_ctx_t *ctx, const char *context, time_t started)
{
  static const char dash[] = CLR_GRAY "—" CLR_RESET;

  char    line[CLAUDE_SHOW_LINE_SZ];
  char    cell[CLAUDE_SHOW_CELL_SZ];
  char    val[CLAUDE_SHOW_CELL_SZ];
  int64_t timeout;
  int     left;

  snprintf(line, sizeof line, "%s ",
      started != 0 ? CLR_GREEN "▸" CLR_RESET : " ");

  snprintf(cell, sizeof cell, CLR_CYAN "%s" CLR_RESET, context);
  claude_show_cell(line, sizeof line, cell, CLAUDE_W_CONTEXT, false);

  if(started != 0)
    snprintf(cell, sizeof cell, "running %lds",
        (long)(time(NULL) - started));
  else
    strlcpy(cell, "idle", sizeof cell);

  claude_show_cell(line, sizeof line, cell, CLAUDE_W_STATE, false);

  claude_ctx_str(context, "model", val, sizeof val);
  claude_show_cell(line, sizeof line, val[0] != '\0' ? val : dash,
      CLAUDE_W_MODEL, false);

  claude_ctx_str(context, "effort", val, sizeof val);
  claude_show_cell(line, sizeof line, val[0] != '\0' ? val : dash,
      CLAUDE_W_EFFORT, false);

  timeout = claude_ctx_int(context, "timeout_sec");

  if(timeout > 0)
    snprintf(cell, sizeof cell, "%llds", (long long)timeout);
  else
    strlcpy(cell, dash, sizeof cell);

  claude_show_cell(line, sizeof line, cell, CLAUDE_W_TIMEOUT, true);

  // One column off the budget for the ellipsis, which display_fit does not
  // count against `cols`.
  left = DISPLAY_COLS - (int)display_vis_len(line) - 1;

  claude_ctx_str(context, "cwd", val, sizeof val);
  display_fit(val, left > 1 ? left : 1, cell, sizeof cell, "…");
  display_cat(line, sizeof line, cell[0] != '\0' ? cell : dash);
  cmd_reply(ctx, line);
}

// "<label>: a, b, c<tail>"
static void
claude_show_list(const cmd_ctx_t *ctx, const char *label,
    const char *const *items, const char *tail)
{
  char line[CLAUDE_SHOW_LINE_SZ];

  snprintf(line, sizeof line, CLR_BOLD "%s:" CLR_RESET " ", label);

  for(size_t i = 0; items[i] != NULL; i++)
  {
    if(i > 0)
      display_cat(line, sizeof line, ", ");

    display_cat(line, sizeof line, items[i]);
  }

  display_cat(line, sizeof line, tail);
  cmd_reply(ctx, line);
}

static void
claude_show_cmd(const cmd_ctx_t *ctx)
{
  char          names[CLAUDE_SLOT_MAX][CLAUDE_CONTEXT_NAME_SZ];
  claude_slot_t slots[CLAUDE_SLOT_MAX];
  uint32_t      n = claude_context_list(names, CLAUDE_SLOT_MAX);

  pthread_mutex_lock(&claude_lock);
  memcpy(slots, claude_slots, sizeof slots);
  pthread_mutex_unlock(&claude_lock);

  cmd_reply(ctx, CLR_BOLD "claude" CLR_RESET
      "  ·  one session per context"
      "  ·  flags: --context --model --effort");
  claude_show_head(ctx);

  for(uint32_t i = 0; i < n; i++)
  {
    char   context[CLAUDE_CONTEXT_NAME_SZ];
    time_t started = 0;

    strlcpy(context, names[i], sizeof context);

    for(uint32_t j = 0; j < CLAUDE_SLOT_MAX; j++)
      if(strcmp(slots[j].context, context) == 0)
        started = slots[j].started;

    claude_show_row(ctx, context, started);
  }

  cmd_reply(ctx, CLR_BOLD "settings:" CLR_RESET
      " show kv plugin.claude.<context>");
  claude_show_list(ctx, "models", claude_known_models,
      "  (a reference; the CLI decides)");
  claude_show_list(ctx, "efforts", claude_known_efforts, "");
}

// ------------------------------------------------------------------ //
// /claude                                                             //
// ------------------------------------------------------------------ //

// "unknown context 'x' (known: default, dochat)"
static void
claude_reply_unknown(const cmd_ctx_t *ctx, const char *context)
{
  char     names[CLAUDE_SLOT_MAX][CLAUDE_CONTEXT_NAME_SZ];
  char     line[(CLAUDE_SLOT_MAX + 1) * (CLAUDE_CONTEXT_NAME_SZ + 2) + 64];
  uint32_t n = claude_context_list(names, CLAUDE_SLOT_MAX);

  snprintf(line, sizeof line, "claude: unknown context '%s' (known: ",
      context);

  for(uint32_t i = 0; i < n; i++)
  {
    if(i > 0)
      display_cat(line, sizeof line, ", ");

    display_cat(line, sizeof line, names[i]);
  }

  display_cat(line, sizeof line, ")");
  cmd_reply(ctx, line);
}

static void
claude_cmd(const cmd_ctx_t *ctx)
{
  claude_args_t     a;
  claude_settings_t s;
  claude_slot_t    *slot;
  struct stat       st;
  char              prompt[CLAUDE_PROMPT_SZ];
  char              tag[CLAUDE_CONTEXT_NAME_SZ + 16];
  char              line[sizeof s.cwd + 160];
  char              env_method[METHOD_SENDER_SZ  + 32];
  char              env_target[METHOD_CHANNEL_SZ + 32];
  char              env_bctl[PATH_MAX + 16];
  char              env_ctx[CLAUDE_CONTEXT_NAME_SZ + 32];
  const char       *argv[10];
  const char       *network;
  const char       *target;
  char            **envp;
  char             *buf = NULL;
  size_t            buflen = 0;
  size_t            contract_len = 0;
  size_t            brief_len = 0;
  time_t            elapsed = 0;
  time_t            session_t0;
  int               status = 0;
  int               signalled = 0;
  bool              spawn_rc;

  // The commands exist from init(), the contexts only from start().
  if(!claude_started)
  {
    cmd_reply(ctx, "claude: still starting, try again");
    return;
  }

  claude_parse_args(ctx->args != NULL ? ctx->args : "", &a);

  if(a.error != NULL)
  {
    cmd_reply(ctx, a.error);
    return;
  }

  if(a.prompt[0] == '\0')
  {
    cmd_reply(ctx, "claude: empty prompt");
    return;
  }

  if(!claude_context_known(a.context))
  {
    claude_reply_unknown(ctx, a.context);
    return;
  }

  claude_tag(a.context, tag, sizeof tag);
  claude_load_settings(a.context, &s);

  // For this call only; the keys are left as they are.
  if(a.have_model)
    strlcpy(s.model, a.model, sizeof s.model);

  if(a.have_effort)
    strlcpy(s.effort, a.effort, sizeof s.effort);

  if(stat(s.cwd, &st) != 0 || !S_ISDIR(st.st_mode))
  {
    snprintf(line, sizeof line,
        "%s: cwd '%s' is not a directory (set kv plugin.claude.%s.cwd)",
        tag, s.cwd, a.context);
    cmd_reply(ctx, line);
    return;
  }

  slot = claude_slot_claim(a.context, &elapsed);

  if(slot == NULL)
  {
    if(elapsed >= 0)
      snprintf(line, sizeof line, "%s: busy (%lds elapsed)", tag,
          (long)elapsed);
    else
      strlcpy(line, "claude: every session slot is in use", sizeof line);

    cmd_reply(ctx, line);
    return;
  }

  session_t0 = time(NULL);

  claude_assemble_prompt(&s, a.prompt, prompt, sizeof prompt,
      &contract_len, &brief_len);

  network = method_inst_name(ctx->msg->inst);
  target  = ctx->msg->channel[0] != '\0'
      ? ctx->msg->channel : ctx->msg->sender;

  envp = claude_build_envp(&s, a.context, network, target,
      env_method, sizeof env_method,
      env_target, sizeof env_target,
      env_bctl,   sizeof env_bctl,
      env_ctx,    sizeof env_ctx);

  claude_build_argv(&s, prompt, argv);

  clam(CLAM_INFO, CLAUDE_CTX,
      "spawn[%s]: %s -p <prompt=%zu bytes, contract=%zu, brief=%zu>"
      "%s%s%s%s%s for %s@%s",
      a.context, s.cli_path, strlen(prompt), contract_len, brief_len,
      s.model[0]  != '\0' ? " --model "  : "", s.model,
      s.effort[0] != '\0' ? " --effort " : "", s.effort,
      s.yolo != 0 ? " --dangerously-skip-permissions" : "",
      target, network != NULL ? network : "<unknown>");

  spawn_rc = claude_run_and_wait(argv, s.cwd, (const char *const *)envp,
      (unsigned)s.timeout, (size_t)s.cap,
      &status, &signalled, &buf, &buflen);

  mem_free(envp);

  if(spawn_rc == FAIL)
  {
    clam(CLAM_WARN, CLAUDE_CTX, "%s: proc_spawn failed", tag);
    snprintf(line, sizeof line, "%s: spawn failed", tag);
    cmd_reply(ctx, line);
    goto release;
  }

  // Trim trailing newlines/CRs; the multi-line sender preserves internal
  // structure.
  while(buflen > 0 && (buf[buflen - 1] == '\n' || buf[buflen - 1] == '\r'))
    buf[--buflen] = '\0';

  claude_route_reply(ctx, a.context, ctx->msg->inst, target,
      status, signalled, buf, buflen, session_t0);

release:
  if(buf != NULL)
    mem_free(buf);

  claude_slot_release(slot);
}

// ------------------------------------------------------------------ //
// Plugin lifecycle                                                    //
// ------------------------------------------------------------------ //

static const cmd_decl_t cmd_decl = {
  .module      = CLAUDE_CTX,
  .name        = CLAUDE_CTX,
  .usage       = "claude [--context <name>] [--model <name>]"
                 " [--effort <level>] <prompt>",
  .description = "Run Claude Code on the project with a prompt and reply with"
                 " its output",
  .help_long   =
      "Run the claude command-line tool in a project with <prompt> and reply with\n"
      "what it prints, on the channel, DM or console it came from. Owner only.\n"
      "Each context runs one session at a time; a second caller for the same\n"
      "context is told it is busy and for how long. Different contexts run side\n"
      "by side.\n"
      "\n"
      "  claude <prompt>                run in the default context\n"
      "  claude --context <name> ...    run in another project\n"
      "  claude --model <name> ...      another model, for this call only\n"
      "  claude --effort <level> ...    another effort, for this call only\n"
      "  show claude                    contexts, their settings and sessions\n"
      "\n"
      "Flags come first, in any order. The prompt starts at the first word that\n"
      "is not one, and a bare -- ends the flags for a prompt that begins with one.\n"
      "\n"
      "A context is a project: plugin.claude.<name>.cwd and the settings beside\n"
      "it. default always exists; plugin.claude.contexts names the others.\n"
      "\n"
      "Every prompt is preceded by the reply contract\n"
      "(plugin.claude.contract_path) and by the context's own brief\n"
      "(plugin.claude.<name>.preamble_path). When work in the default context\n"
      "needs the daemon restarted, the brief has the tool rebuild, save its\n"
      "reply and restart; the reply is delivered once the bot is back.\n"
      "\n"
      "Examples:\n"
      "  claude summarize what changed in the last commit\n"
      "  claude --effort high why does the weather command time out\n"
      "  claude --context dochat --model fable is dnb2 in the sync list\n"
      "  show claude",
  .group       = USERNS_GROUP_OWNER,
  .level       = USERNS_OWNER_LEVEL,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = claude_cmd,
  .arg_desc    = claude_cmd_args,
  .arg_count   = sizeof(claude_cmd_args) / sizeof(claude_cmd_args[0]),
};

static const cmd_decl_t show_cmd_decl = {
  .module      = CLAUDE_CTX,
  .name        = CLAUDE_CTX,
  .usage       = "show claude",
  .description = "Contexts, their settings and running sessions",
  .group       = USERNS_GROUP_OWNER,
  .level       = USERNS_OWNER_LEVEL,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = claude_show_cmd,
  .parent_path = "show",
};

static bool
claude_init(void)
{
  int64_t ts;
  if(cmd_register(&cmd_decl) != SUCCESS)
    return(FAIL);

  if(cmd_register(&show_cmd_decl) != SUCCESS)
  {
    cmd_unregister_path(CLAUDE_CTX);
    return(FAIL);
  }

  ts = kv_get_int("plugin.claude.pending.ts");

  if(ts > 0)
  {
    int64_t age;
    int64_t ttl = kv_get_int("plugin.claude.pending_ttl_sec");

    if(ttl <= 0)
      ttl = 600;

    age = (int64_t)time(NULL) - ts;

    if(age > ttl)
    {
      clam(CLAM_WARN, CLAUDE_CTX,
          "deliver-stale: dropping pending reply (%lds old, ttl=%lds)",
          (long)age, (long)ttl);
      claude_pending_clear();
    }

    else
    {
      claude_pending_retry_ctx_t *r = mem_alloc(CLAUDE_CTX, "retry",
          sizeof(*r));
      int delay_sec;

      r->attempt = 0;

      delay_sec = CLAUDE_DELIVERY_RETRY_DELAYS[0];

      clam(CLAM_INFO, CLAUDE_CTX,
          "deliver: pending found (%lds old); first attempt in %ds",
          (long)age, delay_sec);

      claude_deliver_arm((uint32_t)delay_sec * 1000U, r);
    }
  }

  clam(CLAM_INFO, CLAUDE_CTX, "claude plugin initialized");
  return(SUCCESS);
}

// Here rather than in init(): on a cold boot the list key has not been read
// back from the database until every plugin has been through init().
static bool
claude_start(void)
{
  claude_contexts_register();
  claude_started = true;
  return(SUCCESS);
}

// One holding, one sweep. task_cancel returns true only when the task
// was dequeued without ever running, which is exactly when its context
// is ours to free — a false means the callback has it and frees its own.
// The loop runs again because a retry that slipped past the latch can
// arm one more, and claude_deliver_arm's own re-check makes that the
// last one.
static bool
claude_stop(void)
{
  task_handle_t h;

  claude_stopping = true;

  while((h = atomic_exchange(&claude_deliver_task, TASK_HANDLE_NONE))
      != TASK_HANDLE_NONE)
  {
    claude_pending_retry_ctx_t *ctx = atomic_exchange(&claude_deliver_ctx,
        NULL);

    if(task_cancel(h) && ctx != NULL)
      mem_free(ctx);
  }

  return(SUCCESS);
}

static void
claude_deinit(void)
{
  cmd_unregister_path(CLAUDE_CTX);
  clam(CLAM_INFO, CLAUDE_CTX, "claude plugin deinitialized");
}

// ------------------------------------------------------------------ //
// Plugin descriptor                                                   //
// ------------------------------------------------------------------ //

const plugin_desc_t bm_plugin_desc = {
  .api_version     = PLUGIN_API_VERSION,
  .name            = "claude",
  .version         = "1.2",
  .type            = PLUGIN_MISC,
  .kind            = "claude",
  .provides        = { { .name = "misc_claude" } },
  .provides_count  = 1,
  .requires        = {
    { .name = "core_kv"   },
    { .name = "core_task" },
  },
  .requires_count  = 2,
  .kv_schema       = claude_kv_schema,
  .kv_schema_count = sizeof(claude_kv_schema) / sizeof(claude_kv_schema[0]),
  .init            = claude_init,
  .start           = claude_start,
  .stop            = claude_stop,
  .deinit          = claude_deinit,
  .ext             = NULL,
  .kv_groups       = claude_kv_groups,
  .kv_groups_count = sizeof(claude_kv_groups) / sizeof(claude_kv_groups[0]),
};
