// botmanager — MIT
// User-command registration, parsing, and dispatch to registered handlers.
#define CMD_INTERNAL
#include "cmd.h"

// Command set freelist management.

static cmd_set_t *
set_get(void)
{
  cmd_set_t *s;

  if(cmd_set_freelist != NULL)
  {
    s = cmd_set_freelist;
    cmd_set_freelist = s->next;
    cmd_set_free_count--;
    memset(s, 0, sizeof(*s));
  }

  else
  {
    s = mem_alloc("cmd", "set", sizeof(*s));
    memset(s, 0, sizeof(*s));
  }

  strlcpy(s->prefix, "!", CMD_PREFIX_SZ);
  return(s);
}

static void
set_put(cmd_set_t *s)
{
  s->next = cmd_set_freelist;
  cmd_set_freelist = s;
  cmd_set_free_count++;
}

// Internal: find or create the cmd_set for a bot instance.
// Caller must hold cmd_mutex.

// Find the cmd_set for an instance. Returns NULL if none exists.
static cmd_set_t *
set_find_locked(const bot_inst_t *inst)
{
  for(cmd_set_t *s = cmd_sets; s != NULL; s = s->next)
    if(s->inst == inst)
      return(s);

  return(NULL);
}

// Find or create the cmd_set for an instance.
static cmd_set_t *
set_ensure_locked(const bot_inst_t *inst)
{
  cmd_set_t *s = set_find_locked(inst);

  if(s != NULL)
    return(s);

  s = set_get();
  s->inst = inst;
  s->next = cmd_sets;
  cmd_sets = s;
  return(s);
}

// Internal: find a command definition by name or abbreviation.
// Exact name match takes priority, then abbreviation match.
// Caller must hold cmd_mutex.
static cmd_def_t *
def_find_locked(const char *name)
{
  cmd_def_t *root_name    = NULL;   // name match with parent == NULL
  cmd_def_t *name_match   = NULL;   // any name match
  cmd_def_t *root_abbrev  = NULL;   // abbrev match with parent == NULL
  cmd_def_t *abbrev_match = NULL;   // any abbrev match

  for(cmd_def_t *d = cmd_list; d != NULL; d = d->next)
  {
    if(strncasecmp(d->name, name, CMD_NAME_SZ) == 0)
    {
      if(root_name == NULL && d->parent == NULL)
        root_name = d;

      if(name_match == NULL)
        name_match = d;
    }

    if(d->abbrev[0] != '\0'
        && strncasecmp(d->abbrev, name, CMD_NAME_SZ) == 0)
    {
      if(root_abbrev == NULL && d->parent == NULL)
        root_abbrev = d;

      if(abbrev_match == NULL)
        abbrev_match = d;
    }
  }

  if(root_name != NULL)
    return(root_name);

  if(name_match != NULL)
    return(name_match);

  if(root_abbrev != NULL)
    return(root_abbrev);

  return(abbrev_match);
}

// True if two kind_filter arrays share at least one common kind
// (case-insensitive). A NULL filter matches everything, so either being
// NULL forces overlap = true. This is the basis for allowing same-named
// siblings under a common parent when their kind filters are disjoint
// (e.g. ":default" under show/bot registered once per bot driver kind).
// Caller must hold cmd_mutex.
static bool
kind_filters_overlap(const char *const *a, const char *const *b)
{
  if(a == NULL || b == NULL)
    return(true);

  for(size_t i = 0;
      i < CMD_KIND_FILTER_MAX && a[i] != NULL; i++)
  {
    for(size_t j = 0;
        j < CMD_KIND_FILTER_MAX && b[j] != NULL; j++)
      if(strcasecmp(a[i], b[j]) == 0)
        return(true);
  }

  return(false);
}

// Collision check that honors kind_filter. Returns true if any existing
// sibling of `parent` has the same name or abbrev AND a kind_filter
// that overlaps `kind_filter`. Siblings whose filters are disjoint are
// treated as non-colliding, enabling one verb name per bot kind under
// the same parent (e.g. ":default" per driver kind under show/bot).
static bool
def_name_collides_for_kind_locked(const char *str, cmd_def_t *parent,
    const char *const *kind_filter)
{
  for(cmd_def_t *d = cmd_list; d != NULL; d = d->next)
  {
    bool name_hit;

    if(d->parent != parent)
      continue;

    name_hit = (strncasecmp(d->name, str, CMD_NAME_SZ) == 0)
        || (d->abbrev[0] != '\0'
            && strncasecmp(d->abbrev, str, CMD_NAME_SZ) == 0);

    if(!name_hit)
      continue;

    if(kind_filters_overlap(d->kind_filter, kind_filter))
      return(true);
  }

  return(false);
}

// Forward declaration (defined after def_find_locked, used below).
static cmd_def_t *def_find_child_locked(cmd_def_t *parent, const char *name);

// Internal: resolve a slash-delimited parent path (e.g. "irc/network")
// to a cmd_def_t by walking the command tree. Single-segment paths like
// "bot" are also handled. Caller must hold cmd_mutex.
// returns: the resolved command, or NULL if any segment is not found
static cmd_def_t *
resolve_parent_path_locked(const char *path)
{
  char buf[CMD_USAGE_SZ];
  char *tok;
  char *slash;
  cmd_def_t *d;

  if(path == NULL || path[0] == '\0')
    return(NULL);

  // Copy path so we can tokenize on '/'.
  strlcpy(buf, path, sizeof(buf));

  // First segment: root-level lookup.
  tok = buf;
  slash = strchr(tok, '/');

  if(slash != NULL)
    *slash = '\0';

  d = def_find_locked(tok);

  if(d == NULL)
    return(NULL);

  // Subsequent segments: child lookups.
  while(slash != NULL)
  {
    tok = slash + 1;
    slash = strchr(tok, '/');

    if(slash != NULL)
      *slash = '\0';

    if(tok[0] == '\0')
      continue;

    d = def_find_child_locked(d, tok);

    if(d == NULL)
      return(NULL);
  }

  return(d);
}

// Global command registration

// Validate an argument descriptor array for a command being registered.
// returns: true if valid, false on error (logs warning)
static bool
reg_validate_args(const char *name, const cmd_arg_desc_t *arg_desc,
    uint8_t arg_count)
{
  bool seen_optional = false;

  if(arg_count > CMD_MAX_ARGS)
  {
    clam(CLAM_WARN, "cmd_register",
        "'%s': too many arg descriptors (%u, max %u)",
        name, (unsigned)arg_count, CMD_MAX_ARGS);
    return(false);
  }

  for(uint8_t i = 0; i < arg_count; i++)
  {
    if(arg_desc[i].flags & CMD_ARG_OPTIONAL)
      seen_optional = true;
    else if(seen_optional)
    {
      clam(CLAM_WARN, "cmd_register",
          "'%s': required arg '%s' follows optional arg",
          name, arg_desc[i].name ? arg_desc[i].name : "?");
      return(false);
    }

    if((arg_desc[i].flags & CMD_ARG_REST) && i != arg_count - 1)
    {
      clam(CLAM_WARN, "cmd_register",
          "'%s': CMD_ARG_REST only allowed on last arg", name);
      return(false);
    }

    if(arg_desc[i].type == CMD_ARG_CUSTOM && arg_desc[i].custom == NULL)
    {
      clam(CLAM_WARN, "cmd_register",
          "'%s': CMD_ARG_CUSTOM requires a validator function", name);
      return(false);
    }

    // The tokenizer fills one CMD_ARG_SZ row per argument and stops at
    // maxlen, so a descriptor declaring more than a row holds writes
    // into the next argument's row. Refusing here is what lets the
    // parser take maxlen on trust, exactly as it takes arg_count.
    if(arg_desc[i].maxlen >= CMD_ARG_SZ)
    {
      clam(CLAM_WARN, "cmd_register",
          "'%s': arg '%s' maxlen %zu exceeds token storage (max %u)",
          name, arg_desc[i].name ? arg_desc[i].name : "?",
          arg_desc[i].maxlen, (unsigned)(CMD_ARG_SZ - 1));
      return(false);
    }
  }

  return(true);
}

// Check name and abbreviation collisions for a command being registered.
// Caller must hold cmd_mutex.
static bool
reg_check_collisions_locked(const char *name, const char *abbrev,
    cmd_def_t *parent, const char *const *kind_filter)
{
  if(def_name_collides_for_kind_locked(name, parent, kind_filter))
  {
    clam(CLAM_WARN, "cmd_register", "duplicate command: '%s'", name);
    return(false);
  }

  // Check abbreviation collision within the same kind scope.
  if(abbrev != NULL && abbrev[0] != '\0')
  {
    if(def_name_collides_for_kind_locked(abbrev, parent, kind_filter))
    {
      clam(CLAM_WARN, "cmd_register",
          "'%s': abbreviation '%s' collides with existing command",
          name, abbrev);
      return(false);
    }
  }

  return(true);
}

// The composed instruction. persona_reply gives instruction and the
// command's own line 1024 bytes between them and truncates the pair, so
// half of that is the most this half can honestly claim.
#define CMD_VOICE_INSTRUCTION_SZ  512

static const char cmd_feat_voice_help[] =
    "Answer this command in the bot's persona voice instead of its own"
    " output. Costs one LLM call per invocation and needs a bot whose"
    " conversational half is on (bot.<name>.behavior.chat.enabled) -- a"
    " command bot ignores it and keeps the plain line.";

// One builder, so registration and reclaim cannot drift apart. Named for
// the command rather than its plugin: wordnik raises !wotd and !dict from
// one .so and they are separately voiceable.
static void
cmd_feat_voice_key(const char *name, char *buf, size_t cap)
{
  snprintf(buf, cap, "cmd.%s.in_voice", name);
}

// Drop a voiced command's knob as its definition goes away. Callers are
// outside cmd_mutex; kv takes its own lock and this must not nest.
static void
cmd_feat_kv_drop(const cmd_def_t *d)
{
  char key[CMD_FEAT_KEY_SZ];

  if(d->feat == NULL || (d->feat->features & CMD_FEAT_VOICE) == 0)
    return;

  cmd_feat_voice_key(d->name, key, sizeof key);
  kv_unregister(key);
}

// Allocate, populate, and link a new cmd_def_t into the global list.
// Caller must hold cmd_mutex.
static cmd_def_t *
reg_populate_def(const cmd_decl_t *decl, cmd_def_t *parent)
{
  cmd_def_t *d = mem_alloc("cmd", "def", sizeof(*d));
  memset(d, 0, sizeof(*d));

  if(decl->module != NULL)
    strlcpy(d->module, decl->module, CMD_MODULE_SZ);

  strlcpy(d->name, decl->name, CMD_NAME_SZ);

  if(decl->abbrev != NULL && decl->abbrev[0] != '\0')
    strlcpy(d->abbrev, decl->abbrev, CMD_NAME_SZ);

  d->usage       = decl->usage;
  d->description = decl->description;
  d->help_long   = decl->help_long;

  strlcpy(d->group, decl->group, NAMESPACE_GROUP_SZ);
  d->level   = decl->level;
  d->scope   = decl->scope;
  d->cb      = decl->cb;
  d->data    = decl->data;
  d->arg_desc    = decl->arg_desc;
  d->arg_count   = decl->arg_count;
  d->kind_filter = decl->kind_filter;
  d->nl          = decl->nl;
  d->feat        = decl->feat;

  // Link to parent if specified.
  if(parent != NULL)
  {
    d->parent = parent;
    d->sibling = parent->children;
    parent->children = d;
  }

  // Method type scoping. Subcommands inherit their parent's bitmask
  // when they pass METHOD_T_ANY; explicit bitmasks are ANDed with
  // the parent to prevent a child from widening visibility.
  if(parent != NULL && decl->methods == METHOD_T_ANY)
    d->methods = parent->methods;
  else if(parent != NULL)
    d->methods = decl->methods & parent->methods;
  else
    d->methods = decl->methods;

  // Prepend to global list.
  d->next = cmd_list;
  cmd_list = d;
  cmd_def_count++;

  return(d);
}

// Register a command globally.
bool
cmd_register(const cmd_decl_t *decl)
{
  // The owning object is whoever called us. Core is link_whole'd into
  // botman with export_dynamic, so a plugin reaches this symbol through
  // the PLT and the return address lands in the plugin's own mapping.
  const void *owner_pc = __builtin_return_address(0);

  if(decl == NULL || decl->name == NULL || decl->name[0] == '\0'
      || decl->cb == NULL)
  {
    clam(CLAM_WARN, "cmd_register", "invalid arguments");
    return(FAIL);
  }

  if(decl->group == NULL || decl->group[0] == '\0')
  {
    clam(CLAM_WARN, "cmd_register",
        "'%s': group name is required", decl->name);
    return(FAIL);
  }

  // Validate arg spec if provided.
  if(decl->arg_desc != NULL && decl->arg_count > 0
      && !reg_validate_args(decl->name, decl->arg_desc, decl->arg_count))
    return(FAIL);

  // Validate NL hint invariants if provided.
  if(decl->nl != NULL)
  {
    const cmd_nl_t *nl = decl->nl;

    if(nl->when == NULL || nl->syntax == NULL)
    {
      clam(CLAM_WARN, "cmd_register",
          "'%s': nl without when/syntax; rejecting", decl->name);
      return(FAIL);
    }

    if(nl->example_count < 2 || nl->examples == NULL)
    {
      clam(CLAM_WARN, "cmd_register",
          "'%s': nl requires >=2 examples; got %u",
          decl->name, (unsigned)nl->example_count);
      return(FAIL);
    }

    if(nl->slot_count > CMD_MAX_ARGS)
    {
      clam(CLAM_WARN, "cmd_register",
          "'%s': nl slot_count %u exceeds CMD_MAX_ARGS %d",
          decl->name, (unsigned)nl->slot_count, CMD_MAX_ARGS);
      return(FAIL);
    }
  }

  // A declared feature must arrive with what it needs. Refusing here
  // makes a half-declaration a load-time failure naming the command,
  // rather than a knob that registers and then does nothing.
  if(decl->feat != NULL)
  {
    const cmd_feat_t *feat = decl->feat;

    if((feat->features & ~(uint32_t)CMD_FEAT_VOICE) != 0)
    {
      clam(CLAM_WARN, "cmd_register",
          "'%s': feat declares unknown bits 0x%x",
          decl->name, feat->features & ~(uint32_t)CMD_FEAT_VOICE);
      return(FAIL);
    }

    if((feat->features & CMD_FEAT_VOICE) != 0
        && (feat->voice_framing == NULL || feat->voice_framing[0] == '\0'))
    {
      clam(CLAM_WARN, "cmd_register",
          "'%s': declares CMD_FEAT_VOICE without voice_framing", decl->name);
      return(FAIL);
    }
  }

  {
    cmd_def_t *parent = NULL;
    cmd_def_t *d;

    pthread_mutex_lock(&cmd_mutex);

    // Resolve parent if specified (needed for scoped collision check).
    if(decl->parent_path != NULL && decl->parent_path[0] != '\0')
    {
      parent = resolve_parent_path_locked(decl->parent_path);

      if(parent == NULL)
      {
        pthread_mutex_unlock(&cmd_mutex);
        clam(CLAM_WARN, "cmd_register",
            "'%s': parent command '%s' not found", decl->name,
            decl->parent_path);
        return(FAIL);
      }
    }

    if(!reg_check_collisions_locked(decl->name, decl->abbrev, parent,
        decl->kind_filter))
    {
      pthread_mutex_unlock(&cmd_mutex);
      return(FAIL);
    }

    d = reg_populate_def(decl, parent);

    d->owner_pc = owner_pc;

    pthread_mutex_unlock(&cmd_mutex);

    clam(CLAM_DEBUG, "cmd_register",
        "registered '%s' (module: %s, group: %s, level: %u%s%s)",
        decl->name, decl->module ? decl->module : "(none)", decl->group,
        (unsigned)decl->level,
        d->parent ? ", parent: " : "",
        d->parent ? d->parent->name : "");
  }

  // The knob exists because the command asked for it, which is what
  // makes it unsettable on a command that did not: kv refuses an
  // unregistered key outright. Attributed to the registrant, not to us,
  // so kv_reclaim_owned takes it with the plugin's other Class A state
  // at unload (PLUGIN.md §Class A).
  if(decl->feat != NULL && (decl->feat->features & CMD_FEAT_VOICE) != 0)
  {
    char key[CMD_FEAT_KEY_SZ];

    cmd_feat_voice_key(decl->name, key, sizeof key);

    // SUCCESS is false here (common.h), so this is != SUCCESS and never
    // a bare negation -- the natural-bool reading inverts it.
    if(kv_register_owned(key, KV_BOOL, "false", NULL, NULL,
        cmd_feat_voice_help, owner_pc) != SUCCESS)
      clam(CLAM_WARN, "cmd_register",
          "'%s': registered, but its '%s' knob did not; it will answer "
          "plainly", decl->name, key);
  }

  return(SUCCESS);
}

// Collect `d` and every descendant into `out` in post-order, so a parent
// never precedes one of its children. Caller must hold cmd_mutex.
// returns: total collected (always >= 1), or 0 if the subtree exceeds cap
static uint32_t
def_collect_subtree_locked(cmd_def_t *d, cmd_def_t **out, uint32_t cap,
    uint32_t n)
{
  for(cmd_def_t *c = d->children; c != NULL; c = c->sibling)
  {
    n = def_collect_subtree_locked(c, out, cap, n);

    if(n == 0)
      return(0);
  }

  if(n >= cap)
    return(0);

  out[n++] = d;
  return(n);
}

// Reconstruct `d`'s slash-joined registration path (e.g.
// "irc/network/list"). Caller must hold cmd_mutex.
static void
def_path_locked(const cmd_def_t *d, char *buf, size_t cap)
{
  const cmd_def_t *chain[CMD_PATH_MAX_DEPTH];
  uint32_t         n   = 0;
  size_t           len = 0;

  buf[0] = '\0';

  for(const cmd_def_t *p = d; p != NULL && n < CMD_PATH_MAX_DEPTH;
      p = p->parent)
    chain[n++] = p;

  // chain[] runs leaf -> root; emit it back to front.
  while(n > 0 && len + 1 < cap)
  {
    n--;
    len += (size_t)snprintf(buf + len, cap - len, "%s%s",
        len > 0 ? "/" : "", chain[n]->name);

    if(len >= cap)
    {
      buf[cap - 1] = '\0';
      return;
    }
  }
}

static bool
def_in_set(const cmd_def_t *d, cmd_def_t *const *set, uint32_t n)
{
  for(uint32_t i = 0; i < n; i++)
    if(set[i] == d)
      return(true);

  return(false);
}

// Collect `d`'s subtree into `out` and unlink every member from both the
// command tree and the global list. The definitions themselves are left
// for the caller to free once cmd_mutex is dropped -- mem_free() logs,
// and logging under this lock is how the clam re-entry guard earns its
// keep. Caller must hold cmd_mutex.
// returns: number detached, or 0 if the subtree exceeds cap
static uint32_t
def_detach_subtree_locked(cmd_def_t *d, cmd_def_t **out, uint32_t cap)
{
  cmd_def_t *prev;
  cmd_def_t *cur;
  uint32_t   n;

  n = def_collect_subtree_locked(d, out, cap, 0);

  if(n == 0)
    return(0);

  // Unlink the top node from its parent's sibling chain. Descendants
  // need no such unlink -- their parents are freed alongside them.
  if(d->parent != NULL)
  {
    cmd_def_t **pp = &d->parent->children;

    while(*pp != NULL)
    {
      if(*pp == d)
      {
        *pp = d->sibling;
        break;
      }

      pp = &(*pp)->sibling;
    }
  }

  // A single pass over the global list drops every victim.
  prev = NULL;
  cur  = cmd_list;

  while(cur != NULL)
  {
    cmd_def_t *next = cur->next;

    if(def_in_set(cur, out, n))
    {
      if(prev != NULL)
        prev->next = next;
      else
        cmd_list = next;

      cmd_def_count--;
    }

    else
      prev = cur;

    cur = next;
  }

  return(n);
}

// Unregister a command subtree addressed by its registration path.
uint32_t
cmd_unregister_path(const char *path)
{
  cmd_def_t *victims[CMD_UNREG_MAX_SUBTREE];
  cmd_def_t *d;
  uint32_t   n;

  if(path == NULL || path[0] == '\0')
    return(0);

  // Every plugin unregisters its verbs from deinit(), which main.c runs
  // at step 6 -- long after cmd_exit() (step 1b) has freed every
  // definition and destroyed cmd_mutex. Locking it there is undefined
  // behaviour that glibc happens to tolerate, and it is loud: TSan
  // counted 89 reports in one shutdown. There is nothing left to
  // unregister once the subsystem is down, so say so before the lock.
  if(!cmd_ready)
    return(0);

  pthread_mutex_lock(&cmd_mutex);
  d = resolve_parent_path_locked(path);

  // An unresolved path is not a warning: teardown runs on partially
  // registered plugins and must be idempotent.
  if(d == NULL)
  {
    pthread_mutex_unlock(&cmd_mutex);
    return(0);
  }

  n = def_detach_subtree_locked(d, victims, CMD_UNREG_MAX_SUBTREE);
  pthread_mutex_unlock(&cmd_mutex);

  if(n == 0)
  {
    clam(CLAM_WARN, "cmd_unregister",
        "'%s': subtree exceeds %u definitions; refusing to unregister",
        path, (unsigned)CMD_UNREG_MAX_SUBTREE);
    return(0);
  }

  for(uint32_t i = 0; i < n; i++)
  {
    cmd_feat_kv_drop(victims[i]);
    mem_free(victims[i]);
  }

  clam(CLAM_DEBUG, "cmd_unregister",
      "unregistered '%s' (%u definition(s))", path, (unsigned)n);
  return(n);
}

static bool
def_owned_by(const cmd_def_t *d, uintptr_t lo, uintptr_t hi)
{
  uintptr_t pc = (uintptr_t)d->owner_pc;

  return(pc >= lo && pc < hi);
}

// Find the shallowest definition owned by [lo,hi) -- one whose parent is
// owned by somebody else, so that taking it takes a whole subtree rather
// than orphaning the nodes above it. Caller must hold cmd_mutex.
static cmd_def_t *
def_next_owned_root_locked(uintptr_t lo, uintptr_t hi)
{
  for(cmd_def_t *d = cmd_list; d != NULL; d = d->next)
    if(def_owned_by(d, lo, hi)
        && (d->parent == NULL || !def_owned_by(d->parent, lo, hi)))
      return(d);

  return(NULL);
}

// Reclaim every definition registered from inside one loaded object.
uint32_t
cmd_reclaim_owned(uintptr_t lo, uintptr_t hi)
{
  cmd_def_t *victims[CMD_UNREG_MAX_SUBTREE];
  char       path[CMD_USAGE_SZ];
  uint32_t   total = 0;

  if(lo >= hi)
    return(0);

  // One subtree per pass: the list is rewritten each time, so the scan
  // restarts rather than carrying stale pointers across the mutation.
  for(;;)
  {
    cmd_def_t *root;
    uint32_t   foreign = 0;
    uint32_t   n;

    pthread_mutex_lock(&cmd_mutex);
    root = def_next_owned_root_locked(lo, hi);

    if(root == NULL)
    {
      pthread_mutex_unlock(&cmd_mutex);
      break;
    }

    def_path_locked(root, path, sizeof(path));
    n = def_detach_subtree_locked(root, victims, CMD_UNREG_MAX_SUBTREE);

    for(uint32_t i = 0; i < n; i++)
      if(!def_owned_by(victims[i], lo, hi))
        foreign++;

    pthread_mutex_unlock(&cmd_mutex);

    if(n == 0)
    {
      clam(CLAM_WARN, "cmd_reclaim",
          "'%s': subtree exceeds %u definitions; leaving it registered",
          path, (unsigned)CMD_UNREG_MAX_SUBTREE);
      break;
    }

    for(uint32_t i = 0; i < n; i++)
    {
      cmd_feat_kv_drop(victims[i]);
      mem_free(victims[i]);
    }

    // A foreign child under a reclaimed parent means some other object
    // hung its command off this one's node. It goes with the parent --
    // it has nowhere else to live -- but it is a layering bug and the
    // owner deserves to hear about it.
    if(foreign > 0)
      clam(CLAM_WARN, "cmd_reclaim",
          "'%s': %u definition(s) in this subtree belong to another "
          "object; reclaimed with the parent", path, foreign);

    total += n;
  }

  if(total > 0)
    clam(CLAM_DEBUG, "cmd_reclaim", "reclaimed %u definition(s)", total);

  return(total);
}

bool
cmd_set_help_extender(const char *name, const char *child,
    cmd_help_extender_t ext)
{
  cmd_def_t *d;

  if(name == NULL || name[0] == '\0' || ext == NULL)
    return(FAIL);

  pthread_mutex_lock(&cmd_mutex);
  d = def_find_locked(name);

  if(d != NULL && child != NULL && child[0] != '\0')
    d = def_find_child_locked(d, child);

  if(d == NULL)
  {
    pthread_mutex_unlock(&cmd_mutex);
    return(FAIL);
  }

  d->help_ext = ext;
  pthread_mutex_unlock(&cmd_mutex);
  return(SUCCESS);
}

// Find a registered command.
const cmd_def_t *
cmd_find(const char *name)
{
  cmd_def_t *d;

  if(name == NULL || name[0] == '\0')
    return(NULL);

  pthread_mutex_lock(&cmd_mutex);
  d = def_find_locked(name);
  pthread_mutex_unlock(&cmd_mutex);
  return(d);
}

// Find a child command under a given parent, by name or abbreviation.
const cmd_def_t *
cmd_find_child(const cmd_def_t *parent, const char *name)
{
  cmd_def_t *c;

  if(parent == NULL || name == NULL || name[0] == '\0')
    return(NULL);

  pthread_mutex_lock(&cmd_mutex);
  c = def_find_child_locked((cmd_def_t *)parent, name);
  pthread_mutex_unlock(&cmd_mutex);
  return(c);
}

// The definition's own allowlist, verbatim. Deciding whether a bot may
// reach a verb is core/bot_cmd.c's job -- what a method kind means is
// knowledge this registry deliberately does not carry. No lock: the
// array is caller-owned static storage, never mutated after
// registration, and the pointer field is written once under cmd_mutex
// before the definition is ever reachable.
const char *const *
cmd_kind_filter_of(const cmd_def_t *def)
{
  return(def != NULL ? def->kind_filter : NULL);
}

// Get global command count.
uint32_t
cmd_count(void)
{
  return(cmd_def_count);
}

// Clean up per-bot command state (prefix set).
void
cmd_bot_cleanup(bot_inst_t *inst)
{
  cmd_set_t *s = NULL;
  cmd_set_t *prev = NULL;

  if(inst == NULL)
    return;

  pthread_mutex_lock(&cmd_mutex);

  for(s = cmd_sets; s != NULL; prev = s, s = s->next)
    if(s->inst == inst)
      break;

  if(s == NULL)
  {
    pthread_mutex_unlock(&cmd_mutex);
    return;
  }

  // Unlink from list.
  if(prev != NULL)
    prev->next = s->next;
  else
    cmd_sets = s->next;

  set_put(s);

  pthread_mutex_unlock(&cmd_mutex);

  clam(CLAM_DEBUG, "cmd_bot_cleanup",
      "'%s': cleaned up command state", bot_inst_name(inst));
}

// Command prefix

// Set the command prefix for a bot instance.
bool
cmd_set_prefix(bot_inst_t *inst, const char *prefix)
{
  cmd_set_t *s;

  if(inst == NULL || prefix == NULL || prefix[0] == '\0')
    return(FAIL);

  if(strlen(prefix) >= CMD_PREFIX_SZ)
  {
    clam(CLAM_WARN, "cmd_set_prefix",
        "'%s': prefix too long (max %d)", bot_inst_name(inst),
        CMD_PREFIX_SZ - 1);
    return(FAIL);
  }

  pthread_mutex_lock(&cmd_mutex);

  s = set_ensure_locked(inst);
  strlcpy(s->prefix, prefix, CMD_PREFIX_SZ);

  pthread_mutex_unlock(&cmd_mutex);

  clam(CLAM_DEBUG, "cmd_set_prefix",
      "'%s': prefix set to '%s'", bot_inst_name(inst), prefix);
  return(SUCCESS);
}

// Get the command prefix for a bot instance.
const char *
cmd_get_prefix(const bot_inst_t *inst)
{
  cmd_set_t *s;
  const char *prefix;

  if(inst == NULL)
    return("!");

  pthread_mutex_lock(&cmd_mutex);

  s = set_find_locked(inst);
  prefix = (s != NULL) ? s->prefix : "!";

  pthread_mutex_unlock(&cmd_mutex);
  return(prefix);
}

// Internal: find a child command by name under a parent.
// Caller must hold cmd_mutex.
static cmd_def_t *
def_find_child_locked(cmd_def_t *parent, const char *name)
{
  cmd_def_t *abbrev_match = NULL;

  for(cmd_def_t *c = parent->children; c != NULL; c = c->sibling)
  {
    if(strncasecmp(c->name, name, CMD_NAME_SZ) == 0)
      return(c);

    if(abbrev_match == NULL && c->abbrev[0] != '\0'
        && strncasecmp(c->abbrev, name, CMD_NAME_SZ) == 0)
      abbrev_match = c;
  }

  return(abbrev_match);
}

// Internal: resolve subcommand from args if parent has children.
// On match, updates *def to the child and *args to the remaining args.
// Caller must hold cmd_mutex.
static void
resolve_subcmd_locked(cmd_def_t **def, const char **args)
{
  // Iteratively resolve nested subcommands (e.g., show → irc → networks).
  for(;;)
  {
    char sub_name[CMD_NAME_SZ] = {0};
    const char *p;
    const char *rest;
    cmd_def_t *child;
    size_t i = 0;

    if((*def)->children == NULL || *args == NULL || (*args)[0] == '\0')
      return;

    // Parse the first token from args as a potential subcommand name.
    p = *args;

    while(p[i] != '\0' && p[i] != ' ' && p[i] != '\t'
        && i < CMD_NAME_SZ - 1)
    {
      sub_name[i] = p[i];
      i++;
    }

    child = def_find_child_locked(*def, sub_name);

    if(child == NULL)
      return;

    // Advance args past the subcommand name and whitespace.
    rest = p + i;

    while(*rest == ' ' || *rest == '\t')
      rest++;

    *def  = child;
    *args = rest;
  }
}

// Argument parsing and validation

// Type-specific error reason strings.
static const char *
cmd_arg_type_reason(cmd_arg_type_t type)
{
  switch(type)
  {
    case CMD_ARG_ALNUM:    return "alphanumeric and underscores only";
    case CMD_ARG_DIGITS:   return "digits only";
    case CMD_ARG_HOSTNAME: return "valid hostname expected";
    case CMD_ARG_PORT:     return "must be 1-65535";
    case CMD_ARG_CHANNEL:  return "no spaces, control characters, or commas";
    case CMD_ARG_CUSTOM:   return "invalid format";
    default:               return "invalid";
  }
}

// A descriptor's maxlen of 0 means "as much as the token row holds";
// reg_validate_args has already refused anything larger than that.
static size_t
cmd_arg_maxlen(const cmd_arg_desc_t *desc)
{
  return(desc->maxlen > 0 ? desc->maxlen : CMD_ARG_SZ - 1);
}

// Refuse an over-long argument rather than cutting it down to fit. A
// truncated URL or path still passes validation and still reaches the
// callback, so silence here is the one outcome the parser must not have.
// Every way the argument parser can turn a command down. Tagging the
// reply is what keeps a bot from reading our own grammar out to a
// channel; returning false is what the four call sites already did.
static bool
cmd_arg_refuse(const cmd_ctx_t *ctx, const char *text)
{
  cmd_result_set(ctx, CMD_RESULT_REFUSED);
  cmd_reply(ctx, text);

  return(false);
}

static bool
cmd_arg_reject_long(const cmd_arg_desc_t *desc, size_t maxlen,
    const cmd_ctx_t *ctx)
{
  char buf[128];

  snprintf(buf, sizeof(buf), "%s too long (max %zu characters)",
      desc->name != NULL ? desc->name : "argument", maxlen);

  return(cmd_arg_refuse(ctx, buf));
}

static bool
cmd_arg_validate(const cmd_arg_desc_t *desc, const char *str)
{
  size_t maxlen = cmd_arg_maxlen(desc);

  switch(desc->type)
  {
    case CMD_ARG_NONE:
      return true;

    case CMD_ARG_ALNUM:
      return validate_alnum(str, maxlen);

    case CMD_ARG_DIGITS:
      return validate_digits(str, 1, maxlen);

    case CMD_ARG_HOSTNAME:
      return validate_hostname(str);

    case CMD_ARG_PORT:
      return validate_port(str, NULL);

    case CMD_ARG_CHANNEL:
      return validate_irc_channel(str);

    case CMD_ARG_CUSTOM:
      return desc->custom != NULL && desc->custom(str);
  }

  return false;
}

// Parse and validate arguments according to an arg spec. Tokenizes the
// raw argument string into pre-allocated buffers, checks required arg
// count, and validates each token. A token longer than its descriptor
// allows is an error, never a truncation. On failure, sends an error
// reply via cmd_reply() and returns false.
//
static bool
cmd_parse_args(const char *args, const cmd_arg_desc_t *desc,
    uint8_t count, char bufs[][CMD_ARG_SZ], cmd_args_t *parsed,
    const cmd_ctx_t *ctx, const char *usage)
{
  const char *p = args;

  memset(parsed, 0, sizeof(*parsed));

  for(uint8_t i = 0; i < count; i++)
  {
    // Skip leading whitespace.
    while(*p == ' ' || *p == '\t')
      p++;

    if(*p == '\0')
    {
      // No more input. Check if remaining args are optional.
      if(!(desc[i].flags & CMD_ARG_OPTIONAL))
      {
        // The usage line IS the refusal here, so the result is declared
        // before it goes out rather than by cmd_arg_refuse after it.
        cmd_result_set(ctx, CMD_RESULT_REFUSED);
        cmd_reply_usage(ctx, usage);

        return(false);
      }

      break;
    }

    if(desc[i].flags & CMD_ARG_REST)
    {
      size_t maxlen = cmd_arg_maxlen(&desc[i]);

      // Optional quoting: if the remainder starts with a double-quote,
      // extract only the content between the quotes so that trailing
      // whitespace and other special characters are preserved exactly.
      if(*p == '"')
      {
        const char *start = p + 1;
        const char *end   = strrchr(start, '"');

        if(end != NULL && end > start)
        {
          size_t len = (size_t)(end - start);

          if(len > maxlen)
            return cmd_arg_reject_long(&desc[i], maxlen, ctx);

          memcpy(bufs[i], start, len);
          bufs[i][len] = '\0';
        }

        // No closing quote — treat entire remainder literally.
        else if(strlcpy(bufs[i], p, maxlen + 1) > maxlen)
          return cmd_arg_reject_long(&desc[i], maxlen, ctx);
      }

      else if(strlcpy(bufs[i], p, maxlen + 1) > maxlen)
        return cmd_arg_reject_long(&desc[i], maxlen, ctx);

      parsed->argv[i] = bufs[i];
      parsed->argc = i + 1;

      // Validate the rest-of-line token.
      if(desc[i].type != CMD_ARG_NONE
          && !cmd_arg_validate(&desc[i], bufs[i]))
      {
        char buf[CMD_ARG_SZ + 64];
        snprintf(buf, sizeof(buf), "invalid %s (%s)",
            desc[i].name ? desc[i].name : "argument",
            cmd_arg_type_reason(desc[i].type));
        return(cmd_arg_refuse(ctx, buf));
      }

      return true;
    }

    // Normal tokenization: extract until whitespace.
    // Optional quoting: a leading double-quote causes extraction of
    // the content up to the next double-quote, preserving spaces.
    {
      size_t maxlen = cmd_arg_maxlen(&desc[i]);
      size_t j = 0;

      if(*p == '"')
      {
        p++;  // skip opening quote

        while(*p != '\0' && *p != '"' && j < maxlen)
          bufs[i][j++] = *p++;

        // Stopped on maxlen rather than on the closing quote: the rest
        // of the quoted run would otherwise be read as the next token.
        if(*p != '\0' && *p != '"')
          return cmd_arg_reject_long(&desc[i], maxlen, ctx);

        if(*p == '"')
          p++;  // skip closing quote
      }

      else
      {
        while(*p != '\0' && *p != ' ' && *p != '\t' && j < maxlen)
          bufs[i][j++] = *p++;

        if(*p != '\0' && *p != ' ' && *p != '\t')
          return cmd_arg_reject_long(&desc[i], maxlen, ctx);
      }

      bufs[i][j] = '\0';
      parsed->argv[i] = bufs[i];
      parsed->argc = i + 1;
    }

    // Validate.
    if(desc[i].type != CMD_ARG_NONE
        && !cmd_arg_validate(&desc[i], bufs[i]))
    {
      char buf[CMD_ARG_SZ + 64];
      snprintf(buf, sizeof(buf), "invalid %s (%s)",
          desc[i].name ? desc[i].name : "argument",
          cmd_arg_type_reason(desc[i].type));
      return(cmd_arg_refuse(ctx, buf));
    }
  }

  return true;
}

// True iff the resolved caller is an admin in the bot's namespace. Used to
// arm the thread-local admin context so secret-tier KVs deredact for the
// duration of the command callback.
static bool
cmd_caller_is_admin(bot_inst_t *bot, const char *username)
{
  namespace_t *ns;

  if(bot == NULL || username == NULL || username[0] == '\0')
    return(false);

  ns = bot_get_namespace(bot);

  if(ns == NULL)
    return(false);

  return(namespace_member_check(ns, username, NAMESPACE_GROUP_ADMIN));
}

// True iff secret-tier (`.creds.*`) KV values may be de-redacted for the
// duration of this command. The gate is deliberately narrow: the caller
// must be an admin AND the command must have arrived over the botmanctl
// control socket. Every other method (IRC, chat, ...) — even for an
// admin — sees `[CENSORED]` in place of credential values. botmanctl is
// the operator's local Unix-socket channel and the sole path to view
// stored credentials.
static bool
cmd_creds_visible(const method_inst_t *inst, bool admin)
{
  return(admin && inst != NULL
      && method_inst_type(inst) == METHOD_T_BOTMANCTL);
}

// In-flight accounting
//
// The barrier that guards a dlclose walks the task and curl queues and
// the bot registry (core/plugin.c, plugin_quiesce). A command handler
// is in none of them: the task's own callback is cmd_task_cb, which
// lives in core, and cmd_dispatch_as runs the handler with no task at
// all. So the three dispatchers below record the handler themselves,
// and cmd_inflight_owned() answers for the mapping it lives in.

static void
cmd_inflight_enter(cmd_inflight_t *node, cmd_cb_t cb, const char *name)
{
  node->cb = cb;
  strlcpy(node->name, name != NULL ? name : "(unnamed)", sizeof(node->name));

  pthread_mutex_lock(&cmd_inflight_mutex);
  node->next        = cmd_inflight_list;
  cmd_inflight_list = node;
  pthread_mutex_unlock(&cmd_inflight_mutex);
}

static void
cmd_inflight_leave(cmd_inflight_t *node)
{
  cmd_inflight_t **pp;

  pthread_mutex_lock(&cmd_inflight_mutex);

  for(pp = &cmd_inflight_list; *pp != NULL; pp = &(*pp)->next)
  {
    if(*pp != node)
      continue;

    *pp = node->next;
    break;
  }

  pthread_mutex_unlock(&cmd_inflight_mutex);
}

uint32_t
cmd_inflight_owned(uintptr_t lo, uintptr_t hi, char *out, size_t out_cap)
{
  uint32_t n = 0;

  if(out != NULL && out_cap > 0)
    out[0] = '\0';

  if(lo >= hi)
    return(0);

  pthread_mutex_lock(&cmd_inflight_mutex);

  for(const cmd_inflight_t *c = cmd_inflight_list; c != NULL; c = c->next)
  {
    uintptr_t addr = (uintptr_t)fn_addr(&c->cb);

    if(addr < lo || addr >= hi)
      continue;

    if(n == 0 && out != NULL && out_cap > 0)
      strlcpy(out, c->name, out_cap);

    n++;
  }

  pthread_mutex_unlock(&cmd_inflight_mutex);
  return(n);
}

// A dispatched command outlives the delivery that produced it — the
// message is copied by value and the callback runs on a task thread —
// so the copy carries its own reference to the originating method
// instance. Without it, a `/plugin reload` between dispatch and reply
// unregisters the instance the reply is about to be sent on.
static void
cmd_task_data_free(cmd_task_data_t *d)
{
  method_release(d->msg.inst);
  mem_free(d);
}

// Task callback for async command execution. Parses args if the command
// has an arg spec, then invokes the command callback.
static void
cmd_task_cb(task_t *t)
{
  cmd_task_data_t *d = (cmd_task_data_t *)t->data;
  const char      *uname;
  bool             admin;
  bool             creds;
  cmd_inflight_t   node;

  cmd_ctx_t ctx = {
    .bot      = d->bot,
    .msg      = &d->msg,
    .args     = d->args,
    .username = d->username[0] != '\0' ? d->username : NULL,
    .parsed   = NULL,
    .data     = d->cb_data,
    .name     = d->name,
    .feat     = d->feat,
  };

  // Opens before the parse, not before the call: arg_desc is the
  // plugin's too, and 4 of the 53 plugin descriptor tables name a
  // validator cmd_parse_args reaches through.
  cmd_inflight_enter(&node, d->cb, d->name);

  // Pre-parse and validate arguments if the command has an arg spec.
  cmd_args_t parsed;

  if(d->arg_desc != NULL && d->arg_count > 0)
  {
    if(!cmd_parse_args(d->args, d->arg_desc, d->arg_count,
        d->arg_bufs, &parsed, &ctx, d->usage))
    {
      cmd_task_data_free(d);
      cmd_inflight_leave(&node);
      t->state = TASK_ENDED;
      return;
    }

    ctx.parsed = &parsed;
  }

  uname = (d->username[0] != '\0') ? d->username : NULL;
  admin = cmd_caller_is_admin(d->bot, uname);
  creds = cmd_creds_visible(d->msg.inst, admin);

  if(creds)
    kv_admin_context_set(true);

  d->cb(&ctx);

  if(creds)
    kv_admin_context_set(false);

  cmd_task_data_free(d);
  cmd_inflight_leave(&node);

  t->state = TASK_ENDED;
}

// Command dispatch

// Dispatch a message as a potential command for a bot instance. Parses
// the prefix and command name, checks permissions, and submits a task
// for async execution.
// returns: SUCCESS if dispatched, FAIL if not a command or denied

// Unified permission formula — single source of truth. Shared by
// cmd_dispatch, cmd_dispatch_as, and help visibility.
static bool check_permission(namespace_t *ns, const char *username,
    const char *req_group, uint16_t req_level);

// Pure predicate form of the cmd_dispatch gate. Mirrors the method-type
// / scope / group+level checks cmd_dispatch applies, but emits no log
// line and sends no reply — callers (NL bridge preflight, prompt
// command-block filter) use this to decide silently whether a command
// would be accepted. cmd_dispatch itself keeps its in-place denial
// replies so anonymous users typing a gated command still get the
// specific error messages; the three predicates here are the
// predicate-only twin of that flow.
bool
cmd_permits(bot_inst_t *inst, const method_msg_t *msg, const cmd_def_t *def)
{
  method_type_t inst_type;
  const char *username;
  char ubuf[NAMESPACE_USER_SZ];
  namespace_t   *ns;

  if(inst == NULL || msg == NULL || def == NULL)
    return(false);

  // Method-type gate: if the message carries a method instance, the
  // command's method mask must include that type. A NULL inst (synthetic
  // preflight with no wire-level method) skips this check, matching
  // cmd_dispatch's `inst_type != 0` guard.
  inst_type = (msg->inst != NULL)
      ? method_inst_type(msg->inst) : 0;

  if(inst_type != 0 && !(def->methods & inst_type))
    return(false);

  // Scope gate: CMD_SCOPE_PRIVATE means DM-only, CMD_SCOPE_PUBLIC means
  // channel-only, CMD_SCOPE_ANY always passes. The "no method instance"
  // branch matches cmd_dispatch, which only enforces scope when msg->inst
  // is non-NULL.
  if(def->scope != CMD_SCOPE_ANY && msg->inst != NULL)
  {
    bool is_public = (msg->channel[0] != '\0');

    if(def->scope == CMD_SCOPE_PRIVATE && is_public)
      return(false);

    if(def->scope == CMD_SCOPE_PUBLIC && !is_public)
      return(false);
  }

  // Permission gate: same formula as cmd_dispatch. Unauthenticated
  // callers are implicit members of "everyone" at level 0; authenticated
  // callers resolve through the bot's namespace.
  username = bot_identity_resolve(inst, msg->inst, msg->sender,
      msg->metadata, ubuf, sizeof(ubuf)) ? ubuf : NULL;
  ns       = (username != NULL) ? bot_get_namespace(inst) : NULL;

  return(check_permission(ns, username, def->group, def->level));
}

// Help interception — one answer to `--help`, on every surface

static const char *help_skip_ws(const char *p);

// Does `args` ask for help, rather than carry an argument?
//
// `--help` is unambiguous — nothing in this tree takes it as a value —
// so it counts wherever the argument list opens with it. `-h` and the
// bare word `help` are not: `!weather -h Cincinnati` is an hourly
// forecast and `!ask help me finish this` is a question. Those two
// count only when they are the whole argument list, which is what makes
// the interception safe to run on every command rather than the handful
// that thought to check.
static bool
args_ask_for_help(const char *args)
{
  if(args == NULL)
    return(false);

  if(strncmp(args, "--help", 6) == 0
      && (args[6] == '\0' || args[6] == ' ' || args[6] == '\t'))
    return(true);

  if(strncmp(args, "-h", 2) == 0 && help_skip_ws(args + 2)[0] == '\0')
    return(true);

  return(strncasecmp(args, "help", 4) == 0
      && help_skip_ws(args + 4)[0] == '\0');
}

// The resolved command's path in the space-delimited form /help parses
// back — "show feature" for the leaf `feature`. def_path_locked already
// walks the parent chain for the slash-joined registration form; the
// separator is the only difference between them, and rewriting it is
// cheaper than a second walk that could drift from the first.
// Caller must hold cmd_mutex.
static void
help_path_locked(const cmd_def_t *d, char *out, size_t sz)
{
  def_path_locked(d, out, sz);

  for(char *p = out; *p != '\0'; p++)
  {
    if(*p == '/')
      *p = ' ';
  }
}

// Answer a help request with the help system's own output, so that
// `show feature --help` and `help show feature` cannot drift apart.
// `path` is a resolved command path; cmd_mutex must NOT be held.
//
// `inst` and `ns` are the two ways a caller's identity gets resolved
// and every caller has exactly one of them: a bot to reach through, or
// a namespace handed over because there is no bot. See ctx_namespace.
//
// The callback is core's own `cmd_builtin_help`, which is why it is
// invoked with no in-flight record: there is no mapping here that can
// go away underneath it.
// returns: SUCCESS, or FAIL when no `help` command is registered
static bool
help_redirect(const char *path, bot_inst_t *inst, namespace_t *ns,
    const method_msg_t *msg, const char *username)
{
  cmd_def_t *help_cmd;
  cmd_cb_t   cb;
  void      *data;
  cmd_ctx_t  ctx;

  pthread_mutex_lock(&cmd_mutex);
  help_cmd = def_find_locked("help");

  if(help_cmd == NULL || help_cmd->cb == NULL)
  {
    pthread_mutex_unlock(&cmd_mutex);

    return(FAIL);
  }

  cb   = help_cmd->cb;
  data = help_cmd->data;
  pthread_mutex_unlock(&cmd_mutex);

  ctx = (cmd_ctx_t){
    .bot      = inst,
    .ns       = ns,
    .msg      = msg,
    .args     = path,
    .username = username,
    .parsed   = NULL,
    .data     = data,
    .name     = "help",
  };

  cb(&ctx);

  return(SUCCESS);
}

bool
cmd_dispatch(bot_inst_t *inst, const method_msg_t *msg)
{
  const char *prefix = NULL;
  cmd_set_t *s;
  size_t pfx_len;
  const char *start;
  char cmd_name[CMD_NAME_SZ] = {0};
  size_t i = 0;
  const char *args;
  cmd_def_t *d;
  method_type_t inst_type;
  cmd_cb_t cb;
  void *cb_data;
  uint16_t req_level;
  cmd_scope_t scope;
  char group[NAMESPACE_GROUP_SZ];
  const cmd_arg_desc_t *arg_desc;
  uint8_t arg_count;
  const char *usage;
  const cmd_feat_t *feat;
  const char *username;
  char ubuf[NAMESPACE_USER_SZ];
  namespace_t *ns_for_check;
  cmd_task_data_t *td;
  char task_name[TASK_NAME_SZ];
  task_t *t;

  if(inst == NULL || msg == NULL || msg->text[0] == '\0')
    return(FAIL);

  // Resolve per-method prefix from KV, falling back to bot-level prefix.
  // Must happen before taking the mutex (kv_get_str has its own locking).
  if(msg->inst != NULL)
  {
    const char *kind = method_inst_kind(msg->inst);
    const char *bname = bot_inst_name(inst);

    if(kind != NULL && bname != NULL)
    {
      const char *kv_pfx;

      kv_pfx = kv_get_bot_method_str(bname, kind, "prefix");

      if(kv_pfx != NULL && kv_pfx[0] != '\0')
        prefix = kv_pfx;
    }
  }

  pthread_mutex_lock(&cmd_mutex);

  // Fall back to bot-level prefix if per-method not available.
  s = set_find_locked(inst);

  if(prefix == NULL)
    prefix = (s != NULL) ? s->prefix : "!";

  pfx_len = strlen(prefix);

  // Check if message starts with the prefix.
  if(strncmp(msg->text, prefix, pfx_len) != 0)
  {
    pthread_mutex_unlock(&cmd_mutex);
    return(FAIL);
  }

  // Parse command name (characters after prefix, up to whitespace).
  start = msg->text + pfx_len;

  if(*start == '\0' || *start == ' ' || *start == '\t')
  {
    pthread_mutex_unlock(&cmd_mutex);
    return(FAIL);
  }

  while(start[i] != '\0' && start[i] != ' ' && start[i] != '\t'
      && i < CMD_NAME_SZ - 1)
  {
    cmd_name[i] = start[i];
    i++;
  }

  // Find the arguments (skip whitespace after command name).
  args = start + i;

  while(*args == ' ' || *args == '\t')
    args++;

  // Look up the command definition. Skip commands that are
  // subcommands — they are only reachable through their parent.
  d = def_find_locked(cmd_name);

  if(d == NULL || d->parent != NULL)
  {
    pthread_mutex_unlock(&cmd_mutex);
    return(FAIL);
  }

  // Resolve subcommand if the matched command has children.
  resolve_subcmd_locked(&d, &args);

  // A help request is answered by the help system, whatever this
  // command would have made of the token. See args_ask_for_help.
  if(args_ask_for_help(args))
  {
    char path[CMD_USAGE_SZ];

    help_path_locked(d, path, sizeof(path));
    pthread_mutex_unlock(&cmd_mutex);

    // The identity matters here: help hides what the caller may not
    // run, so an admin asking about a gated command has to be
    // recognised as one. The redirect predated the resolve and passed
    // NULL, which answered every operator as an anonymous one.
    username = bot_identity_resolve(inst, msg->inst, msg->sender,
        msg->metadata, ubuf, sizeof(ubuf)) ? ubuf : NULL;

    if(help_redirect(path, inst, NULL, msg, username) != SUCCESS)
      return(FAIL);

    __atomic_fetch_add(&cmd_stat_dispatches, 1, __ATOMIC_RELAXED);
    bot_inc_cmd_count(inst);

    return(SUCCESS);
  }

  // Method type check: reject if the command is not visible on this method.
  inst_type = method_inst_type(msg->inst);

  if(inst_type != 0 && !(d->methods & inst_type))
  {
    pthread_mutex_unlock(&cmd_mutex);
    return(FAIL);
  }

  // Copy what we need from the definition before releasing the lock.
  cb = d->cb;
  cb_data = d->data;
  req_level = d->level;
  scope = d->scope;
  memset(group, 0, sizeof(group));
  memcpy(group, d->group, NAMESPACE_GROUP_SZ);
  arg_desc = d->arg_desc;
  arg_count = d->arg_count;
  usage = d->usage;
  feat = d->feat;

  pthread_mutex_unlock(&cmd_mutex);

  // Permission checking (done outside lock).
  username = bot_identity_resolve(inst, msg->inst, msg->sender,
      msg->metadata, ubuf, sizeof(ubuf)) ? ubuf : NULL;

  // Scope enforcement: reject commands used in the wrong context.
  // Private-only commands must not be used in public channels, and
  // public-only commands must not be used in private messages.
  if(scope != CMD_SCOPE_ANY && msg->inst != NULL)
  {
    bool is_public = (msg->channel[0] != '\0');

    if(scope == CMD_SCOPE_PRIVATE && is_public)
    {
      const char *target = msg->channel;

      clam(CLAM_WARN, "cmd_dispatch",
          "'%s': denied '%s': reason=private_only "
          "[sender=%s source=%s]",
          bot_inst_name(inst), cmd_name,
          msg->sender, target);

      method_send(msg->inst, target,
          "This command can only be used in private messages.");
      __atomic_add_fetch(&cmd_stat_denials, 1, __ATOMIC_RELAXED);
      return(FAIL);
    }

    if(scope == CMD_SCOPE_PUBLIC && !is_public)
    {
      clam(CLAM_WARN, "cmd_dispatch",
          "'%s': denied '%s': reason=public_only "
          "[sender=%s source=private]",
          bot_inst_name(inst), cmd_name, msg->sender);

      method_send(msg->inst, msg->sender,
          "This command can only be used in public channels.");
      __atomic_add_fetch(&cmd_stat_denials, 1, __ATOMIC_RELAXED);
      return(FAIL);
    }
  }

  // Unified permission check: caller must be a member of the required
  // group at >= required level. Authenticated callers resolve through
  // the bot's namespace; unauthenticated callers are implicit members of
  // "everyone" at level 0. The owner principal has no special path —
  // @owner passes because namespace instantiation seeds membership in all
  // default groups at max level.
  ns_for_check = (username != NULL) ? bot_get_namespace(inst) : NULL;
  if(!check_permission(ns_for_check, username, group, req_level))
  {
    const char *reason;
    if(username == NULL)                  reason = "not_authenticated";
    else if(ns_for_check == NULL)         reason = "no_namespace";
    else                                  reason = "not_in_group_or_level";

    clam(CLAM_WARN, "cmd_dispatch",
        "'%s': denied '%s': reason=%s "
        "(group '%s' need level %u) "
        "[sender=%s user=%s host=%s source=%s]",
        bot_inst_name(inst), cmd_name, reason, group,
        (unsigned)req_level,
        msg->sender, username != NULL ? username : "(anon)",
        msg->metadata[0] != '\0' ? msg->metadata : "n/a",
        msg->channel[0] != '\0' ? msg->channel : "private");

    if(msg->inst != NULL)
    {
      const char *target = msg->channel[0] != '\0'
          ? msg->channel : msg->sender;
      method_send(msg->inst, target, "Permission denied.");
    }

    __atomic_add_fetch(&cmd_stat_denials, 1, __ATOMIC_RELAXED);
    return(FAIL);
  }

  // Build task data.
  td = mem_alloc("cmd", "task_data", sizeof(*td));
  memset(td, 0, sizeof(*td));
  td->cb = cb;
  td->cb_data = cb_data;
  td->bot = inst;
  memcpy(&td->msg, msg, sizeof(method_msg_t));
  method_hold(td->msg.inst);
  strlcpy(td->args, args, METHOD_TEXT_SZ);

  // td is zeroed above, so copying just the characters terminates the
  // field for free — and skips strncpy's zero-fill of the whole buffer
  // on a path every command takes.
  if(username != NULL)
    memcpy(td->username, username, strnlen(username, NAMESPACE_USER_SZ - 1));

  td->arg_desc  = arg_desc;
  td->arg_count = arg_count;
  td->usage     = usage;
  td->feat      = feat;
  strlcpy(td->name, cmd_name, sizeof(td->name));

  // Submit task.
  snprintf(task_name, sizeof(task_name), "cmd:%s", cmd_name);

  // The lane, not the priority, is what keeps a command answerable: a
  // priority orders the queue and a queue is no use with every worker
  // parked in a DNS lookup. Set before submit — a submitted task may
  // already have run and been freed (task.h).
  t = task_create(task_name, TASK_THREAD, 128, cmd_task_cb, td);
  t->lane = TASK_INTERACTIVE;
  task_submit(t);

  __atomic_add_fetch(&cmd_stat_dispatches, 1, __ATOMIC_RELAXED);

  // Per-bot mirror of the process-wide counter above. Counted here, at
  // the point of actual dispatch, so denials and unknown verbs stay out
  // of it — core's deliver path can't make this call because only the
  // cmd layer knows a line became a command.
  bot_inc_cmd_count(inst);

  clam(CLAM_DEBUG, "cmd_dispatch",
      "'%s': dispatched '%s' from %s on %s",
      bot_inst_name(inst), cmd_name,
      msg->sender, method_inst_name(msg->inst));
  return(SUCCESS);
}

// Reply sinks

uint64_t
cmd_sink_register(cmd_sink_fn_t fn, void *data)
{
  cmd_sink_t *s;
  uint64_t    id;

  if(fn == NULL)
    return(0);

  s = mem_alloc("cmd", "sink", sizeof(*s));

  pthread_mutex_lock(&cmd_sink_mutex);
  id        = cmd_sink_next_id++;
  s->id     = id;
  s->fn     = fn;
  s->data   = data;
  s->next   = cmd_sinks;
  cmd_sinks = s;
  pthread_mutex_unlock(&cmd_sink_mutex);

  return(id);
}

void
cmd_sink_unregister(uint64_t id)
{
  cmd_sink_t *dead = NULL;

  if(id == 0)
    return;

  // Same window as cmd_unregister_path: a plugin retracts its sinks
  // from stop() (main.c step 2), by which point cmd_exit() has already
  // freed the registry and destroyed cmd_sink_mutex.
  if(!cmd_ready)
    return;

  pthread_mutex_lock(&cmd_sink_mutex);

  for(cmd_sink_t **pp = &cmd_sinks; *pp != NULL; pp = &(*pp)->next)
  {
    if((*pp)->id == id)
    {
      dead = *pp;
      *pp  = dead->next;
      break;
    }
  }

  pthread_mutex_unlock(&cmd_sink_mutex);

  if(dead != NULL)
    mem_free(dead);
}

bool
cmd_sink_deliver(uint64_t id, const char *line, cmd_result_t result)
{
  bool diverted = false;

  if(id == 0 || line == NULL)
    return(false);

  pthread_mutex_lock(&cmd_sink_mutex);

  for(cmd_sink_t *s = cmd_sinks; s != NULL; s = s->next)
  {
    if(s->id == id)
    {
      // Invoked under the lock on purpose: unregistration cannot
      // complete while a delivery is inside the callback, so after
      // cmd_sink_unregister returns the owner may tear down whatever
      // `data` points at with no callback in flight.
      s->fn(s->data, line, result);
      diverted = true;
      break;
    }
  }

  pthread_mutex_unlock(&cmd_sink_mutex);

  return(diverted);
}

// Reply helper

// The handler holds its ctx const — core owns the struct (it is an
// automatic in cmd_dispatch_run) and this is the one place that writes
// through it, so the cast lives here instead of at 17 plugin call sites.
void
cmd_result_set(const cmd_ctx_t *ctx, cmd_result_t result)
{
  if(ctx == NULL)
    return;

  ((cmd_ctx_t *)ctx)->result = result;
}

// A reply may be minutes younger than the message that asked for it: an
// async command copies the whole method_msg_t and answers once its HTTP
// round trip lands, by which time a `/plugin reload irc` can have
// unregistered the instance the copy points at. So the send resolves by
// NAME (method.h §method_msg_t) — the copy holds no lifetime, and an
// instance that has gone away answers NULL here instead of a freed
// pointer's driver.
bool
cmd_reply(const cmd_ctx_t *ctx, const char *text)
{
  const char    *target;
  method_inst_t *inst;
  bool           rc;

  if(ctx == NULL || text == NULL)
    return(FAIL);

  if(ctx->msg == NULL || ctx->msg->inst_name[0] == '\0')
    return(FAIL);

  // Reply-sink divert: a registered collector owns this command's
  // output. A stale id (owner already unregistered) falls through to
  // the wire, so a collector torn down mid-flight degrades to normal
  // delivery rather than silence.
  if(ctx->msg->reply_sink_id != 0
      && cmd_sink_deliver(ctx->msg->reply_sink_id, text, ctx->result))
    return(SUCCESS);

  inst = method_find(ctx->msg->inst_name);

  if(inst == NULL)
    return(FAIL);

  // A driver-private route outranks both, and only a driver that
  // serves more than one session ever sets one: it is the difference
  // between naming the session that asked and naming whoever the
  // driver is serving at the instant the answer exists.
  if(ctx->msg->reply_route[0] != '\0')
    target = ctx->msg->reply_route;

  else if(ctx->msg->channel[0] != '\0')
    target = ctx->msg->channel;

  else
    target = ctx->msg->sender;

  rc = method_send(inst, target, text);

  method_release(inst);

  return(rc);
}

// Every site that rendered this inline sized its buffer off CMD_USAGE_SZ
// and cut whatever ran past it without a word -- wiki's grammar line lost
// its last clause that way (#75). The stack path covers every usage in
// the tree; the heap path is what makes the cut impossible rather than
// merely unlikely.
void
cmd_reply_lines(const cmd_ctx_t *ctx, const char *text)
{
  size_t len;
  char  *buf;
  char  *line;
  char  *nl;

  if(ctx == NULL || text == NULL || text[0] == '\0')
    return;

  len = strlen(text);
  buf = mem_alloc("cmd", "reply_lines", len + 1);
  memcpy(buf, text, len + 1);

  for(line = buf; (nl = strchr(line, '\n')) != NULL; line = nl + 1)
  {
    *nl = '\0';
    cmd_reply(ctx, line);
  }

  if(*line != '\0')
    cmd_reply(ctx, line);

  mem_free(buf);
}

void
cmd_reply_usage(const cmd_ctx_t *ctx, const char *usage)
{
  char   stack[CMD_USAGE_SZ + 16];
  size_t ulen;

  if(ctx == NULL || usage == NULL || usage[0] == '\0')
    return;

  ulen = strlen(usage);

  // The heap line is assembled by length rather than by strlcpy: the
  // size gcc can prove about it spans the whole size_t range, and its
  // access attribute on strlcpy reads that as a possible null
  // destination (-Wnonnull, ASan builds only). We hold the pointer and
  // the length here, so the length-taking call is the right one anyway.
  if(ulen + sizeof(CMD_USAGE_PREFIX) > sizeof stack)
  {
    char *heap = mem_alloc("cmd", "usage_line", ulen + sizeof(CMD_USAGE_PREFIX));

    memcpy(heap, CMD_USAGE_PREFIX, sizeof(CMD_USAGE_PREFIX) - 1);
    memcpy(heap + sizeof(CMD_USAGE_PREFIX) - 1, usage, ulen + 1);
    cmd_reply(ctx, heap);
    mem_free(heap);

    return;
  }

  strlcpy(stack, CMD_USAGE_PREFIX, sizeof stack);
  strlcat(stack, usage, sizeof stack);
  cmd_reply(ctx, stack);
}

// The four misc toys each wrote this out, and the wording drifted between
// them; the fixed half now lives in the declaration where it can be read
// beside the command it speaks for.
void
cmd_reply_voiced(const cmd_ctx_t *ctx, const char *plain, const char *facts)
{
  char instruction[CMD_VOICE_INSTRUCTION_SZ];
  char key[CMD_FEAT_KEY_SZ];

  if(ctx == NULL || plain == NULL)
    return;

  if(ctx->feat == NULL || (ctx->feat->features & CMD_FEAT_VOICE) == 0
      || ctx->name == NULL)
  {
    cmd_reply(ctx, plain);
    return;
  }

  cmd_feat_voice_key(ctx->name, key, sizeof key);

  if(kv_get_uint(key) == 0)
  {
    cmd_reply(ctx, plain);
    return;
  }

  // What happened, then what to do about it. persona_reply labels
  // `plain` as the tool's own output and prepends this, so anything
  // already legible there is repetition rather than context — which is
  // why `facts` is optional and most callers pass NULL.
  if(facts != NULL && facts[0] != '\0')
    snprintf(instruction, sizeof instruction, "%s %s", facts,
        ctx->feat->voice_framing);
  else
    strlcpy(instruction, ctx->feat->voice_framing, sizeof instruction);

  // False means the mind declined and owes nothing, so the line is ours
  // to send. True means it will speak, including on its own failure.
  // No tail: a toy's result IS its sentence, so there is no half of the
  // line the mind must be kept away from. A surface with a structured
  // value to protect passes one (include/bot.h).
  if(!bot_persona_reply(ctx, instruction, plain, NULL))
    cmd_reply(ctx, plain);
}

bool
cmd_feat_voice_key_of(const cmd_def_t *def, char *buf, size_t cap)
{
  if(buf == NULL || cap == 0)
    return(false);

  buf[0] = '\0';

  if(def == NULL || def->feat == NULL
      || (def->feat->features & CMD_FEAT_VOICE) == 0)
    return(false);

  cmd_feat_voice_key(def->name, buf, cap);
  return(true);
}

bool
cmd_reply_table_head(const cmd_ctx_t *ctx, const char *head)
{
  char   rule[DISPLAY_RULE_SZ(CMD_TABLE_COLS_MAX)];
  size_t indent = strspn(head, " ");
  bool   ok;

  ok = cmd_reply(ctx, head);

  // The rule inherits the header's own margin, then runs the width the
  // header occupies — markers excluded, since they take no columns.
  snprintf(rule, sizeof(rule), "%.*s", (int)indent, head);
  display_rule(rule, sizeof(rule), (int)(display_vis_len(head) - indent));

  return(cmd_reply(ctx, rule) && ok);
}

// Built-in commands

// Both /help listings — the root one and a command's children — draw
// this grid, so they are written once here rather than twice below.
// An absent abbreviation is a gray dash: the column is a fact about
// the command, and leaving it blank reads as a rendering slip.
//
// The COMMAND and ABBREV cells are as wide as their longest entry, not
// the 20 and 12 the description is fitted against: a bot reads this
// page through a 4 KiB capture, and `help -v show` spent a quarter of
// it on padding. The description keeps its fixed fit, so a narrower
// listing is shorter rather than wider.
#define CMD_HELP_HEAD \
    "  " CLR_BOLD "%-*s %-*s DESCRIPTION" CLR_RESET
#define CMD_HELP_ROW \
    "  " CLR_CYAN "%-*s" CLR_RESET " " CLR_GRAY "%-*s" CLR_RESET " %s"

// What the row costs before its description starts: two of indent, the
// twenty-column COMMAND cell, the twelve-column ABBREV cell, and the
// space after each. The description is what is left of DISPLAY_COLS.
//
// A registered description is prose from whoever wrote the command and
// nothing bounded it: whenmoon's `market` and `download` run past two
// hundred columns, and the 256-byte line buffer below used to stop them
// mid-word. So the last cell is fitted rather than trusted. Its mark
// costs one column past `cols` (display.h) and a last cell has no
// padding to absorb it, hence the extra minus one here and under the
// argument form.
#define CMD_HELP_DESC_COLS  (DISPLAY_COLS - (2 + 20 + 1 + 12 + 1) - 1)

// The argument form's second line carries six of indent and nothing
// else, so it is fitted against the same rule.
#define CMD_HELP_ARGS_INDENT  "      "
#define CMD_HELP_ARGS_COLS \
    (DISPLAY_COLS - (int)(sizeof CMD_HELP_ARGS_INDENT - 1) - 1)

// The namespace a context's `username` is resolved against. Two
// dispatchers build a cmd_ctx and they come by it differently:
// cmd_dispatch has a bot and reaches through it, cmd_dispatch_as has no
// bot and is handed one, which it names on the context. Resolving that
// in one place is what stops the two drifting into different answers
// about the same caller — they did until featreq #82, where every
// command read as forbidden to a botmanctl session that had asserted
// any identity but @owner.
static namespace_t *
ctx_namespace(const cmd_ctx_t *ctx)
{
  if(ctx->ns != NULL)
    return(ctx->ns);

  return((ctx->bot != NULL) ? bot_get_namespace(ctx->bot) : NULL);
}

// Permission check: can the caller see this command in help listings?
static bool
help_check_access(const cmd_ctx_t *ctx, const cmd_def_t *d)
{
  // Method type filter.
  method_type_t mt = (ctx->msg != NULL && ctx->msg->inst != NULL)
      ? method_inst_type(ctx->msg->inst) : METHOD_T_ANY;
  if(mt != 0 && !(d->methods & mt))
    return(false);

  return(check_permission(ctx_namespace(ctx), ctx->username,
      d->group, d->level));
}

static const char *
help_skip_ws(const char *p)
{
  while(*p == ' ' || *p == '\t')
    p++;

  return(p);
}

// Does `s` name `path` again as a whole word — the second spelling of
// an alternation (`set kv <key> <value> | set kv --clear <key>`)? A
// substring test is wrong here: `user add <username> <password>` holds
// `user` inside `<username>`, and that kept the parent on its line.
static bool
help_names_path_again(const char *s, const char *path, size_t plen)
{
  for(const char *p = strstr(s, path); p != NULL; p = strstr(p + 1, path))
  {
    if((p == s || p[-1] == ' ') && (p[plen] == ' ' || p[plen] == '\0'))
      return(true);
  }

  return(false);
}

// The argument form of a child, as it should appear under its row: the
// child's own usage line with the parent path taken off the front, so
// that a listing already titled "subcommands of feature" does not
// repeat the word `feature` on every line.
//
// Returns NULL when there is nothing worth a second line — no usage
// string, or one that is just the verb with no arguments after it.
// That test is what keeps an argument-free listing (`plugin`, most of
// `show`) exactly as tall as it is today.
//
// Called under cmd_mutex; the result points into the caller-owned
// static usage string, which outlives the listing.
static const char *
help_arg_form(const cmd_def_t *c, const char *parent_path)
{
  const char *u = c->usage;
  size_t      plen;

  if(u == NULL || u[0] == '\0')
    return(NULL);

  plen = (parent_path != NULL) ? strlen(parent_path) : 0;

  // Only a genuine `<parent> ` prefix comes off, and only when the
  // parent path appears ONCE. A usage that spells an alternation out in
  // full — `set kv <key> <value> | set kv --clear <key>` — names the
  // parent again after the bar, and taking the front one off leaves a
  // line that is half a path and reads as a typo. Those are shown
  // whole; so is any usage written some other way.
  if(plen > 0 && strncmp(u, parent_path, plen) == 0 && u[plen] == ' ')
  {
    if(!help_names_path_again(u + plen, parent_path, plen))
      u += plen + 1;
  }

  u = help_skip_ws(u);

  // Past the verb, is there anything? strncmp rather than a scan for
  // the name: `status` must not match the `status` inside a longer
  // sibling's arguments.
  if(strncmp(u, c->name, strlen(c->name)) == 0)
  {
    const char *rest = help_skip_ws(u + strlen(c->name));

    if(*rest == '\0')
      return(NULL);
  }

  return(u);
}

// One visible command, snapshotted for a listing — a root in the
// index, a child in a subcommand table.
//
// A listing is collected under cmd_mutex and drawn without it —
// cmd_reply's delivery path re-enters the mutex, and a def can be
// unregistered the moment the lock is dropped. So every cell a row can
// draw is copied here, the description included: that one is a
// registrant's static string, and the registrant may be a plugin on its
// way out. `args` is empty when the row has no second line.
typedef struct
{
  char name[CMD_NAME_SZ];
  char abbrev[CMD_NAME_SZ];
  char desc[CMD_HELP_DESC_COLS * 4 + 8];
  char args[CMD_HELP_ARGS_COLS * 4 + 8];
} help_row_t;

static int
help_row_cmp(const void *a, const void *b)
{
  const help_row_t *ra = a;
  const help_row_t *rb = b;

  return(strcasecmp(ra->name, rb->name));
}

#define CMD_HELP_INDEX_INDENT  "  "

// Gutter between two name cells. Two columns is the narrowest gap that
// still reads as a gap when the names either side fill their cell.
#define CMD_HELP_INDEX_GAP  2

// How many homes `help <word>` lists for a word that is only a subcommand.
// `add` and `del` have a dozen each, and nobody asking for those bare
// wants them all.
#define CMD_HELP_ELSEWHERE_MAX  6

// Names only, in columns. The fill is row-major: on IRC each row is a
// separate message that can arrive on its own, so the alphabet has to
// read in the order the messages do, which is what rules out ls's
// down-then-across.
static void
help_index_columns(const cmd_ctx_t *ctx, const help_row_t *rows,
    uint32_t n)
{
  const int avail = DISPLAY_COLS - (int)(sizeof CMD_HELP_INDEX_INDENT - 1);
  int       width = 0;
  int       cols;
  uint32_t  i;

  for(i = 0; i < n; i++)
  {
    int len = (int)strlen(rows[i].name);

    if(len > width)
      width = len;
  }

  width += CMD_HELP_INDEX_GAP;
  cols   = (width <= avail) ? avail / width : 1;

  for(i = 0; i < n; i += (uint32_t)cols)
  {
    uint32_t end = i + (uint32_t)cols;
    uint32_t j;
    char     line[512];

    if(end > n)
      end = n;

    strlcpy(line, CMD_HELP_INDEX_INDENT, sizeof(line));

    for(j = i; j < end; j++)
    {
      char cell[CMD_NAME_SZ + 16];

      snprintf(cell, sizeof(cell), CLR_CYAN "%s" CLR_RESET, rows[j].name);

      // The last cell of a row has nothing to line up against, and
      // padding it would send trailing spaces down the wire.
      if(j + 1 < end)
        display_align_left(cell, sizeof(cell), width);

      display_cat(line, sizeof(line), cell);
    }

    cmd_reply(ctx, line);
  }
}

// Draw a snapshot as the grid: one row per command, and under it, when
// the command takes anything, the form it is typed in. The children
// table and `help --long` both draw this, so a root reads the way a
// child does.
static void
help_draw_grid(const cmd_ctx_t *ctx, const help_row_t *rows, uint32_t n)
{
  int name_w = (int)(sizeof "COMMAND" - 1);
  int abbr_w = (int)(sizeof "ABBREV" - 1);
  char head[128];
  uint32_t i;

  for(i = 0; i < n; i++)
  {
    int nl = (int)strlen(rows[i].name);
    int al = (int)strlen(rows[i].abbrev);

    if(nl > name_w)
      name_w = nl;

    if(al > abbr_w)
      abbr_w = al;
  }

  snprintf(head, sizeof(head), CMD_HELP_HEAD,
      name_w, "COMMAND", abbr_w, "ABBREV");
  cmd_reply_table_head(ctx, head);

  for(i = 0; i < n; i++)
  {
    char line[512];

    snprintf(line, sizeof(line), CMD_HELP_ROW,
        name_w, rows[i].name, abbr_w, rows[i].abbrev, rows[i].desc);
    cmd_reply(ctx, line);

    // The row says what the verb does; this says how to type it. It is
    // a second LINE rather than a fourth column because the grid above
    // already runs past DISPLAY_COLS on its longest descriptions, so
    // there is no width left to spend.
    if(rows[i].args[0] != '\0')
    {
      snprintf(line, sizeof(line),
          CMD_HELP_ARGS_INDENT CLR_GRAY "%s" CLR_RESET, rows[i].args);
      cmd_reply(ctx, line);
    }
  }
}

// Print child table for a command. Returns number of children shown.
//
// Names in columns by default, like the root index and for the same
// reason: `help show` was sixty lines on IRC, one message each. The
// described grid with argument lines is `verbose` — `help --long
// <command>`.
//
// Alphabetical, like the root index: a child is prepended to its
// parent's sibling chain at registration, so walking that chain hands
// out reverse registration order — `plugin` listed reload before load
// because load was declared first. The snapshot is what makes the sort
// possible, and it also closes the window the old walk left open, where
// the lock was dropped for each cmd_reply and `c->sibling` read back
// afterwards.
static uint32_t
help_show_children(const cmd_ctx_t *ctx, const cmd_def_t *d,
    const char *parent_path, bool verbose)
{
  help_row_t *rows;
  uint32_t    cap = 0;
  uint32_t    n   = 0;

  pthread_mutex_lock(&cmd_mutex);

  // Nothing may move the chain while the lock is held, so its length
  // bounds the snapshot exactly — the access filter only trims it.
  for(const cmd_def_t *c = d->children; c != NULL; c = c->sibling)
    cap++;

  if(cap == 0)
  {
    pthread_mutex_unlock(&cmd_mutex);

    return(0);
  }

  rows = mem_alloc("cmd", "help_children", (size_t)cap * sizeof(*rows));

  for(const cmd_def_t *c = d->children; c != NULL && n < cap;
      c = c->sibling)
  {
    const char *cargs;

    if(!help_check_access(ctx, c))
      continue;

    strlcpy(rows[n].name, c->name, sizeof(rows[n].name));
    strlcpy(rows[n].abbrev, (c->abbrev[0] != '\0') ? c->abbrev : "-",
        sizeof(rows[n].abbrev));
    display_fit((c->description != NULL) ? c->description : "",
        CMD_HELP_DESC_COLS, rows[n].desc, sizeof(rows[n].desc), "…");

    cargs = help_arg_form(c, parent_path);

    if(cargs != NULL)
      display_fit(cargs, CMD_HELP_ARGS_COLS, rows[n].args,
          sizeof(rows[n].args), "…");

    else
      rows[n].args[0] = '\0';

    n++;
  }

  pthread_mutex_unlock(&cmd_mutex);

  if(n == 0)
  {
    mem_free(rows);

    return(0);
  }

  qsort(rows, n, sizeof(*rows), help_row_cmp);

  if(verbose)
    help_draw_grid(ctx, rows, n);

  else
    help_index_columns(ctx, rows, n);

  mem_free(rows);

  return(n);
}

// May the caller read configuration through /help kv? It prints a key's
// live value, so it answers to exactly the gate `show kv` does — read off
// that registration rather than restated, so the two cannot drift apart.
// A `show kv` that is not registered admits nobody.
static bool
help_kv_permitted(const cmd_ctx_t *ctx)
{
  cmd_def_t *show;
  cmd_def_t *kv;
  bool       ok = false;

  pthread_mutex_lock(&cmd_mutex);
  show = def_find_locked("show");
  kv   = (show != NULL) ? def_find_child_locked(show, "kv") : NULL;

  if(kv != NULL)
    ok = help_check_access(ctx, kv);

  pthread_mutex_unlock(&cmd_mutex);

  return(ok);
}

// /help kv [name] — display help text for a KV configuration key.
static void
cmd_help_kv(const cmd_ctx_t *ctx, const char *name)
{
  const char *type_name;
  const char *help;
  char val_buf[KV_STR_SZ];
  char line[512];

  if(!help_kv_permitted(ctx))
  {
    cmd_result_set(ctx, CMD_RESULT_DENIED);
    cmd_reply(ctx, "help kv: configuration keys are for administrators");
    return;
  }

  if(name[0] == '\0')
  {
    cmd_result_set(ctx, CMD_RESULT_REFUSED);
    cmd_reply(ctx, "usage: help kv <key>");
    cmd_reply(ctx, "Show the description and type of a configuration key.");
    return;
  }

  type_name = kv_get_type_name(name);

  if(type_name == NULL)
  {
    char buf[KV_KEY_SZ + 32];
    snprintf(buf, sizeof(buf), "unknown key: %s", name);
    cmd_reply(ctx, buf);
    return;
  }

  help = kv_get_help(name);

  snprintf(line, sizeof(line), "key:  %s", name);
  cmd_reply(ctx, line);

  snprintf(line, sizeof(line), "type: %s", type_name);
  cmd_reply(ctx, line);

  if(kv_get_val_str(name, val_buf, sizeof(val_buf)) == SUCCESS)
  {
    snprintf(line, sizeof(line), "val:  %s", val_buf);
    cmd_reply(ctx, line);
  }

  cmd_reply(ctx, "");

  if(help != NULL && help[0] != '\0')
    cmd_reply_lines(ctx, help);

  else
    cmd_reply(ctx, "(no description available)");
}

// The command index — every root command the caller may see, in one
// alphabetical listing, in either of two shapes.
//
// The long shape is the grid above, one command per line with its
// description and, under a command that takes anything, the form it is
// typed in (featreq #111). That is a fine reference on a terminal and a
// flood on IRC, where sixty lines answer "what can you do?" one message
// at a time; so the default shape is the names alone, packed into as
// many columns as DISPLAY_COLS affords, and `--long` asks for the
// other. `help <command>` lists its subcommands the same two ways.

// Snapshot every root command the caller may see, alphabetically.
//
// On a non-zero return, *out is a mem_alloc'd array the caller frees;
// on zero it is NULL and there is nothing to free.
static uint32_t
help_collect_roots(const cmd_ctx_t *ctx, help_row_t **out)
{
  help_row_t *rows;
  uint32_t    cap;
  uint32_t    n = 0;

  pthread_mutex_lock(&cmd_mutex);

  // Every root command is a def, so the registry's own count bounds the
  // listing — and nothing may move it while the lock is held.
  cap = cmd_def_count;

  if(cap == 0)
  {
    pthread_mutex_unlock(&cmd_mutex);
    *out = NULL;

    return(0);
  }

  rows = mem_alloc("cmd", "help_index", (size_t)cap * sizeof(*rows));

  for(cmd_def_t *d = cmd_list; d != NULL && n < cap; d = d->next)
  {
    const char *dargs;

    if(d->parent != NULL || !help_check_access(ctx, d))
      continue;

    strlcpy(rows[n].name, d->name, sizeof(rows[n].name));
    strlcpy(rows[n].abbrev, (d->abbrev[0] != '\0') ? d->abbrev : "-",
        sizeof(rows[n].abbrev));
    display_fit((d->description != NULL) ? d->description : "",
        CMD_HELP_DESC_COLS, rows[n].desc, sizeof(rows[n].desc), "…");

    // Only the long shape draws it, but the names-only shape is the
    // same snapshot and the fit is cheap beside a reply per line.
    dargs = help_arg_form(d, NULL);

    if(dargs != NULL)
      display_fit(dargs, CMD_HELP_ARGS_COLS, rows[n].args,
          sizeof(rows[n].args), "…");

    else
      rows[n].args[0] = '\0';

    n++;
  }

  pthread_mutex_unlock(&cmd_mutex);

  if(n == 0)
  {
    mem_free(rows);
    *out = NULL;

    return(0);
  }

  qsort(rows, n, sizeof(*rows), help_row_cmp);
  *out = rows;

  return(n);
}

static void
help_show_index(const cmd_ctx_t *ctx, bool verbose)
{
  help_row_t *rows;
  uint32_t    n = help_collect_roots(ctx, &rows);
  char        line[64];

  cmd_reply(ctx, CLR_BOLD CLR_CYAN "Available commands" CLR_RESET);

  if(n == 0)
  {
    cmd_reply(ctx, CLR_GRAY "none" CLR_RESET);

    return;
  }

  if(verbose)
    help_draw_grid(ctx, rows, n);

  else
    help_index_columns(ctx, rows, n);

  snprintf(line, sizeof(line), CLR_GRAY "%u command%s" CLR_RESET,
      n, (n == 1) ? "" : "s");
  cmd_reply(ctx, line);

  cmd_reply(ctx, verbose
      ? CLR_GRAY "Use " CLR_RESET "help <command>"
        CLR_GRAY " for detailed information." CLR_RESET
      : CLR_GRAY "Use " CLR_RESET "help <command>"
        CLR_GRAY " for detail, or " CLR_RESET "help --long"
        CLR_GRAY " for descriptions and arguments." CLR_RESET);

  mem_free(rows);
}

// The verbose flag taken off the front of `args`, in any of its three
// spellings. Returns what follows it — the empty string when the flag
// was the whole line — or NULL when there is no flag to take.
static const char *
help_take_verbose(const char *args)
{
  static const char *const flags[] = { "-v", "--verbose", "--long" };
  size_t i;

  for(i = 0; i < sizeof(flags) / sizeof(flags[0]); i++)
  {
    size_t len = strlen(flags[i]);

    if(strncmp(args, flags[i], len) == 0
        && (args[len] == '\0' || args[len] == ' ' || args[len] == '\t'))
      return(help_skip_ws(args + len));
  }

  return(NULL);
}

// The command named the way it is typed rather than registered:
// `!imagine` on a bot whose prefix is `!`, or `/imagine` the way the
// NL bridge and the console spell it. People ask about a command as
// they would run it, and the bot relaying their question does too, so
// /help takes either form and resolves the bare name behind it.
// cmd_mutex must NOT be held — cmd_get_prefix takes it.
static const char *
help_strip_prefix(const cmd_ctx_t *ctx, const char *args)
{
  const char *prefix = cmd_get_prefix(ctx->bot);
  size_t      len    = strlen(prefix);

  if(len > 0 && strncmp(args, prefix, len) == 0)
    return(args + len);

  if(args[0] == '/')
    return(args + 1);

  return(args);
}

// `args` names no root command. It may still name subcommands: `hush` is
// only ever `bot <name> hush`, yet a bot can be asked for it by that word
// alone. Say where each one lives. A verb is typed through its parents,
// so one behind a parent the caller may not run stays unknown to them.
// cmd_mutex must NOT be held.
static void
help_unknown(const cmd_ctx_t *ctx, const char *args)
{
  char        paths[CMD_HELP_ELSEWHERE_MAX][CMD_USAGE_SZ];
  const char *usages[CMD_HELP_ELSEWHERE_MAX];
  char        line[CMD_USAGE_SZ * 2 + 64];
  uint32_t    n = 0;

  pthread_mutex_lock(&cmd_mutex);

  for(const cmd_def_t *d = cmd_list;
      d != NULL && n < CMD_HELP_ELSEWHERE_MAX; d = d->next)
  {
    const cmd_def_t *up = d;

    if(d->parent == NULL || strcasecmp(d->name, args) != 0)
      continue;

    while(up != NULL && help_check_access(ctx, up))
      up = up->parent;

    if(up != NULL)
      continue;

    def_path_locked(d, paths[n], sizeof(paths[n]));

    // help takes the path the way a person types it.
    for(char *c = paths[n]; *c != '\0'; c++)
      if(*c == '/')
        *c = ' ';

    usages[n] = d->usage;
    n++;
  }

  pthread_mutex_unlock(&cmd_mutex);

  if(n == 0)
  {
    snprintf(line, sizeof(line), "unknown command: %s", args);
    cmd_reply(ctx, line);
    return;
  }

  snprintf(line, sizeof(line), "%s is not a command on its own:", args);
  cmd_reply(ctx, line);

  for(uint32_t i = 0; i < n; i++)
  {
    snprintf(line, sizeof(line),
        "  %.*s  " CLR_GRAY "(help %.*s)" CLR_RESET, CMD_USAGE_SZ - 1,
        usages[i] != NULL ? usages[i] : paths[i], CMD_USAGE_SZ - 1,
        paths[i]);
    cmd_reply(ctx, line);
  }
}

// Built-in: help -- list all available commands, or show verbose help
// for a specific command.
//
// Usage:
//   /help              -- list all root commands, names only
//   /help --long       -- that list with abbreviations, descriptions
//                         and argument forms
//   /help <command>    -- show usage and subcommands
//   /help -v <cmd>     -- verbose help (description + help_long)
//   /help kv <key>     -- show help for a KV configuration key
static void
cmd_builtin_help(const cmd_ctx_t *ctx)
{
  const char *args;
  const char *after_flag;
  const char *hp;
  const char *rest;
  cmd_def_t *d;
  cmd_help_extender_t ext;
  const char *usage;
  const char *description;
  const char *help_long;
  bool has_children;
  char cmd_path[CMD_USAGE_SZ] = {0};
  size_t hi = 0;
  bool verbose = false;

  args = help_skip_ws((ctx->args != NULL) ? ctx->args : "");

  after_flag = help_take_verbose(args);

  if(after_flag != NULL)
  {
    verbose = true;
    args    = after_flag;
  }

  // Nothing named: the index, in whichever shape the flag asked for.
  if(args[0] == '\0')
  {
    help_show_index(ctx, verbose);

    return;
  }

  // Special case: /help kv <name> — show KV help text.
  if(strncasecmp(args, "kv", 2) == 0
      && (args[2] == '\0' || args[2] == ' ' || args[2] == '\t'))
  {
    const char *kv_args = args + 2;

    while(*kv_args == ' ' || *kv_args == '\t')
      kv_args++;

    cmd_help_kv(ctx, kv_args);
    return;
  }

  // Resolve command path (e.g., "bot add" -> root "bot", child "add").
  args = help_strip_prefix(ctx, args);
  hp   = args;

  while(hp[hi] != '\0' && hp[hi] != ' ' && hp[hi] != '\t'
      && hi < CMD_NAME_SZ - 1)
  {
    cmd_path[hi] = hp[hi];
    hi++;
  }

  rest = hp + hi;
  while(*rest == ' ' || *rest == '\t')
    rest++;

  pthread_mutex_lock(&cmd_mutex);
  d = def_find_locked(cmd_path);

  if(d == NULL || d->parent != NULL)
  {
    pthread_mutex_unlock(&cmd_mutex);
    help_unknown(ctx, args);
    return;
  }

  // Resolve subcommand path, building full path string.
  while(d->children != NULL && rest[0] != '\0')
  {
    char tok[CMD_NAME_SZ] = {0};
    size_t ti = 0;
    cmd_def_t *child;
    size_t plen;

    while(rest[ti] != '\0' && rest[ti] != ' ' && rest[ti] != '\t'
        && ti < CMD_NAME_SZ - 1)
    {
      tok[ti] = rest[ti];
      ti++;
    }

    child = def_find_child_locked(d, tok);
    if(child == NULL)
      break;

    plen = strlen(cmd_path);
    if(plen + 1 + ti < sizeof(cmd_path))
    {
      cmd_path[plen] = ' ';
      memcpy(cmd_path + plen + 1, tok, ti);
      cmd_path[plen + 1 + ti] = '\0';
    }

    d = child;
    rest += ti;
    while(*rest == ' ' || *rest == '\t')
      rest++;
  }

  // The listings omit a command the caller may not run; the detail view
  // must answer the same way, or /help <cmd> reports the existence,
  // usage and subcommand tree of everything it hides. Unknown and
  // forbidden read alike on purpose.
  if(!help_check_access(ctx, d))
  {
    char buf[CMD_NAME_SZ + 32];
    pthread_mutex_unlock(&cmd_mutex);
    snprintf(buf, sizeof(buf), "unknown command: %s", args);
    cmd_reply(ctx, buf);
    return;
  }

  // If the command has a help extender, delegate to it. This handles
  // both trailing tokens (e.g. /help show bot pacman llm personas)
  // and bare invocations (e.g. /help show bot) where the extender
  // can list dynamic verbs that aren't in the static child tree.
  // Asked about the command itself (no deeper token), -v still owes its
  // own description and page first: the extender only knows the verbs.
  ext = d->help_ext;
  if(ext != NULL)
  {
    const char *usage_copy = d->usage;

    description = d->description;
    help_long = d->help_long;
    pthread_mutex_unlock(&cmd_mutex);

    cmd_reply_usage(ctx, usage_copy);

    if(verbose && *rest == '\0')
    {
      if(description != NULL && description[0] != '\0')
        cmd_reply(ctx, description);

      if(help_long != NULL && help_long[0] != '\0')
      {
        cmd_reply(ctx, "");
        cmd_reply_lines(ctx, help_long);
      }
    }

    ext(ctx, rest);
    return;
  }

  // Copy fields while holding the lock.
  usage = d->usage;
  description = d->description;
  help_long = d->help_long;
  has_children = (d->children != NULL);

  pthread_mutex_unlock(&cmd_mutex);

  // Always show usage line.
  cmd_reply_usage(ctx, usage);

  if(verbose)
  {
    if(description != NULL && description[0] != '\0')
      cmd_reply(ctx, description);

    if(help_long != NULL && help_long[0] != '\0')
    {
      cmd_reply(ctx, "");
      cmd_reply_lines(ctx, help_long);
    }
  }

  // Show child table.
  if(has_children)
  {
    char shdr[CMD_USAGE_SZ + 32];
    char hint[CMD_USAGE_SZ + 96];
    char count_buf[32];
    uint32_t child_count;

    cmd_reply(ctx, "");

    snprintf(shdr, sizeof(shdr), "subcommands of %s:", cmd_path);
    cmd_reply(ctx, shdr);

    child_count = help_show_children(ctx, d, cmd_path, verbose);

    snprintf(count_buf, sizeof(count_buf), "%u subcommand(s)", child_count);
    cmd_reply(ctx, count_buf);

    if(!verbose && child_count > 0)
    {
      snprintf(hint, sizeof(hint), CLR_GRAY "Use " CLR_RESET
          "help --long %s" CLR_GRAY " for descriptions and arguments."
          CLR_RESET, cmd_path);
      cmd_reply(ctx, hint);
    }
  }
}

// Built-in: version -- show program version and who wrote it.
static void
cmd_builtin_version(const cmd_ctx_t *ctx)
{
  cmd_reply(ctx, BM_ABOUT_STR);
}

// Built-in: show -- container for /show subcommands.
static void
cmd_builtin_show(const cmd_ctx_t *ctx)
{
  cmd_result_set(ctx, CMD_RESULT_REFUSED);
  cmd_reply(ctx, "usage: show <subcommand> ...");
}

// Built-in: set -- container for /set subcommands.
static void
cmd_builtin_set(const cmd_ctx_t *ctx)
{
  cmd_result_set(ctx, CMD_RESULT_REFUSED);
  cmd_reply(ctx, "usage: set <subcommand> ...");
}

// Command definition accessors

const char *
cmd_get_module(const cmd_def_t *def)
{
  return(def != NULL ? def->module : NULL);
}

const char *
cmd_get_usage(const cmd_def_t *def)
{
  return(def != NULL ? def->usage : NULL);
}

const char *
cmd_get_description(const cmd_def_t *def)
{
  return(def != NULL ? def->description : NULL);
}

const char *
cmd_get_help_long(const cmd_def_t *def)
{
  return(def != NULL ? def->help_long : NULL);
}

const char *
cmd_get_name(const cmd_def_t *def)
{
  return(def != NULL ? def->name : NULL);
}

bool
cmd_has_children(const cmd_def_t *def)
{
  return(def != NULL && def->children != NULL);
}

bool
cmd_is_child(const cmd_def_t *def)
{
  return(def != NULL && def->parent != NULL);
}

const cmd_def_t *
cmd_get_parent(const cmd_def_t *def)
{
  return(def != NULL ? def->parent : NULL);
}

const char *
cmd_get_abbrev(const cmd_def_t *def)
{
  return(def != NULL ? def->abbrev : NULL);
}

// Get the required group for a command.
const char *
cmd_get_group(const cmd_def_t *def)
{
  return(def != NULL ? def->group : NULL);
}

// Get the required privilege level for a command.
uint16_t
cmd_get_level(const cmd_def_t *def)
{
  return(def != NULL ? def->level : 0);
}

method_type_t
cmd_get_methods(const cmd_def_t *def)
{
  return(def != NULL ? def->methods : METHOD_T_ANY);
}

cmd_scope_t
cmd_get_scope(const cmd_def_t *def)
{
  return(def != NULL ? def->scope : CMD_SCOPE_ANY);
}

const cmd_nl_t *
cmd_get_nl(const cmd_def_t *def)
{
  return(def != NULL ? def->nl : NULL);
}

// Direct invocation of a command's callback. Permission/scope/method
// checks are skipped; the caller is expected to have been authorized
// by the surrounding dispatcher.
//
// If the command declares an arg spec and the incoming ctx has no
// parsed args (i.e. came through a sub-dispatcher that left
// parsed=NULL), parse ctx->args here so leaf handlers can rely on
// ctx->parsed unconditionally -- matching cmd_task_cb and
// cmd_dispatch_as.
void
cmd_invoke(const cmd_def_t *def, const cmd_ctx_t *ctx)
{
  cmd_inflight_t node;

  if(def == NULL || def->cb == NULL || ctx == NULL)
    return;

  // The third way a plugin's handler runs, and the one that needs the
  // record most: the OUTER command here is core's (`/bot <name> <verb>`
  // in core/bot_cmd.c), so the enclosing dispatcher's node names core's
  // mapping and the leaf's would go uncounted.
  cmd_inflight_enter(&node, def->cb, def->name);

  if(def->arg_desc != NULL && def->arg_count > 0 && ctx->parsed == NULL)
  {
    cmd_args_t parsed;
    char       arg_bufs[CMD_MAX_ARGS][CMD_ARG_SZ];
    cmd_ctx_t  sub;

    if(cmd_parse_args(ctx->args, def->arg_desc, def->arg_count,
        arg_bufs, &parsed, ctx, def->usage))
    {
      sub = *ctx;
      sub.parsed = &parsed;
      (def->cb)(&sub);
    }
  }

  else
    (def->cb)(ctx);

  cmd_inflight_leave(&node);
}

// Command iteration

// Both iterators collect the nodes to visit while cmd_mutex is held and
// call back with it released. Two things force the release and one
// forces the snapshot.
//
// The release: a callback may re-enter cmd_iterate_children — /help's
// per-bot verb listing and the chat plugin's NL vocabulary builder both
// recurse — on a mutex that is not recursive, and it may cmd_reply(),
// which reaches method_send() -> clam().
//
// The snapshot: walking the list across that release instead, which is
// the shape this replaced, re-read `->next` out of a node a concurrent
// /plugin reload had already freed in the gap (cmd_reclaim_owned() and
// cmd_unregister_path() free cmd_list nodes under this same lock) and
// followed it. Copying the pointers first cannot leave the list, which
// bounds the exposure to the one node the callback is handed. Closing
// that last window means not handing out node pointers at all — a
// change to cmd_iter_cb_t's contract, not to this function.

// Call `cb` for each of `n` collected nodes with no lock held, then
// release the snapshot if it was heap-allocated.
static void
cmd_iterate_fanout(const cmd_def_t **snap, uint32_t n, const cmd_def_t **stack,
    cmd_iter_cb_t cb, void *data)
{
  for(uint32_t i = 0; i < n; i++)
    cb(snap[i], data);

  if(snap != stack)
    mem_free(snap);
}

// Nodes held on the stack before the snapshot spills to the heap. Sized
// past the tree's root count so the common walk allocates nothing.
#define CMD_ITER_STACK_MAX 64

void
cmd_iterate_root(cmd_iter_cb_t cb, void *data)
{
  const cmd_def_t  *stack[CMD_ITER_STACK_MAX];
  const cmd_def_t **snap  = stack;
  uint32_t          count = 0;
  uint32_t          n     = 0;

  if(cb == NULL)
    return;

  pthread_mutex_lock(&cmd_mutex);

  for(const cmd_def_t *d = cmd_list; d != NULL; d = d->next)
    if(d->parent == NULL)
      count++;

  if(count > CMD_ITER_STACK_MAX)
    snap = mem_alloc("cmd", "iter_snap", count * sizeof(*snap));

  for(const cmd_def_t *d = cmd_list; d != NULL && n < count; d = d->next)
    if(d->parent == NULL)
      snap[n++] = d;

  pthread_mutex_unlock(&cmd_mutex);

  cmd_iterate_fanout(snap, n, stack, cb, data);
}

void
cmd_iterate_children(const cmd_def_t *parent, cmd_iter_cb_t cb, void *data)
{
  const cmd_def_t  *stack[CMD_ITER_STACK_MAX];
  const cmd_def_t **snap  = stack;
  uint32_t          count = 0;
  uint32_t          n     = 0;

  if(parent == NULL || cb == NULL)
    return;

  pthread_mutex_lock(&cmd_mutex);

  for(const cmd_def_t *c = parent->children; c != NULL; c = c->sibling)
    count++;

  if(count > CMD_ITER_STACK_MAX)
    snap = mem_alloc("cmd", "iter_snap", count * sizeof(*snap));

  for(const cmd_def_t *c = parent->children; c != NULL && n < count;
      c = c->sibling)
    snap[n++] = c;

  pthread_mutex_unlock(&cmd_mutex);

  cmd_iterate_fanout(snap, n, stack, cb, data);
}

void
cmd_audit_iterate(cmd_audit_cb_t cb, void *data)
{
  char path[CMD_USAGE_SZ];

  if(cb == NULL)
    return;

  pthread_mutex_lock(&cmd_mutex);

  for(cmd_def_t *d = cmd_list; d != NULL; d = d->next)
  {
    def_path_locked(d, path, sizeof(path));

    cb(path, "cb",          fn_addr(&d->cb),       data);
    cb(path, "help_ext",    fn_addr(&d->help_ext), data);
    cb(path, "data",        d->data,               data);
    cb(path, "usage",       d->usage,              data);
    cb(path, "description", d->description,        data);
    cb(path, "help_long",   d->help_long,          data);
    cb(path, "arg_desc",    d->arg_desc,           data);
    cb(path, "kind_filter", d->kind_filter,        data);
    cb(path, "nl",          d->nl,                 data);
  }

  pthread_mutex_unlock(&cmd_mutex);
}

// Asserted-identity command dispatch

// Evaluate the group+level check. Returns true if allowed.
//
// The literal owner principal (NAMESPACE_OWNER_USER) is always granted.
// It is the operator's emergency identity — asserted over botmanctl's
// unix socket, which is itself filesystem-gated to operator access.
// Bypassing the namespace lookup here makes operator-only commands
// (currently /quit) a reliable kill switch: they cannot be denied by
// corrupt, half-seeded, or temporarily-unreachable namespace state. Any
// principal wanting reduced authority can downgrade via the AS
// session command before dispatch.
static bool
check_permission(namespace_t *ns, const char *username,
    const char *req_group, uint16_t req_level)
{
  if(username == NULL)
  {
    // Anonymous principal: implicit member of "everyone" at level 0.
    // The group name is the namespace default; if the user renames their
    // anon-group they should adjust commands accordingly.
    if(strcmp(req_group, NAMESPACE_GROUP_EVERYONE) == 0 && req_level == 0)
      return(true);
    return(false);
  }

  if(strcmp(username, NAMESPACE_OWNER_USER) == 0)
    return(true);

  if(ns == NULL)
    return(false);

  {
    int32_t ulevel = namespace_member_level(ns, username, req_group);
    return(ulevel >= 0 && (uint16_t)ulevel >= req_level);
  }
}

// Dispatch a command on a method instance asserting an explicit caller
// identity. Runs the normal permission formula against that identity
// (no bypasses). Executes synchronously.
bool
cmd_dispatch_as(const char *cmd_name, const char *args,
    method_inst_t *inst, namespace_t *ns, const char *username,
    const char *reply_route)
{
  cmd_def_t *d;
  method_type_t inst_type;
  cmd_cb_t cb;
  const cmd_arg_desc_t *ad;
  uint8_t ac;
  const char *usage;
  const cmd_feat_t *feat;
  uint16_t req_level;
  char req_group[NAMESPACE_GROUP_SZ];
  method_msg_t msg;
  cmd_ctx_t ctx;
  cmd_args_t parsed;
  char arg_bufs[CMD_MAX_ARGS][CMD_ARG_SZ];
  cmd_inflight_t node;
  char cmd_leaf[CMD_NAME_SZ];
  char help_path[CMD_USAGE_SZ];
  bool want_help;

  if(cmd_name == NULL || cmd_name[0] == '\0')
    return(FAIL);

  if(args == NULL)
    args = "";

  if(inst == NULL)
    return(FAIL);

  pthread_mutex_lock(&cmd_mutex);

  d = def_find_locked(cmd_name);

  if(d == NULL || d->parent != NULL)
  {
    pthread_mutex_unlock(&cmd_mutex);
    return(FAIL);
  }

  // Resolve subcommand if the matched command has children.
  resolve_subcmd_locked(&d, &args);

  // `d` is only valid under the lock, and the reply this redirect needs
  // is synthesized below — so the path is taken here and the answer
  // sent there.
  want_help = args_ask_for_help(args);

  if(want_help)
    help_path_locked(d, help_path, sizeof(help_path));

  // Method type check.
  inst_type = method_inst_type(inst);
  if(inst_type != 0 && !(d->methods & inst_type))
  {
    pthread_mutex_unlock(&cmd_mutex);
    return(FAIL);
  }

  cb = d->cb;
  ad = d->arg_desc;
  ac = d->arg_count;
  usage = d->usage;
  feat = d->feat;
  req_level = d->level;
  memcpy(req_group, d->group, NAMESPACE_GROUP_SZ);
  strlcpy(cmd_leaf, d->name, sizeof(cmd_leaf));

  pthread_mutex_unlock(&cmd_mutex);

  // Synthetic message (drives reply routing + logs).
  memset(&msg, 0, sizeof(msg));
  method_msg_bind(&msg, inst);
  snprintf(msg.sender, METHOD_SENDER_SZ, "%s",
      username != NULL ? username : "(anon)");
  msg.timestamp = time(NULL);

  if(reply_route != NULL)
    strlcpy(msg.reply_route, reply_route, sizeof(msg.reply_route));

  // The same interception cmd_dispatch makes: an asserted-identity
  // surface must not give a different answer to `--help` than a bot
  // does. Ahead of the permission check for the same reason it is
  // there — help_check_access hides what this caller may not run, and
  // reports an unrunnable command exactly as it reports an absent one.
  // The namespace goes with it: this path has no bot to reach through,
  // and visibility judged without one answers every asserted identity
  // as anonymous — which is to say, hides everything.
  if(want_help)
  {
    if(help_redirect(help_path, NULL, ns, &msg, username) != SUCCESS)
      return(FAIL);

    __atomic_add_fetch(&cmd_stat_dispatches, 1, __ATOMIC_RELAXED);

    return(SUCCESS);
  }

  // Permission check — same formula as cmd_dispatch.
  if(!check_permission(ns, username, req_group, req_level))
  {
    clam(CLAM_WARN, "cmd_dispatch_as",
        "denied '%s': user='%s' req=(group='%s' level=%u)",
        cmd_name,
        username != NULL ? username : "(anon)",
        req_group, (unsigned)req_level);

    // Surface the denial on the originating method so interactive
    // tools (botmanctl, etc.) see the rejection.
    method_send(inst,
        msg.reply_route[0] != '\0' ? msg.reply_route : msg.sender,
        "Permission denied.");

    __atomic_add_fetch(&cmd_stat_denials, 1, __ATOMIC_RELAXED);
    return(SUCCESS);
  }

  // .bot is NULL by construction here, so nothing on this path can be
  // voiced -- bot_persona_reply refuses without a bot. The identity is
  // filled anyway: the two ctx builders disagreeing about which fields
  // they populate is how a later feature acquires a silent dead path.
  // .ns is that identity's other half here: with no bot, it is the only
  // thing anything downstream can resolve the caller against.
  ctx = (cmd_ctx_t){
    .bot      = NULL,
    .ns       = ns,
    .msg      = &msg,
    .args     = args,
    .username = username,
    .parsed   = NULL,
    .name     = cmd_leaf,
    .feat     = feat,
  };

  // From here on a pointer into the plugin's mapping is live on this
  // thread — and on this path there is no task for the barrier to find
  // even in principle, so the record is the only thing that names it.
  cmd_inflight_enter(&node, cb, cmd_leaf);

  if(ad != NULL && ac > 0)
  {
    memset(arg_bufs, 0, sizeof(arg_bufs));
    if(!cmd_parse_args(args, ad, ac, arg_bufs, &parsed, &ctx, usage))
    {
      cmd_inflight_leave(&node);
      return(SUCCESS);    // validation failed, error already sent
    }

    ctx.parsed = &parsed;
  }

  {
    bool admin = (ns != NULL && username != NULL && username[0] != '\0' &&
        namespace_member_check(ns, username, NAMESPACE_GROUP_ADMIN));
    bool creds = cmd_creds_visible(inst, admin);

    if(creds)
      kv_admin_context_set(true);

    cb(&ctx);

    if(creds)
      kv_admin_context_set(false);
  }

  cmd_inflight_leave(&node);

  // No bot_inc_cmd_count here, and that is not an oversight: this path
  // asserts a caller identity against a method instance with no bot
  // instance behind it (botmanctl, NL bridges), so there is nothing to
  // attribute the dispatch to. Process-wide counter only.
  __atomic_add_fetch(&cmd_stat_dispatches, 1, __ATOMIC_RELAXED);
  return(SUCCESS);
}

// Dispatch a pre-resolved command definition, bypassing the root-walk
// + subcommand resolution cmd_dispatch performs. Permission / scope /
// method-type checks are SKIPPED here — the caller is responsible for
// having authorized the call via cmd_permits (or equivalent) against
// the leaf's own perms. Submits a task to the worker pool so the
// command body runs off the caller's thread.
//
// Use case: the NL bridge needs to invoke a subcommand leaf whose
// intermediate parent (e.g. show/bot) is admin-gated but whose leaf
// (e.g. show bot <name> model) is intentionally everyone-gated. The
// generic subcommand walker cannot skip over the <name> positional,
// so cmd_dispatch stops at the admin-gated parent and denies. This
// entry point takes the already-resolved leaf and runs its callback
// directly, preserving the task-pool handoff so bounded blocking
// inside the command body stays off the caller's thread.
bool
cmd_dispatch_resolved(bot_inst_t *inst, const method_msg_t *msg,
    const cmd_def_t *def, const char *args)
{
  cmd_task_data_t *td;
  task_t          *t;
  char             task_name[CMD_NAME_SZ + 8];
  const char      *username;
  char             ubuf[NAMESPACE_USER_SZ];

  if(inst == NULL || msg == NULL || def == NULL || def->cb == NULL)
    return(FAIL);

  username = bot_identity_resolve(inst, msg->inst, msg->sender,
      msg->metadata, ubuf, sizeof(ubuf)) ? ubuf : NULL;

  td = mem_alloc("cmd", "task_data", sizeof(*td));
  memset(td, 0, sizeof(*td));
  td->cb        = def->cb;
  td->cb_data   = def->data;
  td->bot       = inst;
  memcpy(&td->msg, msg, sizeof(method_msg_t));
  method_hold(td->msg.inst);

  if(args != NULL)
    strlcpy(td->args, args, METHOD_TEXT_SZ);

  // See cmd_dispatch: td is zeroed, so the characters alone are enough.
  if(username != NULL)
    memcpy(td->username, username, strnlen(username, NAMESPACE_USER_SZ - 1));

  td->arg_desc  = def->arg_desc;
  td->arg_count = def->arg_count;
  td->usage     = def->usage;
  td->feat      = def->feat;
  strlcpy(td->name, def->name, sizeof(td->name));

  snprintf(task_name, sizeof(task_name), "cmd:%s", def->name);

  // Interactive for the same reason cmd_dispatch's task is.
  t = task_create(task_name, TASK_THREAD, 128, cmd_task_cb, td);
  t->lane = TASK_INTERACTIVE;
  task_submit(t);

  __atomic_add_fetch(&cmd_stat_dispatches, 1, __ATOMIC_RELAXED);
  bot_inc_cmd_count(inst);

  clam(CLAM_DEBUG, "cmd_dispatch_resolved",
      "'%s': dispatched leaf '%s' from %s on %s",
      bot_inst_name(inst), def->name,
      msg->sender, method_inst_name(msg->inst));
  return(SUCCESS);
}

// Subsystem lifecycle

// NL hint for /help. K2: pass-through.
static const cmd_nl_slot_t help_slots[] = {
  { .name  = "command",
    .type  = CMD_NL_ARG_FREE,
    .flags = CMD_NL_SLOT_OPTIONAL | CMD_NL_SLOT_REMAINDER },
};

// The verbose form, always: the plain one is a single usage line, and a
// usage line is all grammar and no substance — the interpreted reply
// either recites it or invents the rest.
static const cmd_nl_example_t help_examples[] = {
  { .utterance  = "how do I use weather?",
    .invocation = "/help -v weather" },
  { .utterance  = "what can you tell us about your !imagine command?",
    .invocation = "/help -v imagine" },
};

static const cmd_nl_t help_nl = {
  .when          = "User asks what a command does or how to use it — any "
                   "! command, including ones not listed here. /help knows "
                   "every command this bot has and you do not, so look it "
                   "up rather than saying a command does not exist.",
  .syntax        = "/help -v <command>",
  .slots         = help_slots,
  .slot_count    = (uint8_t)(sizeof(help_slots) / sizeof(help_slots[0])),
  .examples      = help_examples,
  .example_count = (uint8_t)(sizeof(help_examples) / sizeof(help_examples[0])),
};

static const cmd_nl_example_t version_examples[] = {
  { .utterance  = "what version are you?",
    .invocation = "/version" },
  { .utterance  = "what build of botmanager is this?",
    .invocation = "/version" },
  { .utterance  = "who wrote you?",
    .invocation = "/version" },
};

static const cmd_nl_t version_nl = {
  .when          = "Someone asks what version, build or release you are, or "
                   "who wrote the software you run on. The number changes "
                   "with every build, so run this each time rather than "
                   "answering from memory.",
  .syntax        = "/version",
  .slots         = NULL,
  .slot_count    = 0,
  .examples      = version_examples,
  .example_count = (uint8_t)(sizeof(version_examples)
                             / sizeof(version_examples[0])),
};

static const cmd_decl_t help_decl = {
  .module      = "cmd",
  .name        = "help",
  .usage       = "help [-v|--long] [command ...] | help kv <key>",
  .description = "Command reference",
  .help_long   = "Lists the commands you are allowed to run here, or explains one.\n"
                 "A command you may not run is answered as unknown.\n"
                 "\n"
                 "  help                 every command, names only\n"
                 "  help --long          the same, with descriptions and how each is typed\n"
                 "  help <command>       a command's usage line and its subcommands\n"
                 "  help -v <command>    its full page: description, details, examples\n"
                 "  help kv <key>        a configuration key's type, value and meaning\n"
                 "                       (administrators, as show kv)\n"
                 "\n"
                 "-v, --verbose and --long are one flag. A command may be named with or\n"
                 "without its prefix, and a subcommand by its full path.\n"
                 "\n"
                 "Examples:\n"
                 "  help weather\n"
                 "  help -v show bot\n"
                 "  help kv core.pool.max_threads",
  .group       = NAMESPACE_GROUP_EVERYONE,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_builtin_help,
  .abbrev      = "h",
  .nl          = &help_nl,
};

static const cmd_decl_t show_decl = {
  .module      = "cmd",
  .name        = "show",
  .usage       = "show <subcommand> ...",
  .description = "Show system information",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_builtin_show,
  .abbrev      = "sh",
};

static const cmd_decl_t set_decl = {
  .module      = "cmd",
  .name        = "set",
  .usage       = "set <subcommand> ...",
  .description = "Configure system settings",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_builtin_set,
};

static const cmd_decl_t version_decl = {
  .module      = "cmd",
  .name        = "version",
  .usage       = "version",
  .description = "Show which version of botmanager is running, and who wrote it",
  .group       = NAMESPACE_GROUP_EVERYONE,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_builtin_version,
  .nl          = &version_nl,
};

// Initialize the command subsystem. Sets up the mutex and registers
// built-in commands (help, version).
void
cmd_init(void)
{
  pthread_mutex_init(&cmd_mutex, NULL);
  pthread_mutex_init(&cmd_sink_mutex, NULL);
  pthread_mutex_init(&cmd_inflight_mutex, NULL);

  // Register core built-in commands.
  cmd_register(&help_decl);
  cmd_register(&show_decl);
  cmd_register(&set_decl);
  cmd_register(&version_decl);

  cmd_ready = true;

  clam(CLAM_INFO, "cmd_init",
      "command subsystem initialized (%u commands)", cmd_def_count);
}

// Get lifetime command dispatch counters (thread-safe, atomic reads).
// Get command subsystem statistics (thread-safe snapshot).
void
cmd_get_stats(cmd_stats_t *out)
{
  if(out == NULL)
    return;

  pthread_mutex_lock(&cmd_mutex);
  out->registered = cmd_def_count;
  pthread_mutex_unlock(&cmd_mutex);

  out->dispatches = __atomic_load_n(&cmd_stat_dispatches, __ATOMIC_RELAXED);
  out->denials    = __atomic_load_n(&cmd_stat_denials, __ATOMIC_RELAXED);
}

void
cmd_get_dispatch_stats(uint64_t *dispatches, uint64_t *denials)
{
  if(dispatches != NULL)
    *dispatches = __atomic_load_n(&cmd_stat_dispatches, __ATOMIC_RELAXED);

  if(denials != NULL)
    *denials = __atomic_load_n(&cmd_stat_denials, __ATOMIC_RELAXED);
}

// Shut down the command subsystem. Frees all command definitions,
// per-bot bindings, and freelists. Destroys the mutex.
void
cmd_exit(void)
{
  uint32_t set_count = 0;
  cmd_set_t *s;
  cmd_def_t *d;
  cmd_set_t *sf;

  if(!cmd_ready)
    return;

  for(cmd_set_t *sc = cmd_sets; sc != NULL; sc = sc->next)
    set_count++;

  clam(CLAM_INFO, "cmd_exit",
      "shutting down (%u commands, %u bot sets, %u freelisted sets)",
      cmd_def_count, set_count, cmd_set_free_count);

  cmd_ready = false;

  // Free all per-bot command sets.
  s = cmd_sets;

  while(s != NULL)
  {
    cmd_set_t *snext = s->next;
    mem_free(s);
    s = snext;
  }

  cmd_sets = NULL;

  // Free all command definitions.
  d = cmd_list;

  while(d != NULL)
  {
    cmd_def_t *dnext = d->next;
    mem_free(d);
    d = dnext;
  }

  cmd_list = NULL;
  cmd_def_count = 0;

  // Free set freelist.
  sf = cmd_set_freelist;

  while(sf != NULL)
  {
    cmd_set_t *sfnext = sf->next;
    mem_free(sf);
    sf = sfnext;
  }

  cmd_set_freelist = NULL;
  cmd_set_free_count = 0;

  // Any sink still registered here is a plugin that failed to retract
  // in stop() — its callback pointer is (or is about to be) dead. Worth
  // a WARN because the same leak during a reload, rather than shutdown,
  // would have been a crash on the next delivery.
  {
    uint32_t leaked = 0;
    cmd_sink_t *s = cmd_sinks;

    while(s != NULL)
    {
      cmd_sink_t *snext = s->next;

      leaked++;
      mem_free(s);
      s = snext;
    }

    cmd_sinks = NULL;

    if(leaked > 0)
      clam(CLAM_WARN, "cmd_exit",
          "%u reply sink(s) still registered at shutdown", leaked);
  }

  // Nothing to free — every node is a live stack frame — but a
  // non-empty list means a handler outlived the subsystem, which is
  // the one thing this accounting exists to make impossible.
  {
    uint32_t running = 0;

    pthread_mutex_lock(&cmd_inflight_mutex);

    for(const cmd_inflight_t *c = cmd_inflight_list; c != NULL; c = c->next)
      running++;

    pthread_mutex_unlock(&cmd_inflight_mutex);

    if(running > 0)
      clam(CLAM_WARN, "cmd_exit",
          "%u command handler(s) still executing at shutdown", running);
  }

  pthread_mutex_destroy(&cmd_mutex);
  pthread_mutex_destroy(&cmd_sink_mutex);
  pthread_mutex_destroy(&cmd_inflight_mutex);
}
