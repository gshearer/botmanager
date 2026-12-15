// botmanager — MIT
// Claude Code bridge (misc plugin, registers /claude).

#define CLAUDE_INTERNAL
#include "claude.h"
#include "colors.h"
#include "display.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

// ------------------------------------------------------------------ //
// Forward declarations                                                //
// ------------------------------------------------------------------ //

static void  claude_cmd(const cmd_ctx_t *ctx);
static void  claude_show_cmd(const cmd_ctx_t *ctx);
static bool  claude_init(void);
static bool  claude_start(void);
static bool  claude_stop(void);
static void  claude_deinit(void);
static void  claude_poll_cb(task_t *t);

static bool  claude_run_and_wait(const char *const *argv, const char *cwd,
                 const char *const *envp,
                 unsigned timeout_sec, size_t stdout_cap,
                 int *out_status, int *out_signalled,
                 char **out_buf, size_t *out_len);
static void  claude_on_exit(int status, int signalled,
                 const char *stdout_buf, size_t stdout_len, void *user);
static bool  claude_reply_multi(method_inst_t *inst, const char *target,
                 const char *text, const char *lead);
static bool  claude_reply_send(const claude_slot_t *s, method_inst_t *inst);
static void  claude_slot_retire(claude_slot_t *s);
static void  claude_first_line(const char *text, const char *context,
                 char *dst, size_t cap);
static bool  claude_load_preamble(const char *cwd, const char *rel_path,
                 char *buf, size_t bufsz, size_t *out_len);

// ------------------------------------------------------------------ //
// File-static state                                                   //
// ------------------------------------------------------------------ //

// One entry per context with a session. Never held across clam(),
// cmd_reply(), method_send() or file I/O: copy what is needed and let go.
// Arming and cancelling the poll task is the one thing done under it, so
// the handle and the table cannot disagree.
static pthread_mutex_t claude_lock = PTHREAD_MUTEX_INITIALIZER;
static claude_slot_t   claude_slots[CLAUDE_SLOT_MAX];
static task_handle_t   claude_poll_task = TASK_HANDLE_NONE;

// Sized so "<dir>/<context>.<ext>" always fits a CLAUDE_PATH_SZ buffer.
// Set by start(), and empty when there is nowhere to keep a session.
static char            claude_state_dir[CLAUDE_PATH_SZ
                                        - CLAUDE_CONTEXT_NAME_SZ - 16];

// Latched by stop(): the poll must not be armed again.
static _Atomic bool    claude_stopping = false;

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
// the channel. So the contract advertises it can actually type --
// `**bold**` and `<red>...</red>` -- and color_markup_translate() rewrites
// it into the method-agnostic markers from colors.h. method_send() then
// resolves those to the driver's native codes, so one reply renders
// correctly on IRC and on the botmanctl console alike. The rewrite also
// drops any bare \x01 the CLI printed, so captured output cannot forge a
// marker. `lead` goes ahead of the first line, added after that rewrite
// because the rewrite would strip its colour.
//
// FAIL means the first line was refused and nothing went out.

static bool
claude_reply_multi(method_inst_t *inst, const char *target,
    const char *text, const char *lead)
{
  const char *p     = text;
  bool        first = true;

  while(*p != '\0')
  {
    const char *nl  = strchr(p, '\n');
    size_t      len = (nl != NULL) ? (size_t)(nl - p) : strlen(p);
    char        raw[METHOD_TEXT_SZ];
    char        marked[METHOD_TEXT_SZ];
    char        line[METHOD_TEXT_SZ + 64];
    bool        rc;

    if(len > sizeof raw - 1)
      len = sizeof raw - 1;

    memcpy(raw, p, len);
    raw[len] = '\0';

    // Never grows: every markup token is at least two bytes and
    // becomes exactly two, so an equal-sized destination suffices.
    color_markup_translate(marked, sizeof marked, raw);

    strlcpy(line, first ? lead : "", sizeof line);
    strlcat(line, marked, sizeof line);

    rc = method_send(inst, target, line[0] != '\0' ? line : " ");

    if(first && rc == FAIL)
      return(FAIL);

    if(nl == NULL)
      break;

    first = false;
    p     = nl + 1;
  }

  return(SUCCESS);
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

// Resolve a path key against the daemon's directory. One that does not
// resolve is passed on as written, with a WARN.
static void
claude_abs_path(const char *key, char dst[PATH_MAX])
{
  const char *v = kv_get_str(key);

  if(v == NULL)
    v = "";

  if(realpath(v, dst) != NULL)
    return;

  clam(CLAM_WARN, CLAUDE_CTX, "%s '%s': %s", key, v, strerror(errno));
  strlcpy(dst, v, PATH_MAX);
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

  // The session runs in its own cwd, so both must be absolute.
  claude_abs_path("plugin.claude.botmanctl_path", s->bctl_path);
  claude_abs_path("plugin.claude.runner_path",    s->runner_path);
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
// Session files                                                       //
// ------------------------------------------------------------------ //
//
// The daemon writes <context>.session and <context>.prompt before launch;
// the runner writes .lock, .out and .rc. What a session is doing is read
// off them: .rc, it ended; no .rc and .lock held, it is running; no .rc and
// .lock free, the runner was killed outright.

// "<state>/<context>.<ext>"
static void
claude_state_path(const char *context, const char *ext, char *dst,
    size_t cap)
{
  snprintf(dst, cap, "%s/%s.%s", claude_state_dir, context, ext);
}

// Resolve and create the state directory, one segment at a time below
// $HOME. FAIL leaves claude_state_dir empty and /claude says so.
static bool
claude_state_init(void)
{
  const char *home = getenv("HOME");
  int         n    = -1;

  if(home != NULL && home[0] == '/')
    n = snprintf(claude_state_dir, sizeof claude_state_dir, "%s/%s", home,
        CLAUDE_STATE_REL);

  if(n < 0 || (size_t)n >= sizeof claude_state_dir)
  {
    clam(CLAM_WARN, CLAUDE_CTX, "state: HOME is not usable; no sessions");
    claude_state_dir[0] = '\0';
    return(FAIL);
  }

  for(char *p = claude_state_dir + strlen(home) + 1;;)
  {
    char *slash = strchr(p, '/');

    if(slash != NULL)
      *slash = '\0';

    if(mkdir(claude_state_dir, 0700) != 0 && errno != EEXIST)
    {
      clam(CLAM_WARN, CLAUDE_CTX, "state: mkdir '%s': %s",
          claude_state_dir, strerror(errno));
      claude_state_dir[0] = '\0';
      return(FAIL);
    }

    if(slash == NULL)
      break;

    *slash = '/';
    p      = slash + 1;
  }

  return(SUCCESS);
}

// Replace a file's contents, through to the disk: the record has to survive
// whatever kills us next.
static bool
claude_file_write(const char *path, const char *buf, size_t len)
{
  size_t done = 0;
  bool   ok;
  int    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);

  if(fd < 0)
    return(FAIL);

  while(done < len)
  {
    ssize_t n = write(fd, buf + done, len - done);

    if(n < 0 && errno == EINTR)
      continue;

    if(n < 0)
      break;

    done += (size_t)n;
  }

  ok = (done == len && fsync(fd) == 0);

  if(close(fd) != 0)
    ok = false;

  return(ok ? SUCCESS : FAIL);
}

// Read up to `limit` bytes of a file into a fresh NUL-terminated buffer.
// true when the file was opened and read, however little it held: the
// caller then owns *out_text (mem_free). false leaves *out_text NULL.
static bool
claude_file_read(const char *path, size_t limit, char **out_text,
    size_t *out_len)
{
  char   *text;
  size_t  cap  = 4096;
  size_t  have = 0;
  bool    ok   = false;
  int     fd;

  *out_text = NULL;
  *out_len  = 0;

  fd = open(path, O_RDONLY | O_CLOEXEC);

  if(fd < 0)
    return(false);

  text = mem_alloc(CLAUDE_CTX, "file-text", cap);

  while(!ok)
  {
    size_t  want = limit - have;
    ssize_t n;

    // Stopping at the limit is a success: the caller asked for no more.
    if(want == 0)
    {
      ok = true;
      break;
    }

    if(have + 1 >= cap)
    {
      size_t  ncap  = cap * 2;
      char   *chunk = mem_alloc(CLAUDE_CTX, "file-text", ncap);

      memcpy(chunk, text, have);
      mem_free(text);
      text = chunk;
      cap  = ncap;
    }

    if(want > cap - 1 - have)
      want = cap - 1 - have;

    n = read(fd, text + have, want);

    if(n < 0 && errno == EINTR)
      continue;

    if(n < 0)
      break;

    if(n == 0)
      ok = true;
    else
      have += (size_t)n;
  }

  close(fd);

  if(!ok)
  {
    mem_free(text);
    return(false);
  }

  text[have] = '\0';
  *out_text  = text;
  *out_len   = have;
  return(true);
}

// Written before launch and removed at retirement. key=value lines so a
// person can read one; an unknown key is ignored.
static bool
claude_record_write(const claude_slot_t *s)
{
  char path[CLAUDE_PATH_SZ];
  char tmp[CLAUDE_PATH_SZ + 8];
  char body[1024];
  int  n;

  claude_state_path(s->context, "session", path, sizeof path);
  snprintf(tmp, sizeof tmp, "%s.tmp", path);

  n = snprintf(body, sizeof body,
      "context=%s\nmethod=%s\ntarget=%s\nroute=%d\ndaemon=%lld\n"
      "started=%lld\ntimeout=%lld\nmodel=%s\neffort=%s\n",
      s->context, s->method, s->target, s->route ? 1 : 0,
      (long long)s->daemon, (long long)s->started, (long long)s->timeout,
      s->model, s->effort);

  if(n < 0 || (size_t)n >= sizeof body
      || claude_file_write(tmp, body, (size_t)n) != SUCCESS)
    return(FAIL);

  if(rename(tmp, path) != 0)
  {
    unlink(tmp);
    return(FAIL);
  }

  return(SUCCESS);
}

// The trust boundary for a record: true only when every field the poll and
// the delivery rely on is there. `stem` is the file's name without its
// suffix, which the record must agree with.
static bool
claude_record_read(const char *path, const char *stem, claude_slot_t *s)
{
  char   *text;
  char   *save;
  size_t  len;

  memset(s, 0, sizeof *s);

  if(!claude_file_read(path, 1023, &text, &len))
    return(false);

  for(char *line = strtok_r(text, "\n", &save); line != NULL;
      line = strtok_r(NULL, "\n", &save))
  {
    char *val = strchr(line, '=');

    if(val == NULL)
      continue;

    *val++ = '\0';

    if(strcmp(line, "context") == 0)
      strlcpy(s->context, val, sizeof s->context);

    else if(strcmp(line, "method") == 0)
      strlcpy(s->method, val, sizeof s->method);

    else if(strcmp(line, "target") == 0)
      strlcpy(s->target, val, sizeof s->target);

    else if(strcmp(line, "model") == 0)
      strlcpy(s->model, val, sizeof s->model);

    else if(strcmp(line, "effort") == 0)
      strlcpy(s->effort, val, sizeof s->effort);

    else if(strcmp(line, "route") == 0)
      s->route = (strcmp(val, "1") == 0);

    else if(strcmp(line, "daemon") == 0)
      s->daemon = strtoll(val, NULL, 10);

    else if(strcmp(line, "started") == 0)
      s->started = (time_t)strtoll(val, NULL, 10);

    else if(strcmp(line, "timeout") == 0)
      s->timeout = strtoll(val, NULL, 10);
  }

  mem_free(text);

  return(claude_context_name_ok(s->context)
      && strcmp(s->context, stem) == 0
      && s->method[0] != '\0' && s->target[0] != '\0' && s->started > 0);
}

// The runner's exit status, once it has written one.
static bool
claude_rc_read(const char *context, int *rc)
{
  char    path[CLAUDE_PATH_SZ];
  char   *text;
  char   *end;
  size_t  len;
  long    v;
  bool    ok;

  claude_state_path(context, "rc", path, sizeof path);

  if(!claude_file_read(path, 15, &text, &len))
    return(false);

  v  = strtol(text, &end, 10);
  ok = (end != text && v >= 0 && v <= 255);

  if(ok)
    *rc = (int)v;

  mem_free(text);
  return(ok);
}

// Does the session's runner still hold its lock? *exists says whether
// there was a lock file to ask.
static bool
claude_runner_alive(const char *context, bool *exists)
{
  char path[CLAUDE_PATH_SZ];
  bool alive;
  int  fd;

  claude_state_path(context, "lock", path, sizeof path);

  fd      = open(path, O_RDONLY | O_CLOEXEC);
  *exists = (fd >= 0);

  if(fd < 0)
    return(false);

  alive = (flock(fd, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK);
  close(fd);          // gives the lock straight back if we were handed it
  return(alive);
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
    if(claude_slots[i].state == CLAUDE_SLOT_FREE)
    {
      if(spare == NULL)
        spare = &claude_slots[i];
    }

    else if(strcmp(claude_slots[i].context, context) == 0)
      found = &claude_slots[i];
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
    spare->state   = CLAUDE_SLOT_STARTING;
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
// Prompt and launch                                                   //
// ------------------------------------------------------------------ //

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

// The first line of what systemd-run had to say, as something printable.
// It may say nothing at all, in which case name where to look.
static void
claude_first_line(const char *text, const char *context, char *dst,
    size_t cap)
{
  size_t n = 0;

  while(*text != '\0' && *text != '\n')
  {
    if(text[0] == '\x1b' && text[1] == '[')
    {
      text += 2 + strcspn(text + 2, "m\n");

      if(*text == 'm')
        text++;
    }

    else
    {
      if((unsigned char)*text >= 0x20 && n + 1 < cap)
        dst[n++] = *text;

      text++;
    }
  }

  dst[n] = '\0';

  if(n == 0)
    snprintf(dst, cap, "the unit did not start (journalctl --user -u"
        " botman-claude-%s)", context);
}

// Start the session's unit. SUCCESS means systemd took it and exec'd the
// runner. On FAIL `why` says what systemd-run said, if it said anything.
static bool
claude_launch(const claude_slot_t *slot, const claude_settings_t *s,
    char *why, size_t why_cap)
{
  char        unit[CLAUDE_CONTEXT_NAME_SZ + 32];
  char        wd[sizeof s->cwd + 32];
  char        e_method[METHOD_NAME_SZ + 40];
  char        e_target[METHOD_CHANNEL_SZ + 40];
  char        e_ctl[PATH_MAX + 24];
  char        e_ctx[CLAUDE_CONTEXT_NAME_SZ + 40];
  char        base[CLAUDE_PATH_SZ];
  char        tmo[24];
  const char *argv[28];
  char       *out       = NULL;
  size_t      outlen    = 0;
  int         status    = 0;
  int         signalled = 0;
  int         a         = 0;

  snprintf(unit, sizeof unit, "--unit=botman-claude-%s", slot->context);
  snprintf(wd, sizeof wd, "--working-directory=%s", s->cwd);
  snprintf(e_method, sizeof e_method, "--setenv=BOTMAN_REPLY_METHOD=%s",
      slot->method);
  snprintf(e_target, sizeof e_target, "--setenv=BOTMAN_REPLY_TARGET=%s",
      slot->target);
  snprintf(e_ctl, sizeof e_ctl, "--setenv=BOTMAN_CTL=%s", s->bctl_path);
  snprintf(e_ctx, sizeof e_ctx, "--setenv=BOTMAN_CLAUDE_CONTEXT=%s",
      slot->context);
  snprintf(base, sizeof base, "%s/%s", claude_state_dir, slot->context);
  snprintf(tmo, sizeof tmo, "%lld", (long long)s->timeout);

  argv[a++] = "systemd-run";
  argv[a++] = "--user";
  argv[a++] = "--quiet";
  argv[a++] = "--collect";
  argv[a++] = unit;
  argv[a++] = "-p";
  argv[a++] = "Type=exec";
  argv[a++] = wd;
  argv[a++] = e_method;
  argv[a++] = e_target;
  argv[a++] = e_ctl;
  argv[a++] = e_ctx;
  argv[a++] = "--";
  argv[a++] = s->runner_path;
  argv[a++] = base;
  argv[a++] = tmo;
  argv[a++] = "--";
  argv[a++] = s->cli_path;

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

  argv[a] = NULL;

  if(claude_run_and_wait(argv, NULL, NULL, CLAUDE_LAUNCH_TIMEOUT_SEC, 4096,
      &status, &signalled, &out, &outlen) == FAIL)
  {
    strlcpy(why, "systemd-run could not be run", why_cap);
    return(FAIL);
  }

  if(signalled || status != 0)
  {
    claude_first_line(out, slot->context, why, why_cap);
    mem_free(out);
    return(FAIL);
  }

  mem_free(out);
  return(SUCCESS);
}

// ------------------------------------------------------------------ //
// Watching and delivering                                             //
// ------------------------------------------------------------------ //

// Caller holds claude_lock. True when a poll task is armed on return.
static bool
claude_poll_wake_locked(void)
{
  if(claude_stopping)
    return(false);

  if(claude_poll_task == TASK_HANDLE_NONE)
    claude_poll_task = task_add_periodic("claude_poll", TASK_ANY, 100,
        CLAUDE_POLL_MS, claude_poll_cb, NULL);

  return(claude_poll_task != TASK_HANDLE_NONE);
}

// RUNNING -> DONE once the runner has left a status, or has gone without one.
static void
claude_slot_probe(claude_slot_t *s, time_t now)
{
  bool exists;
  int  rc;

  if(!claude_rc_read(s->context, &rc))
  {
    if(claude_runner_alive(s->context, &exists))
      return;

    // The unit is up but the runner has not locked yet.
    if(!exists && now - s->started <= CLAUDE_START_GRACE_SEC)
      return;

    // The runner writes its status and then exits, so it may have done
    // both between the two reads above. Look once more before calling it
    // lost.
    if(!claude_rc_read(s->context, &rc))
      rc = CLAUDE_RC_LOST;
  }

  s->rc       = rc;
  s->finished = now;
  s->state    = CLAUDE_SLOT_DONE;
}

// DONE -> FREE once the reply is on its way, or cannot be sent.
static void
claude_slot_deliver(claude_slot_t *s, time_t now)
{
  method_inst_t *inst;
  int64_t        ttl  = kv_get_int("plugin.claude.deliver_ttl_sec");
  bool           sent = false;
  bool           up;

  // Asked through a route an earlier daemon issued: see claude_resume().
  if(s->target[0] == '\0')
  {
    clam(CLAM_WARN, CLAUDE_CTX,
        "session[%s]: asked from a control session of an earlier daemon;"
        " nobody to tell. The output is in %s/%s.out",
        s->context, claude_state_dir, s->context);
    claude_slot_retire(s);
    return;
  }

  inst = method_find(s->method);
  up   = (inst != NULL && method_get_state(inst) == METHOD_AVAILABLE);

  if(!up)
  {
    s->avail_since = 0;
    s->settle      = true;
  }
  else if(s->avail_since == 0)
    s->avail_since = now;

  if(up && (!s->settle || now - s->avail_since >= CLAUDE_DELIVER_SETTLE_SEC))
  {
    sent = (claude_reply_send(s, inst) == SUCCESS);

    if(!sent)
      s->send_fails++;
  }

  if(inst != NULL)
    method_release(inst);

  if(sent)
    claude_slot_retire(s);

  else if(s->send_fails >= CLAUDE_SEND_TRIES
      || (ttl > 0 && now - s->finished > ttl))
  {
    clam(CLAM_WARN, CLAUDE_CTX,
        "session[%s]: reply undelivered %llds after it ended (%u refused"
        " sends), dropped; the output is still in %s/%s.out",
        s->context, (long long)(now - s->finished),
        (unsigned)s->send_fails, claude_state_dir, s->context);
    claude_slot_retire(s);
  }
}

// One tick. The table is copied out, worked on with no lock held (file
// reads, sends, log lines), and the slots this task owns are written back.
// A slot that was FREE or STARTING in the copy belongs to a command thread
// and is left alone.
static void
claude_poll_cb(task_t *t)
{
  claude_slot_t snap[CLAUDE_SLOT_MAX];
  bool          mine[CLAUDE_SLOT_MAX];
  uint32_t      live = 0;
  time_t        now  = time(NULL);

  t->state = TASK_ENDED;

  if(claude_stopping)
    return;

  pthread_mutex_lock(&claude_lock);
  memcpy(snap, claude_slots, sizeof snap);
  pthread_mutex_unlock(&claude_lock);

  for(uint32_t i = 0; i < CLAUDE_SLOT_MAX; i++)
  {
    mine[i] = (snap[i].state == CLAUDE_SLOT_RUNNING
        || snap[i].state == CLAUDE_SLOT_DONE);

    if(snap[i].state == CLAUDE_SLOT_RUNNING)
      claude_slot_probe(&snap[i], now);

    if(snap[i].state == CLAUDE_SLOT_DONE)
      claude_slot_deliver(&snap[i], now);
  }

  pthread_mutex_lock(&claude_lock);

  for(uint32_t i = 0; i < CLAUDE_SLOT_MAX; i++)
  {
    if(mine[i])
      claude_slots[i] = snap[i];

    if(claude_slots[i].state != CLAUDE_SLOT_FREE)
      live++;
  }

  if(live == 0 && claude_poll_task != TASK_HANDLE_NONE)
  {
    task_cancel(claude_poll_task);
    claude_poll_task = TASK_HANDLE_NONE;
  }

  pthread_mutex_unlock(&claude_lock);
}

static void
claude_slot_retire(claude_slot_t *s)
{
  static const char *const exts[] = { "session", "rc", "lock" };

  char path[CLAUDE_PATH_SZ];

  for(size_t i = 0; i < sizeof exts / sizeof exts[0]; i++)
  {
    claude_state_path(s->context, exts[i], path, sizeof path);
    unlink(path);
  }

  memset(s, 0, sizeof *s);
}

// Post a finished session: a status line when it did not end cleanly, then
// what it printed. FAIL means nothing went out.
static bool
claude_reply_send(const claude_slot_t *s, method_inst_t *inst)
{
  char        tag[CLAUDE_CONTEXT_NAME_SZ + 16];
  char        head[sizeof tag + 128];
  char        lead[CLAUDE_CONTEXT_NAME_SZ + 16];
  char        path[CLAUDE_PATH_SZ];
  const char *tail;
  char       *text  = NULL;
  size_t      len   = 0;
  int64_t     limit = kv_get_int("plugin.claude.stdout_cap_bytes");
  bool        rc;

  claude_tag(s->context, tag, sizeof tag);
  claude_state_path(s->context, "out", path, sizeof path);

  if(claude_file_read(path, limit > 0 ? (size_t)limit : 0, &text, &len))
    while(len > 0 && (text[len - 1] == '\n' || text[len - 1] == '\r'))
      text[--len] = '\0';

  head[0] = '\0';
  lead[0] = '\0';
  tail    = len > 0 ? " (output follows)" : "";

  if(s->rc == CLAUDE_RC_LOST)
    snprintf(head, sizeof head,
        "%s: session lost — its runner is gone and left no exit status%s",
        tag, len > 0 ? " (partial output follows)" : "");

  else if(s->rc == 124)
    snprintf(head, sizeof head, "%s: timed out after %llds%s", tag,
        (long long)s->timeout, tail);

  else if(s->rc > 128)
    snprintf(head, sizeof head, "%s: killed by signal %d%s", tag,
        s->rc - 128, tail);

  else if(s->rc != 0)
    snprintf(head, sizeof head, "%s: exit %d%s", tag, s->rc, tail);

  else if(len == 0)
    snprintf(head, sizeof head, "%s: (no output)", tag);

  else if(strcmp(s->context, CLAUDE_CONTEXT_DEFAULT) != 0)
    snprintf(lead, sizeof lead, CLR_GRAY "[%s]" CLR_RESET " ", s->context);

  if(head[0] != '\0')
  {
    rc = method_send(inst, s->target, head);

    if(rc == SUCCESS && len > 0)
      claude_reply_multi(inst, s->target, text, "");
  }

  else
    rc = claude_reply_multi(inst, s->target, text, lead);

  if(text != NULL)
    mem_free(text);

  if(rc == SUCCESS)
    clam(CLAM_INFO, CLAUDE_CTX,
        "session[%s]: rc=%d, %zu bytes to %s after %llds", s->context,
        s->rc, len, s->target, (long long)(s->finished - s->started));

  return(rc);
}

// Read every session record back. Each becomes a RUNNING slot and the
// first tick decides what it really is: still going, finished, or lost.
static void
claude_resume(void)
{
  static const char suffix[] = ".session";

  DIR           *d = opendir(claude_state_dir);
  struct dirent *e;
  uint32_t       n = 0;

  if(d == NULL)
  {
    clam(CLAM_WARN, CLAUDE_CTX, "state: opendir '%s': %s",
        claude_state_dir, strerror(errno));
    return;
  }

  while((e = readdir(d)) != NULL)
  {
    claude_slot_t  job;
    claude_slot_t *slot = NULL;
    char           path[CLAUDE_PATH_SZ + 256];
    char           stem[256];
    size_t         len = strlen(e->d_name);

    if(len < sizeof suffix
        || strcmp(e->d_name + len - (sizeof suffix - 1), suffix) != 0)
      continue;

    snprintf(path, sizeof path, "%s/%s", claude_state_dir, e->d_name);
    strlcpy(stem, e->d_name, sizeof stem);
    stem[len - (sizeof suffix - 1)] = '\0';

    if(!claude_record_read(path, stem, &job))
    {
      clam(CLAM_WARN, CLAUDE_CTX, "state: '%s' is not a session record;"
          " removed", path);
      unlink(path);
      continue;
    }

    job.state  = CLAUDE_SLOT_RUNNING;
    job.settle = true;

    // The control socket numbers its clients from one in every daemon
    // life, so another daemon's route names a stranger in this one.
    if(job.route && job.daemon != getpid())
      job.target[0] = '\0';

    pthread_mutex_lock(&claude_lock);

    for(uint32_t i = 0; i < CLAUDE_SLOT_MAX && slot == NULL; i++)
      if(claude_slots[i].state == CLAUDE_SLOT_FREE)
      {
        slot  = &claude_slots[i];
        *slot = job;
      }

    pthread_mutex_unlock(&claude_lock);

    if(slot != NULL)
      n++;
    else
      clam(CLAM_WARN, CLAUDE_CTX, "state: no slot for session '%s'", stem);
  }

  closedir(d);

  if(n == 0)
    return;

  pthread_mutex_lock(&claude_lock);
  claude_poll_wake_locked();
  pthread_mutex_unlock(&claude_lock);

  clam(CLAM_INFO, CLAUDE_CTX, "resumed %u session(s)", n);
}

// ------------------------------------------------------------------ //
// The command line                                                    //
// ------------------------------------------------------------------ //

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

// One context. `slot` is its session, or NULL when it has none.
static void
claude_show_row(const cmd_ctx_t *ctx, const char *context,
    const claude_slot_t *slot)
{
  static const char dash[] = CLR_GRAY "—" CLR_RESET;

  char    line[CLAUDE_SHOW_LINE_SZ];
  char    cell[CLAUDE_SHOW_CELL_SZ];
  char    val[CLAUDE_SHOW_CELL_SZ];
  int64_t timeout;
  int     left;

  snprintf(line, sizeof line, "%s ",
      slot != NULL ? CLR_GREEN "▸" CLR_RESET : " ");

  snprintf(cell, sizeof cell, CLR_CYAN "%s" CLR_RESET, context);
  claude_show_cell(line, sizeof line, cell, CLAUDE_W_CONTEXT, false);

  if(slot == NULL)
    strlcpy(cell, "idle", sizeof cell);

  else if(slot->state == CLAUDE_SLOT_STARTING)
    strlcpy(cell, "starting", sizeof cell);

  else if(slot->state == CLAUDE_SLOT_DONE)
    strlcpy(cell, "delivering", sizeof cell);

  else
    snprintf(cell, sizeof cell, "running %llds",
        (long long)(time(NULL) - slot->started));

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
    char                 context[CLAUDE_CONTEXT_NAME_SZ];
    const claude_slot_t *slot = NULL;

    strlcpy(context, names[i], sizeof context);

    for(uint32_t j = 0; j < CLAUDE_SLOT_MAX; j++)
      if(slots[j].state != CLAUDE_SLOT_FREE
          && strcmp(slots[j].context, context) == 0)
        slot = &slots[j];

    claude_show_row(ctx, context, slot);
  }

  // A session outlives its context's place in the list.
  for(uint32_t j = 0; j < CLAUDE_SLOT_MAX; j++)
    if(slots[j].state != CLAUDE_SLOT_FREE
        && !claude_context_known(slots[j].context))
      claude_show_row(ctx, slots[j].context, &slots[j]);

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
  static const char *const stale[] = { "rc", "lock", "out" };

  claude_args_t     a;
  claude_settings_t s;
  claude_slot_t     job;
  claude_slot_t    *slot;
  struct stat       st;
  char              prompt[CLAUDE_PROMPT_SZ];
  char              tag[CLAUDE_CONTEXT_NAME_SZ + 16];
  char              line[PATH_MAX + 160];
  char              path[CLAUDE_PATH_SZ];
  char              limit[32];
  char              why[256];
  size_t            contract_len = 0;
  size_t            brief_len = 0;
  time_t            elapsed = 0;
  bool              ok;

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

  if(claude_state_dir[0] == '\0')
  {
    cmd_reply(ctx, "claude: no state directory (see the log)");
    return;
  }

  if(access(s.runner_path, X_OK) != 0)
  {
    snprintf(line, sizeof line, "claude: runner '%s' is not executable"
        " (set kv plugin.claude.runner_path)", s.runner_path);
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

  memset(&job, 0, sizeof job);
  job.state   = CLAUDE_SLOT_STARTING;
  job.started = time(NULL);
  job.timeout = s.timeout;
  job.daemon  = getpid();
  job.route   = ctx->msg->reply_route[0] != '\0';
  strlcpy(job.context, a.context,           sizeof job.context);
  strlcpy(job.method,  ctx->msg->inst_name, sizeof job.method);
  strlcpy(job.model,   s.model,             sizeof job.model);
  strlcpy(job.effort,  s.effort,            sizeof job.effort);

  // Where cmd_reply() would send it.
  strlcpy(job.target,
      job.route                     ? ctx->msg->reply_route
      : ctx->msg->channel[0] != '\0' ? ctx->msg->channel
                                    : ctx->msg->sender,
      sizeof job.target);

  pthread_mutex_lock(&claude_lock);
  *slot = job;
  pthread_mutex_unlock(&claude_lock);

  claude_assemble_prompt(&s, a.prompt, prompt, sizeof prompt,
      &contract_len, &brief_len);

  // Whatever the context's last session left would be read as this one's.
  for(size_t i = 0; i < sizeof stale / sizeof stale[0]; i++)
  {
    claude_state_path(job.context, stale[i], path, sizeof path);
    unlink(path);
  }

  claude_state_path(job.context, "prompt", path, sizeof path);

  // The record goes down before the launch, so dying between the two
  // cannot leave a session running that nobody knows about.
  strlcpy(why, "could not write the session files", sizeof why);
  ok = claude_file_write(path, prompt, strlen(prompt)) == SUCCESS
      && claude_record_write(&job) == SUCCESS
      && claude_launch(&job, &s, why, sizeof why) == SUCCESS;

  if(!ok)
  {
    claude_state_path(job.context, "session", path, sizeof path);
    unlink(path);
    claude_slot_release(slot);

    clam(CLAM_WARN, CLAUDE_CTX, "session[%s]: could not start: %s",
        job.context, why);
    snprintf(line, sizeof line, "%s: could not start: %s", tag, why);
    cmd_reply(ctx, line);
    return;
  }

  if(s.timeout > 0)
    snprintf(limit, sizeof limit, "%llds limit", (long long)s.timeout);
  else
    strlcpy(limit, "no limit", sizeof limit);

  // Ahead of the poll, whose first tick is immediate: a CLI that fails at
  // once would otherwise be reported before it was said to have started.
  snprintf(line, sizeof line, "%s: started · %s · %s · %s", tag,
      s.model[0]  != '\0' ? s.model  : "cli default",
      s.effort[0] != '\0' ? s.effort : "no effort", limit);
  cmd_reply(ctx, line);

  pthread_mutex_lock(&claude_lock);
  slot->state = CLAUDE_SLOT_RUNNING;
  ok          = claude_poll_wake_locked();
  pthread_mutex_unlock(&claude_lock);

  if(!ok)
    clam(CLAM_WARN, CLAUDE_CTX, "session[%s]: not watched until the plugin"
        " is next started", job.context);

  clam(CLAM_INFO, CLAUDE_CTX,
      "session[%s]: started unit botman-claude-%s for %s@%s"
      " (prompt=%zu bytes, contract=%zu, brief=%zu)",
      job.context, job.context, job.target, job.method,
      strlen(prompt), contract_len, brief_len);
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
      "(plugin.claude.<name>.preamble_path).\n"
      "\n"
      "A session runs in its own systemd unit, botman-claude-<name>, so it\n"
      "outlives a daemon restart: the reply is posted when it finishes, once the\n"
      "bot is back if need be. To stop one: systemctl --user stop\n"
      "botman-claude-<name>.\n"
      "\n"
      "Examples:\n"
      "  claude summarize what changed in the last commit\n"
      "  claude --effort high why does the weather command time out\n"
      "  claude --context dochat --model fable is dnb2 in the sync list\n"
      "  show claude",
  .group       = NAMESPACE_GROUP_OWNER,
  .level       = NAMESPACE_OWNER_LEVEL,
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
  .group       = NAMESPACE_GROUP_OWNER,
  .level       = NAMESPACE_OWNER_LEVEL,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = claude_show_cmd,
  .parent_path = "show",
};

static bool
claude_init(void)
{
  if(cmd_register(&cmd_decl) != SUCCESS)
    return(FAIL);

  if(cmd_register(&show_cmd_decl) != SUCCESS)
  {
    cmd_unregister_path(CLAUDE_CTX);
    return(FAIL);
  }

  clam(CLAM_INFO, CLAUDE_CTX, "claude plugin initialized");
  return(SUCCESS);
}

// Here rather than in init(): on a cold boot the list key has not been read
// back from the database until every plugin has been through init().
static bool
claude_start(void)
{
  if(claude_state_init() == SUCCESS)
    claude_resume();

  claude_contexts_register();
  claude_started = true;
  return(SUCCESS);
}

// Sessions are not this plugin's to stop: they run in their own units and
// the next start() picks them up from their records. Only the poll goes.
static bool
claude_stop(void)
{
  claude_stopping = true;

  pthread_mutex_lock(&claude_lock);

  if(claude_poll_task != TASK_HANDLE_NONE)
  {
    task_cancel(claude_poll_task);
    claude_poll_task = TASK_HANDLE_NONE;
  }

  pthread_mutex_unlock(&claude_lock);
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
  .version         = "2.0",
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
