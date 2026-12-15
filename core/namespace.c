// botmanager — MIT
// Namespace subsystem: accounts, groups, permissions.
#define NAMESPACE_INTERNAL
#include "namespace.h"

#include <ctype.h>
#include <string.h>
#include <sys/random.h>

// Shared state (declared extern in namespace.h NAMESPACE_INTERNAL).
namespace_cfg_t namespace_cfg = {
  .pass_min = NAMESPACE_PASS_MIN_DEFAULT,
  .pass_max = NAMESPACE_PASS_MAX_DEFAULT,
  .max_mfa  = NAMESPACE_MAX_MFA_DEFAULT,
};

namespace_t     *namespace_list  = NULL;
pthread_mutex_t  namespace_mutex;
uint32_t         namespace_total = 0;
bool             namespace_ready = false;

// Lifetime counters for statistics (atomic, no lock needed).
uint64_t namespace_stat_auth_attempts = 0;
uint64_t namespace_stat_auth_failures = 0;
uint64_t namespace_stat_mfa_matches   = 0;
uint64_t namespace_stat_discoveries   = 0;

static bool
validate_name(const char *name)
{
  size_t len;
  if(name == NULL || name[0] == '\0')
    return(FAIL);

  len = 0;

  for(const char *p = name; *p != '\0'; p++)
  {
    if(!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z')
          || (*p >= '0' && *p <= '9')))
      return(FAIL);

    len++;

    if(len >= NAMESPACE_NAME_SZ)
      return(FAIL);
  }

  return(SUCCESS);
}

// Find a namespace by name in the in-memory list.
// Must be called with namespace_mutex held.
static namespace_t *
find_locked(const char *name)
{
  for(namespace_t *ns = namespace_list; ns != NULL; ns = ns->next)
    if(strcmp(ns->name, name) == 0)
      return(ns);

  return(NULL);
}

// Find a namespace by DB id in the in-memory list.
// Must be called with namespace_mutex held.
static namespace_t *
find_id_locked(uint32_t id)
{
  for(namespace_t *ns = namespace_list; ns != NULL; ns = ns->next)
    if(ns->id == id)
      return(ns);

  return(NULL);
}

// Allocate a namespace_t and prepend it to the list.
// Must be called with namespace_mutex held.
static namespace_t *
list_add(uint32_t id, const char *name, time_t created)
{
  namespace_t *ns = mem_alloc("namespace", "namespace", sizeof(namespace_t));

  ns->id = id;
  strlcpy(ns->name, name, NAMESPACE_NAME_SZ);
  ns->created = created;
  ns->mfa_cache = NULL;
  ns->next = namespace_list;
  namespace_list = ns;
  namespace_total++;

  return(ns);
}

// Remove a namespace from the in-memory list and free it.
// Must be called with namespace_mutex held.
// returns: SUCCESS or FAIL (not found)
static bool
list_remove(const char *name)
{
  namespace_t **prev = &namespace_list;

  for(namespace_t *ns = namespace_list; ns != NULL; ns = ns->next)
  {
    if(strcmp(ns->name, name) == 0)
    {
      *prev = ns->next;
      namespace_cache_destroy((namespace_cache_t *)ns->mfa_cache);
      namespace_tmfa_destroy(ns);
      mem_free(ns);
      namespace_total--;
      return(SUCCESS);
    }

    prev = &ns->next;
  }

  return(FAIL);
}

static bool
validate_username(const char *username)
{
  size_t len;
  if(username == NULL || username[0] == '\0')
    return(FAIL);

  len = 0;

  for(const char *p = username; *p != '\0'; p++)
  {
    if(!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z')
          || (*p >= '0' && *p <= '9')))
      return(FAIL);

    len++;

    if(len >= NAMESPACE_USER_SZ)
      return(FAIL);
  }

  return(SUCCESS);
}

static bool
gen_salt(uint8_t *buf, size_t len)
{
  ssize_t ret = getrandom(buf, len, 0);

  if(ret < 0 || (size_t)ret != len)
    return(FAIL);

  return(SUCCESS);
}

static bool
hash_password(const char *password, char *encoded, size_t encoded_len)
{
  uint8_t salt[ARGON2_SALT_LEN];

  int ret;
  if(gen_salt(salt, sizeof(salt)) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace", "failed to generate salt");
    return(FAIL);
  }

  ret = argon2id_hash_encoded(
      ARGON2_T_COST, ARGON2_M_COST, ARGON2_P_COST,
      password, strlen(password),
      salt, sizeof(salt),
      ARGON2_HASH_LEN, encoded, encoded_len);

  if(ret != ARGON2_OK)
  {
    clam(CLAM_WARN, "namespace", "argon2id hash failed: %s",
        argon2_error_message(ret));
    return(FAIL);
  }

  return(SUCCESS);
}

static bool
verify_password(const char *encoded, const char *password)
{
  int ret = argon2id_verify(encoded, password, strlen(password));

  return((ret == ARGON2_OK) ? SUCCESS : FAIL);
}

static bool
create_core_tables(void)
{
  static const char *ddl[] =
  {
    "CREATE TABLE IF NOT EXISTS namespace ("
      "id SERIAL PRIMARY KEY, "
      "name VARCHAR(64) NOT NULL UNIQUE, "
      "created TIMESTAMPTZ NOT NULL DEFAULT NOW())",

    "CREATE TABLE IF NOT EXISTS namespace_user ("
      "id SERIAL PRIMARY KEY, "
      "ns_id INTEGER NOT NULL REFERENCES namespace(id) ON DELETE CASCADE, "
      "username VARCHAR(64) NOT NULL, "
      "uuid VARCHAR(36) NOT NULL DEFAULT '', "
      "passhash TEXT, "
      "description VARCHAR(101) NOT NULL DEFAULT '', "
      "passphrase VARCHAR(101) NOT NULL DEFAULT '', "
      "autoidentify BOOLEAN NOT NULL DEFAULT FALSE, "
      "namespace_cd VARCHAR(64) NOT NULL DEFAULT '', "
      "lastseen TIMESTAMPTZ, "
      "lastseen_method VARCHAR(64) NOT NULL DEFAULT '', "
      "lastseen_mfa VARCHAR(200) NOT NULL DEFAULT '', "
      "created TIMESTAMPTZ NOT NULL DEFAULT NOW(), "
      "UNIQUE(ns_id, username))",

    "CREATE TABLE IF NOT EXISTS namespace_group ("
      "id SERIAL PRIMARY KEY, "
      "ns_id INTEGER NOT NULL REFERENCES namespace(id) ON DELETE CASCADE, "
      "name VARCHAR(64) NOT NULL, "
      "description VARCHAR(101) NOT NULL DEFAULT '', "
      "created TIMESTAMPTZ NOT NULL DEFAULT NOW(), "
      "UNIQUE(ns_id, name))",

    "CREATE TABLE IF NOT EXISTS namespace_member ("
      "user_id INTEGER NOT NULL REFERENCES namespace_user(id) ON DELETE CASCADE, "
      "group_id INTEGER NOT NULL REFERENCES namespace_group(id) ON DELETE CASCADE, "
      "level INTEGER NOT NULL DEFAULT 0, "
      "PRIMARY KEY(user_id, group_id))",

    "CREATE TABLE IF NOT EXISTS user_mfa ("
      "id SERIAL PRIMARY KEY, "
      "user_id INTEGER NOT NULL REFERENCES namespace_user(id) ON DELETE CASCADE, "
      "pattern VARCHAR(200) NOT NULL, "
      "UNIQUE(user_id, pattern))",

    "ALTER TABLE namespace_user ADD COLUMN IF NOT EXISTS "
      "namespace_cd VARCHAR(64) NOT NULL DEFAULT ''",

    "CREATE TABLE IF NOT EXISTS user_mfa_temp ("
      "id SERIAL PRIMARY KEY, "
      "user_id INTEGER NOT NULL REFERENCES namespace_user(id) ON DELETE CASCADE, "
      "metadata VARCHAR(200) NOT NULL, "
      "created TIMESTAMPTZ NOT NULL DEFAULT NOW(), "
      "last_seen TIMESTAMPTZ NOT NULL DEFAULT NOW(), "
      "UNIQUE(user_id, metadata))",

    // The bot and method kind that minted a temporary MFA: its idle
    // window is that bot's identtimeout, and the sweep asks that bot
    // whether the key is still present. A row without them predates
    // keys, matches nothing, and the first sweep ends it as orphaned.
    "ALTER TABLE user_mfa_temp ADD COLUMN IF NOT EXISTS "
      "bot_name VARCHAR(64) NOT NULL DEFAULT ''",

    "ALTER TABLE user_mfa_temp ADD COLUMN IF NOT EXISTS "
      "method_kind VARCHAR(64) NOT NULL DEFAULT ''",

    NULL
  };

  for(const char **sql = ddl; *sql != NULL; sql++)
  {
    db_result_t *r = db_result_alloc();

    if(db_query(*sql, r) != SUCCESS)
    {
      clam(CLAM_WARN, "namespace", "DDL failed: %s", r->error);
      db_result_free(r);
      return(FAIL);
    }

    db_result_free(r);
  }

  return(SUCCESS);
}

static void
seed_builtin_groups(const namespace_t *ns)
{
  static const struct { const char *name; const char *desc; } groups[] = {
    { NAMESPACE_GROUP_OWNER,    "System owner group" },
    { NAMESPACE_GROUP_ADMIN,    "Administrative group" },
    { NAMESPACE_GROUP_USER,     "Authenticated users" },
    { NAMESPACE_GROUP_EVERYONE, "All users including unauthenticated" },
  };

  for(size_t i = 0; i < sizeof(groups) / sizeof(groups[0]); i++)
  {
    if(namespace_group_exists(ns, groups[i].name))
      continue;

    namespace_group_create_desc(ns, groups[i].name, groups[i].desc);
  }
}

static void
seed_owner_user(const namespace_t *ns)
{
  static const char *group_names[] = {
    NAMESPACE_GROUP_OWNER, NAMESPACE_GROUP_ADMIN,
    NAMESPACE_GROUP_USER, NAMESPACE_GROUP_EVERYONE,
  };

  // Ensure @owner user row exists. Insert is idempotent via ON
  // CONFLICT — safe to re-run on every boot.
  if(!namespace_user_exists(ns, NAMESPACE_OWNER_USER))
  {
    uuid_t       uu;
    char         uuid_str[NAMESPACE_UUID_SZ];
    char         sql[384];
    db_result_t *r;

    uuid_generate(uu);
    uuid_unparse_lower(uu, uuid_str);

    snprintf(sql, sizeof(sql),
        "INSERT INTO namespace_user (ns_id, username, uuid) "
        "VALUES (%u, '%s', '%s') "
        "ON CONFLICT DO NOTHING",
        ns->id, NAMESPACE_OWNER_USER, uuid_str);

    r = db_result_alloc();

    if(db_query(sql, r) != SUCCESS)
    {
      clam(CLAM_WARN, "namespace", "cannot seed @owner in '%s': %s",
          ns->name, r->error);
      db_result_free(r);
      return;
    }

    db_result_free(r);

    clam(CLAM_INFO, "namespace", "seeded @owner in namespace '%s'", ns->name);
  }

  // Ensure @owner is a member of every built-in group at OWNER_LEVEL.
  // Check-then-add so the (user_id, group_id) PRIMARY KEY in
  // namespace_member doesn't reject the second-boot INSERT. Backfills
  // memberships left missing by past boots that ran the seed loop
  // before namespace_ready was set, leaving @owner groupless and
  // OWNER-gated commands like /quit denied for the literal owner.
  for(size_t i = 0; i < sizeof(group_names) / sizeof(group_names[0]); i++)
  {
    if(namespace_member_check(ns, NAMESPACE_OWNER_USER, group_names[i]))
      continue;

    namespace_member_add(ns, NAMESPACE_OWNER_USER, group_names[i],
        NAMESPACE_OWNER_LEVEL);
  }
}

static bool
load_all(void)
{
  db_result_t *r = db_result_alloc();

  if(db_query("SELECT id, name, EXTRACT(EPOCH FROM created)::BIGINT "
               "FROM namespace ORDER BY id", r) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace", "cannot load namespaces: %s", r->error);
    db_result_free(r);
    return(FAIL);
  }

  pthread_mutex_lock(&namespace_mutex);

  for(uint32_t i = 0; i < r->rows; i++)
  {
    const char *id_str   = db_result_get(r, i, 0);
    const char *name_str = db_result_get(r, i, 1);
    const char *ts_str   = db_result_get(r, i, 2);

    uint32_t id;
    time_t created;
    if(id_str == NULL || name_str == NULL || ts_str == NULL)
      continue;

    id = (uint32_t)strtoul(id_str, NULL, 10);
    created = (time_t)strtoll(ts_str, NULL, 10);

    list_add(id, name_str, created);
  }

  pthread_mutex_unlock(&namespace_mutex);

  db_result_free(r);

  clam(CLAM_INFO, "namespace", "loaded %u namespace(s)", namespace_total);

  return(SUCCESS);
}

// Public API

// Get namespace subsystem statistics (thread-safe snapshot).
void
namespace_get_stats(namespace_stats_t *out)
{
  db_result_t *r;
  if(out == NULL)
    return;

  pthread_mutex_lock(&namespace_mutex);
  out->namespaces = namespace_total;
  pthread_mutex_unlock(&namespace_mutex);

  // Count total users via DB (lightweight aggregate query).
  out->users = 0;
  r = db_result_alloc();

  if(db_query("SELECT COUNT(*) FROM namespace_user", r) == SUCCESS
      && r->rows > 0)
  {
    const char *val = db_result_get(r, 0, 0);

    if(val != NULL)
      out->users = (uint32_t)strtoul(val, NULL, 10);
  }

  db_result_free(r);

  out->auth_attempts = __atomic_load_n(&namespace_stat_auth_attempts,
      __ATOMIC_RELAXED);
  out->auth_failures = __atomic_load_n(&namespace_stat_auth_failures,
      __ATOMIC_RELAXED);
  out->mfa_matches   = __atomic_load_n(&namespace_stat_mfa_matches,
      __ATOMIC_RELAXED);
  out->discoveries   = __atomic_load_n(&namespace_stat_discoveries,
      __ATOMIC_RELAXED);
}

bool
namespace_init(void)
{
  pthread_mutex_init(&namespace_mutex, NULL);
  namespace_list  = NULL;
  namespace_total = 0;

  namespace_stat_auth_attempts = 0;
  namespace_stat_auth_failures = 0;
  namespace_stat_mfa_matches   = 0;
  namespace_stat_discoveries   = 0;

  if(create_core_tables() != SUCCESS)
  {
    clam(CLAM_FATAL, "namespace_init", "cannot create schema");
    pthread_mutex_destroy(&namespace_mutex);
    return(FAIL);
  }

  if(load_all() != SUCCESS)
  {
    clam(CLAM_FATAL, "namespace_init", "cannot load namespaces");
    pthread_mutex_destroy(&namespace_mutex);
    return(FAIL);
  }

  namespace_ready = true;

  // Seed built-in groups and @owner user for every loaded namespace,
  // then populate MFA caches. Must run after namespace_ready=true; the
  // membership-write path (namespace_member_add) gates on namespace_ready
  // and would silently bail otherwise, leaving @owner groupless.
  // Idempotent — re-runs on every boot to backfill any missing
  // built-in groups or memberships introduced by past code that
  // ran before this ordering was correct.
  for(namespace_t *ns = namespace_list; ns != NULL; ns = ns->next)
  {
    seed_builtin_groups(ns);
    seed_owner_user(ns);
    namespace_cache_ensure(ns);
    namespace_tmfa_ensure(ns);
  }

  clam(CLAM_INFO, "namespace_init", "namespace subsystem initialized");
  return(SUCCESS);
}

// Shut down the namespace subsystem. Frees all in-memory
// namespace records and destroys MFA caches.
void
namespace_exit(void)
{
  uint32_t freed;
  namespace_t *ns;
  if(!namespace_ready)
    return;

  namespace_ready = false;

  pthread_mutex_lock(&namespace_mutex);

  freed = 0;
  ns = namespace_list;

  while(ns != NULL)
  {
    namespace_t *next = ns->next;

    namespace_cache_destroy((namespace_cache_t *)ns->mfa_cache);
    ns->mfa_cache = NULL;
    namespace_tmfa_destroy(ns);

    mem_free(ns);
    freed++;
    ns = next;
  }

  namespace_list = NULL;
  namespace_total = 0;

  pthread_mutex_unlock(&namespace_mutex);
  pthread_mutex_destroy(&namespace_mutex);

  clam(CLAM_INFO, "namespace_exit",
      "namespace subsystem shut down (%u freed)", freed);
}

namespace_t *
namespace_get(const char *name)
{
  namespace_t *ns;
  char *esc_name;
  char sql[256];
  db_result_t *r;
  const char *id_str;
  uint32_t id;
  const char *ts_str;
  time_t created;
  if(!namespace_ready)
    return(NULL);

  if(validate_name(name) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace_get",
        "invalid namespace name '%s'", name ? name : "(null)");
    return(NULL);
  }

  // Check if already loaded.
  pthread_mutex_lock(&namespace_mutex);
  ns = find_locked(name);

  if(ns != NULL)
  {
    pthread_mutex_unlock(&namespace_mutex);
    return(ns);
  }

  pthread_mutex_unlock(&namespace_mutex);

  // Not found — create in database.
  esc_name = db_escape(name);

  if(esc_name == NULL)
    return(NULL);


  snprintf(sql, sizeof(sql),
      "INSERT INTO namespace (name) VALUES ('%s') "
      "RETURNING id, EXTRACT(EPOCH FROM created)::BIGINT",
      esc_name);

  mem_free(esc_name);

  r = db_result_alloc();

  if(db_query(sql, r) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace_get",
        "cannot create namespace '%s': %s", name, r->error);
    db_result_free(r);
    return(NULL);
  }

  if(r->rows < 1)
  {
    clam(CLAM_WARN, "namespace_get",
        "no rows returned for namespace '%s'", name);
    db_result_free(r);
    return(NULL);
  }

  id_str = db_result_get(r, 0, 0);
  ts_str = db_result_get(r, 0, 1);

  if(id_str == NULL || ts_str == NULL)
  {
    db_result_free(r);
    return(NULL);
  }

  id = (uint32_t)strtoul(id_str, NULL, 10);
  created = (time_t)strtoll(ts_str, NULL, 10);

  db_result_free(r);

  pthread_mutex_lock(&namespace_mutex);
  ns = list_add(id, name, created);
  pthread_mutex_unlock(&namespace_mutex);

  clam(CLAM_INFO, "namespace_get", "created namespace '%s' (id: %u)",
      name, id);

  // Seed built-in groups and @owner user for the new namespace.
  seed_builtin_groups(ns);
  seed_owner_user(ns);
  namespace_cache_ensure(ns);
  namespace_tmfa_ensure(ns);

  return(ns);
}

namespace_t *
namespace_find(const char *name)
{
  namespace_t *ns;
  if(!namespace_ready || name == NULL)
    return(NULL);

  pthread_mutex_lock(&namespace_mutex);
  ns = find_locked(name);
  pthread_mutex_unlock(&namespace_mutex);

  return(ns);
}

namespace_t *
namespace_find_id(uint32_t id)
{
  namespace_t *ns;
  if(!namespace_ready)
    return(NULL);

  pthread_mutex_lock(&namespace_mutex);
  ns = find_id_locked(id);
  pthread_mutex_unlock(&namespace_mutex);

  return(ns);
}

bool
namespace_delete(const char *name)
{
  namespace_t *ns;
  uint32_t id;
  char sql[128];
  db_result_t *r;
  if(!namespace_ready || name == NULL)
    return(FAIL);

  pthread_mutex_lock(&namespace_mutex);
  ns = find_locked(name);

  if(ns == NULL)
  {
    pthread_mutex_unlock(&namespace_mutex);
    clam(CLAM_WARN, "namespace_delete", "namespace '%s' not found", name);
    return(FAIL);
  }

  id = ns->id;

  pthread_mutex_unlock(&namespace_mutex);

  // Delete from database (CASCADE removes users, groups, memberships).

  snprintf(sql, sizeof(sql), "DELETE FROM namespace WHERE id = %u", id);

  r = db_result_alloc();

  if(db_query(sql, r) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace_delete",
        "cannot delete namespace '%s': %s", name, r->error);
    db_result_free(r);
    return(FAIL);
  }

  db_result_free(r);

  // Remove from in-memory list.
  pthread_mutex_lock(&namespace_mutex);
  list_remove(name);
  pthread_mutex_unlock(&namespace_mutex);

  clam(CLAM_INFO, "namespace_delete", "deleted namespace '%s' (id: %u)",
      name, id);

  return(SUCCESS);
}

uint32_t
namespace_count(void)
{
  uint32_t n;
  pthread_mutex_lock(&namespace_mutex);
  n = namespace_total;
  pthread_mutex_unlock(&namespace_mutex);

  return(n);
}

// Return the first loaded namespace, or NULL if none exist. Used by
// system-level dispatchers (e.g., botmanctl) that don't bind to a
// specific bot but still need a namespace to resolve identity against.
namespace_t *
namespace_first(void)
{
  namespace_t *ns;
  pthread_mutex_lock(&namespace_mutex);
  ns = namespace_list;
  pthread_mutex_unlock(&namespace_mutex);
  return(ns);
}

// Password policy

bool
namespace_password_check(const char *password)
{
  size_t len;
  if(password == NULL)
    return(FAIL);

  len = strlen(password);

  if(len < namespace_cfg.pass_min || len > namespace_cfg.pass_max)
    return(FAIL);

  return(SUCCESS);
}

// User operations

bool
namespace_user_create(const namespace_t *ns, const char *username,
    const char *password)
{
  char encoded[ARGON2_ENC_LEN];
  uuid_t uu;
  char *esc_user;
  char sql[512];
  db_result_t *r;
  char uuid_str[NAMESPACE_UUID_SZ];
  char *esc_hash;
  if(!namespace_ready || ns == NULL)
    return(FAIL);

  if(validate_username(username) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace_user_create",
        "invalid username '%s'", username ? username : "(null)");
    return(FAIL);
  }

  if(namespace_password_check(password) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace_user_create",
        "password does not meet policy for user '%s'", username);
    return(FAIL);
  }

  // Hash the password.

  if(hash_password(password, encoded, sizeof(encoded)) != SUCCESS)
    return(FAIL);

  // Generate UUID for the new user.

  uuid_generate(uu);
  uuid_unparse_lower(uu, uuid_str);

  // Escape inputs.
  esc_user = db_escape(username);
  esc_hash = db_escape(encoded);

  if(esc_user == NULL || esc_hash == NULL)
  {
    if(esc_user != NULL) mem_free(esc_user);
    if(esc_hash != NULL) mem_free(esc_hash);
    return(FAIL);
  }


  snprintf(sql, sizeof(sql),
      "INSERT INTO namespace_user (ns_id, username, passhash, uuid) "
      "VALUES (%u, '%s', '%s', '%s')",
      ns->id, esc_user, esc_hash, uuid_str);

  mem_free(esc_user);
  mem_free(esc_hash);

  r = db_result_alloc();

  if(db_query(sql, r) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace_user_create",
        "cannot create user '%s' in '%s': %s",
        username, ns->name, r->error);
    db_result_free(r);
    return(FAIL);
  }

  db_result_free(r);

  clam(CLAM_INFO, "namespace_user_create",
      "created user '%s' in namespace '%s'", username, ns->name);

  // Auto-add to built-in groups "everyone" and "user" at level 0.
  namespace_member_add(ns, username, NAMESPACE_GROUP_EVERYONE, 0);
  namespace_member_add(ns, username, NAMESPACE_GROUP_USER, 0);

  namespace_cache_invalidate(ns);
  return(SUCCESS);
}

bool
namespace_user_create_nopass(const namespace_t *ns, const char *username)
{
  uuid_t uu;
  char *esc_user;
  char sql[512];
  db_result_t *r;
  char uuid_str[NAMESPACE_UUID_SZ];
  if(!namespace_ready || ns == NULL)
    return(FAIL);

  if(validate_username(username) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace_user_create_nopass",
        "invalid username '%s'", username ? username : "(null)");
    return(FAIL);
  }

  // Generate UUID.

  uuid_generate(uu);
  uuid_unparse_lower(uu, uuid_str);

  // Escape username.
  esc_user = db_escape(username);

  if(esc_user == NULL)
    return(FAIL);


  snprintf(sql, sizeof(sql),
      "INSERT INTO namespace_user (ns_id, username, passhash, uuid) "
      "VALUES (%u, '%s', '', '%s')",
      ns->id, esc_user, uuid_str);

  mem_free(esc_user);

  r = db_result_alloc();

  if(db_query(sql, r) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace_user_create_nopass",
        "cannot create user '%s' in '%s': %s",
        username, ns->name, r->error);
    db_result_free(r);
    return(FAIL);
  }

  db_result_free(r);

  clam(CLAM_INFO, "namespace_user_create_nopass",
      "created password-less user '%s' in namespace '%s'",
      username, ns->name);

  // Auto-add to built-in groups.
  namespace_member_add(ns, username, NAMESPACE_GROUP_EVERYONE, 0);
  namespace_member_add(ns, username, NAMESPACE_GROUP_USER, 0);

  namespace_cache_invalidate(ns);
  return(SUCCESS);
}

bool
namespace_user_delete(const namespace_t *ns, const char *username)
{
  char *esc_user;
  char sql[256];
  db_result_t *r;
  bool deleted;
  if(!namespace_ready || ns == NULL || username == NULL)
    return(FAIL);

  esc_user = db_escape(username);

  if(esc_user == NULL)
    return(FAIL);

  // Purge temporary identities first: the DB rows die via CASCADE,
  // but the in-memory cache must not outlive the user.
  namespace_tmfa_del(ns, username, NULL);

  snprintf(sql, sizeof(sql),
      "DELETE FROM namespace_user WHERE ns_id = %u AND username = '%s'",
      ns->id, esc_user);

  mem_free(esc_user);

  r = db_result_alloc();

  if(db_query(sql, r) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace_user_delete",
        "cannot delete user '%s' from '%s': %s",
        username, ns->name, r->error);
    db_result_free(r);
    return(FAIL);
  }

  deleted = (r->rows_affected > 0);

  db_result_free(r);

  if(!deleted)
  {
    clam(CLAM_WARN, "namespace_user_delete",
        "user '%s' not found in '%s'", username, ns->name);
    return(FAIL);
  }

  clam(CLAM_INFO, "namespace_user_delete",
      "deleted user '%s' from namespace '%s'", username, ns->name);

  namespace_cache_invalidate(ns);
  return(SUCCESS);
}

bool
namespace_user_exists(const namespace_t *ns, const char *username)
{
  char *esc_user;
  char sql[256];
  db_result_t *r;
  bool exists;
  if(!namespace_ready || ns == NULL || username == NULL)
    return(false);

  esc_user = db_escape(username);

  if(esc_user == NULL)
    return(false);


  snprintf(sql, sizeof(sql),
      "SELECT 1 FROM namespace_user WHERE ns_id = %u AND username = '%s'",
      ns->id, esc_user);

  mem_free(esc_user);

  r = db_result_alloc();

  if(db_query(sql, r) != SUCCESS)
  {
    db_result_free(r);
    return(false);
  }

  exists = (r->rows > 0);

  db_result_free(r);

  return(exists);
}

bool
namespace_user_lookup_ci(const namespace_t *ns, const char *username,
    char *out, size_t cap)
{
  char        *esc_user;
  char         sql[256];
  db_result_t *r;
  bool         found;

  if(!namespace_ready || ns == NULL || username == NULL ||
     out == NULL || cap == 0)
    return(false);

  esc_user = db_escape(username);

  if(esc_user == NULL)
    return(false);

  // Case-insensitive *equality*, never ILIKE: db_escape neutralizes
  // quotes and nothing else, and '_' is a legal username byte — as a
  // pattern it is a single-character wildcard, so "a_ice" would resolve
  // to "alice" and hand back another user's canonical name.
  snprintf(sql, sizeof(sql),
      "SELECT username FROM namespace_user WHERE ns_id = %u"
      " AND LOWER(username) = LOWER('%s') LIMIT 1",
      ns->id, esc_user);

  mem_free(esc_user);

  r = db_result_alloc();

  if(db_query(sql, r) != SUCCESS)
  {
    db_result_free(r);
    return(false);
  }

  found = (r->rows > 0 && r->cols > 0);

  if(found)
    snprintf(out, cap, "%s", r->data[0]);

  db_result_free(r);

  return(found);
}

bool
namespace_user_set_password(const namespace_t *ns, const char *username,
    const char *old_password, const char *new_password)
{
  namespace_auth_t result;
  char encoded[ARGON2_ENC_LEN];
  char *esc_user;
  char sql[512];
  db_result_t *r;
  char *esc_hash;
  if(!namespace_ready || ns == NULL || username == NULL)
    return(FAIL);

  // Verify old password first.
  result = namespace_auth(ns, username, old_password, NULL);

  if(result != NAMESPACE_AUTH_OK)
  {
    clam(CLAM_WARN, "namespace_user_set_password",
        "old password verification failed for '%s' in '%s'",
        username, ns->name);
    return(FAIL);
  }

  // Validate new password.
  if(namespace_password_check(new_password) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace_user_set_password",
        "new password does not meet policy for '%s'", username);
    return(FAIL);
  }

  // Hash the new password.

  if(hash_password(new_password, encoded, sizeof(encoded)) != SUCCESS)
    return(FAIL);

  // Update in database.
  esc_user = db_escape(username);
  esc_hash = db_escape(encoded);

  if(esc_user == NULL || esc_hash == NULL)
  {
    if(esc_user != NULL) mem_free(esc_user);
    if(esc_hash != NULL) mem_free(esc_hash);
    return(FAIL);
  }


  snprintf(sql, sizeof(sql),
      "UPDATE namespace_user SET passhash = '%s' "
      "WHERE ns_id = %u AND username = '%s'",
      esc_hash, ns->id, esc_user);

  mem_free(esc_user);
  mem_free(esc_hash);

  r = db_result_alloc();

  if(db_query(sql, r) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace_user_set_password",
        "cannot update password for '%s': %s", username, r->error);
    db_result_free(r);
    return(FAIL);
  }

  db_result_free(r);

  clam(CLAM_INFO, "namespace_user_set_password",
      "password changed for '%s' in '%s'", username, ns->name);

  return(SUCCESS);
}

// Authentication

namespace_auth_t
namespace_auth(const namespace_t *ns, const char *username,
    const char *password, const char *method_ctx)
{
  char *esc_user;
  char sql[256];
  db_result_t *r;
  const char *stored_hash;
  char *hash_copy;
  bool match;
  __atomic_add_fetch(&namespace_stat_auth_attempts, 1, __ATOMIC_RELAXED);

  if(!namespace_ready || ns == NULL || username == NULL || password == NULL)
    return(NAMESPACE_AUTH_ERR);

  // Fetch the stored hash from the database.
  esc_user = db_escape(username);

  if(esc_user == NULL)
    return(NAMESPACE_AUTH_ERR);


  snprintf(sql, sizeof(sql),
      "SELECT passhash FROM namespace_user "
      "WHERE ns_id = %u AND username = '%s'",
      ns->id, esc_user);

  mem_free(esc_user);

  r = db_result_alloc();

  if(db_query(sql, r) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace_auth", "DB error for '%s': %s",
        username, r->error);
    db_result_free(r);
    return(NAMESPACE_AUTH_ERR);
  }

  if(r->rows == 0)
  {
    db_result_free(r);
    __atomic_add_fetch(&namespace_stat_auth_failures, 1, __ATOMIC_RELAXED);
    clam(CLAM_DEBUG, "namespace_auth",
        "user '%s' not found in '%s'", username, ns->name);
    return(NAMESPACE_AUTH_BAD_USER);
  }

  stored_hash = db_result_get(r, 0, 0);

  if(stored_hash == NULL || stored_hash[0] == '\0')
  {
    db_result_free(r);
    clam(CLAM_WARN, "namespace_auth",
        "user '%s' in '%s' has no password set", username, ns->name);
    return(NAMESPACE_AUTH_NO_HASH);
  }

  // Copy hash before freeing result (pointer invalidated by free).
  hash_copy = mem_strdup("namespace", "hash", stored_hash);

  db_result_free(r);

  // Verify password against stored hash.
  match = verify_password(hash_copy, password);

  mem_free(hash_copy);

  if(match != SUCCESS)
  {
    __atomic_add_fetch(&namespace_stat_auth_failures, 1, __ATOMIC_RELAXED);
    clam(CLAM_DEBUG, "namespace_auth",
        "password mismatch for '%s' in '%s'", username, ns->name);
    return(NAMESPACE_AUTH_BAD_PASS);
  }

  // Log successful authentication with method context if provided.
  if(method_ctx != NULL && method_ctx[0] != '\0')
    clam(CLAM_INFO, "namespace_auth",
        "'%s' authenticated in '%s' (method: %s)",
        username, ns->name, method_ctx);

  else
    clam(CLAM_INFO, "namespace_auth",
        "'%s' authenticated in '%s'", username, ns->name);

  return(NAMESPACE_AUTH_OK);
}

// Group operations

static bool
validate_groupname(const char *name)
{
  size_t len;
  if(name == NULL || name[0] == '\0')
    return(FAIL);

  len = 0;

  for(const char *p = name; *p != '\0'; p++)
  {
    if(!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z')
          || (*p >= '0' && *p <= '9')))
      return(FAIL);

    len++;

    if(len >= NAMESPACE_GROUP_SZ)
      return(FAIL);
  }

  return(SUCCESS);
}

bool
namespace_group_create(const namespace_t *ns, const char *name)
{
  char *esc_name;
  char sql[256];
  db_result_t *r;
  if(!namespace_ready || ns == NULL)
    return(FAIL);

  if(validate_groupname(name) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace_group_create",
        "invalid group name '%s'", name ? name : "(null)");
    return(FAIL);
  }

  esc_name = db_escape(name);

  if(esc_name == NULL)
    return(FAIL);


  snprintf(sql, sizeof(sql),
      "INSERT INTO namespace_group (ns_id, name) VALUES (%u, '%s')",
      ns->id, esc_name);

  mem_free(esc_name);

  r = db_result_alloc();

  if(db_query(sql, r) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace_group_create",
        "cannot create group '%s' in '%s': %s",
        name, ns->name, r->error);
    db_result_free(r);
    return(FAIL);
  }

  db_result_free(r);

  clam(CLAM_INFO, "namespace_group_create",
      "created group '%s' in namespace '%s'", name, ns->name);

  return(SUCCESS);
}

bool
namespace_group_delete(const namespace_t *ns, const char *name)
{
  char *esc_name;
  char sql[256];
  db_result_t *r;
  bool deleted;
  if(!namespace_ready || ns == NULL || name == NULL)
    return(FAIL);

  if(namespace_group_is_builtin(name))
  {
    clam(CLAM_WARN, "namespace_group_delete",
        "cannot delete built-in group '%s'", name);
    return(FAIL);
  }

  esc_name = db_escape(name);

  if(esc_name == NULL)
    return(FAIL);


  snprintf(sql, sizeof(sql),
      "DELETE FROM namespace_group WHERE ns_id = %u AND name = '%s'",
      ns->id, esc_name);

  mem_free(esc_name);

  r = db_result_alloc();

  if(db_query(sql, r) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace_group_delete",
        "cannot delete group '%s' from '%s': %s",
        name, ns->name, r->error);
    db_result_free(r);
    return(FAIL);
  }

  deleted = (r->rows_affected > 0);

  db_result_free(r);

  if(!deleted)
  {
    clam(CLAM_WARN, "namespace_group_delete",
        "group '%s' not found in '%s'", name, ns->name);
    return(FAIL);
  }

  clam(CLAM_INFO, "namespace_group_delete",
      "deleted group '%s' from namespace '%s'", name, ns->name);

  return(SUCCESS);
}

bool
namespace_group_exists(const namespace_t *ns, const char *name)
{
  char *esc_name;
  char sql[256];
  db_result_t *r;
  bool exists;
  if(!namespace_ready || ns == NULL || name == NULL)
    return(false);

  esc_name = db_escape(name);

  if(esc_name == NULL)
    return(false);


  snprintf(sql, sizeof(sql),
      "SELECT 1 FROM namespace_group WHERE ns_id = %u AND name = '%s'",
      ns->id, esc_name);

  mem_free(esc_name);

  r = db_result_alloc();

  if(db_query(sql, r) != SUCCESS)
  {
    db_result_free(r);
    return(false);
  }

  exists = (r->rows > 0);

  db_result_free(r);

  return(exists);
}

// Membership operations

bool
namespace_member_add(const namespace_t *ns, const char *username,
    const char *group, uint16_t level)
{
  char *esc_user;
  char sql[512];
  db_result_t *r;
  bool added;
  char *esc_group;
  if(!namespace_ready || ns == NULL || username == NULL || group == NULL)
    return(FAIL);

  esc_user = db_escape(username);
  esc_group = db_escape(group);

  if(esc_user == NULL || esc_group == NULL)
  {
    if(esc_user != NULL) mem_free(esc_user);
    if(esc_group != NULL) mem_free(esc_group);
    return(FAIL);
  }


  snprintf(sql, sizeof(sql),
      "INSERT INTO namespace_member (user_id, group_id, level) "
      "SELECT u.id, g.id, %u "
      "FROM namespace_user u, namespace_group g "
      "WHERE u.ns_id = %u AND u.username = '%s' "
      "AND g.ns_id = %u AND g.name = '%s'",
      (unsigned)level, ns->id, esc_user, ns->id, esc_group);

  mem_free(esc_user);
  mem_free(esc_group);

  r = db_result_alloc();

  if(db_query(sql, r) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace_member_add",
        "cannot add '%s' to group '%s' in '%s': %s",
        username, group, ns->name, r->error);
    db_result_free(r);
    return(FAIL);
  }

  added = (r->rows_affected > 0);

  db_result_free(r);

  if(!added)
  {
    clam(CLAM_WARN, "namespace_member_add",
        "user '%s' or group '%s' not found in '%s'",
        username, group, ns->name);
    return(FAIL);
  }

  clam(CLAM_INFO, "namespace_member_add",
      "added '%s' to group '%s' in '%s' (level %u)",
      username, group, ns->name, (unsigned)level);

  return(SUCCESS);
}

bool
namespace_member_remove(const namespace_t *ns, const char *username,
    const char *group)
{
  char *esc_user;
  char sql[512];
  db_result_t *r;
  bool removed;
  char *esc_group;
  if(!namespace_ready || ns == NULL || username == NULL || group == NULL)
    return(FAIL);

  esc_user = db_escape(username);
  esc_group = db_escape(group);

  if(esc_user == NULL || esc_group == NULL)
  {
    if(esc_user != NULL) mem_free(esc_user);
    if(esc_group != NULL) mem_free(esc_group);
    return(FAIL);
  }


  snprintf(sql, sizeof(sql),
      "DELETE FROM namespace_member "
      "WHERE user_id = ("
        "SELECT id FROM namespace_user "
        "WHERE ns_id = %u AND username = '%s') "
      "AND group_id = ("
        "SELECT id FROM namespace_group "
        "WHERE ns_id = %u AND name = '%s')",
      ns->id, esc_user, ns->id, esc_group);

  mem_free(esc_user);
  mem_free(esc_group);

  r = db_result_alloc();

  if(db_query(sql, r) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace_member_remove",
        "cannot remove '%s' from group '%s' in '%s': %s",
        username, group, ns->name, r->error);
    db_result_free(r);
    return(FAIL);
  }

  removed = (r->rows_affected > 0);

  db_result_free(r);

  if(!removed)
  {
    clam(CLAM_WARN, "namespace_member_remove",
        "'%s' is not a member of '%s' in '%s'",
        username, group, ns->name);
    return(FAIL);
  }

  clam(CLAM_INFO, "namespace_member_remove",
      "removed '%s' from group '%s' in '%s'",
      username, group, ns->name);

  return(SUCCESS);
}

int32_t
namespace_member_level(const namespace_t *ns, const char *username,
    const char *group)
{
  char *esc_user;
  char sql[512];
  db_result_t *r;
  const char *val;
  char *esc_group;
  int32_t level;
  if(!namespace_ready || ns == NULL || username == NULL || group == NULL)
    return(-1);

  esc_user = db_escape(username);
  esc_group = db_escape(group);

  if(esc_user == NULL || esc_group == NULL)
  {
    if(esc_user != NULL) mem_free(esc_user);
    if(esc_group != NULL) mem_free(esc_group);
    return(-1);
  }


  snprintf(sql, sizeof(sql),
      "SELECT m.level FROM namespace_member m "
      "JOIN namespace_user u ON m.user_id = u.id "
      "JOIN namespace_group g ON m.group_id = g.id "
      "WHERE u.ns_id = %u AND u.username = '%s' "
      "AND g.ns_id = %u AND g.name = '%s'",
      ns->id, esc_user, ns->id, esc_group);

  mem_free(esc_user);
  mem_free(esc_group);

  r = db_result_alloc();

  if(db_query(sql, r) != SUCCESS)
  {
    db_result_free(r);
    return(-1);
  }

  if(r->rows == 0)
  {
    db_result_free(r);
    return(-1);
  }

  val = db_result_get(r, 0, 0);
  level = (val != NULL) ? (int32_t)atoi(val) : 0;

  db_result_free(r);

  return(level);
}

bool
namespace_member_check(const namespace_t *ns, const char *username,
    const char *group)
{
  return(namespace_member_level(ns, username, group) >= 0);
}

bool
namespace_group_create_desc(const namespace_t *ns, const char *name,
    const char *description)
{
  char *esc_name;
  const char *desc;
  char sql[512];
  db_result_t *r;
  char *esc_desc;
  if(!namespace_ready || ns == NULL)
    return(FAIL);

  if(validate_groupname(name) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace_group_create_desc",
        "invalid group name '%s'", name ? name : "(null)");
    return(FAIL);
  }

  esc_name = db_escape(name);

  if(esc_name == NULL)
    return(FAIL);

  desc = (description != NULL) ? description : "";
  esc_desc = db_escape(desc);

  if(esc_desc == NULL)
  {
    mem_free(esc_name);
    return(FAIL);
  }


  snprintf(sql, sizeof(sql),
      "INSERT INTO namespace_group (ns_id, name, description) "
      "VALUES (%u, '%s', '%s')",
      ns->id, esc_name, esc_desc);

  mem_free(esc_name);
  mem_free(esc_desc);

  r = db_result_alloc();

  if(db_query(sql, r) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace_group_create_desc",
        "cannot create group '%s' in '%s': %s",
        name, ns->name, r->error);
    db_result_free(r);
    return(FAIL);
  }

  db_result_free(r);

  clam(CLAM_INFO, "namespace_group_create_desc",
      "created group '%s' in namespace '%s'", name, ns->name);

  return(SUCCESS);
}

bool
namespace_group_is_builtin(const char *name)
{
  if(name == NULL)
    return(false);

  return(strcmp(name, NAMESPACE_GROUP_OWNER) == 0
      || strcmp(name, NAMESPACE_GROUP_ADMIN) == 0
      || strcmp(name, NAMESPACE_GROUP_USER) == 0
      || strcmp(name, NAMESPACE_GROUP_EVERYONE) == 0);
}

bool
namespace_group_set_description(const namespace_t *ns, const char *name,
    const char *description)
{
  char *esc_name;
  char *esc_desc;
  char sql[512];
  db_result_t *r;
  if(!namespace_ready || ns == NULL || name == NULL || description == NULL)
    return(FAIL);

  if(!namespace_group_exists(ns, name))
  {
    clam(CLAM_WARN, "namespace_group_set_desc",
        "group '%s' not found in '%s'", name, ns->name);
    return(FAIL);
  }

  esc_name = db_escape(name);

  if(esc_name == NULL)
    return(FAIL);

  esc_desc = db_escape(description);

  if(esc_desc == NULL)
  {
    mem_free(esc_name);
    return(FAIL);
  }


  snprintf(sql, sizeof(sql),
      "UPDATE namespace_group SET description = '%s' "
      "WHERE ns_id = %u AND name = '%s'",
      esc_desc, ns->id, esc_name);

  mem_free(esc_name);
  mem_free(esc_desc);

  r = db_result_alloc();

  if(db_query(sql, r) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace_group_set_desc",
        "cannot update group '%s' in '%s': %s",
        name, ns->name, r->error);
    db_result_free(r);
    return(FAIL);
  }

  db_result_free(r);

  clam(CLAM_INFO, "namespace_group_set_desc",
      "updated description for group '%s' in '%s'", name, ns->name);

  return(SUCCESS);
}

bool
namespace_member_set_level(const namespace_t *ns, const char *username,
    const char *group, uint16_t level)
{
  char *esc_user;
  char sql[512];
  db_result_t *r;
  bool updated;
  char *esc_group;
  if(!namespace_ready || ns == NULL || username == NULL || group == NULL)
    return(FAIL);

  esc_user = db_escape(username);
  esc_group = db_escape(group);

  if(esc_user == NULL || esc_group == NULL)
  {
    if(esc_user != NULL) mem_free(esc_user);
    if(esc_group != NULL) mem_free(esc_group);
    return(FAIL);
  }


  snprintf(sql, sizeof(sql),
      "UPDATE namespace_member SET level = %u "
      "WHERE user_id = ("
        "SELECT id FROM namespace_user "
        "WHERE ns_id = %u AND username = '%s') "
      "AND group_id = ("
        "SELECT id FROM namespace_group "
        "WHERE ns_id = %u AND name = '%s')",
      (unsigned)level, ns->id, esc_user, ns->id, esc_group);

  mem_free(esc_user);
  mem_free(esc_group);

  r = db_result_alloc();

  if(db_query(sql, r) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace_member_set_level",
        "cannot update level for '%s' in group '%s': %s",
        username, group, r->error);
    db_result_free(r);
    return(FAIL);
  }

  updated = (r->rows_affected > 0);

  db_result_free(r);

  if(!updated)
  {
    clam(CLAM_WARN, "namespace_member_set_level",
        "'%s' is not a member of '%s' in '%s'",
        username, group, ns->name);
    return(FAIL);
  }

  clam(CLAM_INFO, "namespace_member_set_level",
      "set level %u for '%s' in group '%s' of '%s'",
      (unsigned)level, username, group, ns->name);

  return(SUCCESS);
}

// Admin password reset

// Reset a user's password without requiring the old password.
// Intended for administrative use only. New password must meet policy.
// new_password: replacement password (must meet policy)
bool
namespace_user_reset_password(const namespace_t *ns, const char *username,
    const char *new_password)
{
  char encoded[ARGON2_ENC_LEN];
  char *esc_user;
  char sql[512];
  db_result_t *r;
  char *esc_hash;
  if(!namespace_ready || ns == NULL || username == NULL
      || new_password == NULL)
    return(FAIL);

  if(!namespace_user_exists(ns, username))
  {
    clam(CLAM_WARN, "namespace_user_reset_password",
        "user '%s' not found in '%s'", username, ns->name);
    return(FAIL);
  }

  if(namespace_password_check(new_password) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace_user_reset_password",
        "new password does not meet policy for '%s'", username);
    return(FAIL);
  }


  if(hash_password(new_password, encoded, sizeof(encoded)) != SUCCESS)
    return(FAIL);

  esc_user = db_escape(username);
  esc_hash = db_escape(encoded);

  if(esc_user == NULL || esc_hash == NULL)
  {
    if(esc_user != NULL) mem_free(esc_user);
    if(esc_hash != NULL) mem_free(esc_hash);
    return(FAIL);
  }


  snprintf(sql, sizeof(sql),
      "UPDATE namespace_user SET passhash = '%s' "
      "WHERE ns_id = %u AND username = '%s'",
      esc_hash, ns->id, esc_user);

  mem_free(esc_user);
  mem_free(esc_hash);

  r = db_result_alloc();

  if(db_query(sql, r) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace_user_reset_password",
        "cannot reset password for '%s': %s", username, r->error);
    db_result_free(r);
    return(FAIL);
  }

  db_result_free(r);

  clam(CLAM_INFO, "namespace_user_reset_password",
      "password reset for '%s' in '%s'", username, ns->name);

  return(SUCCESS);
}

uint32_t
namespace_user_id(const namespace_t *ns, const char *username)
{
  if(ns == NULL || username == NULL || username[0] == '\0') return(0);
  return(namespace_get_user_id(ns, username));
}

uint32_t
namespace_get_user_id(const namespace_t *ns, const char *username)
{
  char *esc_user = db_escape(username);

  char sql[256];
  db_result_t *r;
  const char *id_str;
  uint32_t id;
  if(esc_user == NULL)
    return(0);


  snprintf(sql, sizeof(sql),
      "SELECT id FROM namespace_user WHERE ns_id = %u AND username = '%s'",
      ns->id, esc_user);

  mem_free(esc_user);

  r = db_result_alloc();

  if(db_query(sql, r) != SUCCESS || r->rows == 0)
  {
    db_result_free(r);
    return(0);
  }

  id_str = db_result_get(r, 0, 0);
  id = (id_str != NULL) ? (uint32_t)strtoul(id_str, NULL, 10) : 0;

  db_result_free(r);

  return(id);
}

// KV configuration

// Load password policy and MFA configuration from the KV store.
// Clamps values to sane bounds (pass_min >= 4, max_mfa 1..100).
static void
namespace_load_config(void)
{
  namespace_cfg.pass_min = (uint32_t)kv_get_uint("core.namespace.pass_min");
  namespace_cfg.pass_max = (uint32_t)kv_get_uint("core.namespace.pass_max");
  namespace_cfg.max_mfa  = (uint32_t)kv_get_uint("core.namespace.max_mfa");

  if(namespace_cfg.pass_min < 4)   namespace_cfg.pass_min = 4;
  if(namespace_cfg.pass_max < namespace_cfg.pass_min)
    namespace_cfg.pass_max = namespace_cfg.pass_min;
  if(namespace_cfg.pass_max > 512) namespace_cfg.pass_max = 512;

  if(namespace_cfg.max_mfa < 1)    namespace_cfg.max_mfa = 1;
  if(namespace_cfg.max_mfa > 100)  namespace_cfg.max_mfa = 100;
}

static void
namespace_kv_changed(const char *key, void *data)
{
  (void)key;
  (void)data;
  namespace_load_config();
}

// Register namespace KV configuration keys (pass_min, pass_max, max_mfa)
// with defaults and change callbacks, then load initial values.
void
namespace_register_config(void)
{
  kv_register("core.namespace.pass_min", KV_UINT32, "8",
      namespace_kv_changed, NULL, "Minimum password length");
  kv_register("core.namespace.pass_max", KV_UINT32, "128",
      namespace_kv_changed, NULL, "Maximum password length");
  kv_register("core.namespace.max_mfa", KV_UINT32, "10",
      namespace_kv_changed, NULL, "Maximum MFA tokens per user");
  namespace_load_config();
}
