#ifndef BM_NAMESPACE_H
#define BM_NAMESPACE_H

#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#define NAMESPACE_NAME_SZ  64
#define NAMESPACE_USER_SZ  31        // 30-char alphanumeric username + null
#define NAMESPACE_GROUP_SZ 31        // 30-char alphanumeric group name + null
#define NAMESPACE_DESC_SZ  101       // 100-char description + null
#define NAMESPACE_MFA_PATTERN_SZ 201 // 200-char MFA pattern + null
#define NAMESPACE_UUID_SZ  37        // 36-char UUID + null
#define NAMESPACE_PASS_SZ  101       // 100-char passphrase + null

// Password policy default constraints (effective values loaded from KV).
#define NAMESPACE_PASS_MIN_DEFAULT  10
#define NAMESPACE_PASS_MAX_DEFAULT  128

// Method context size for second-factor data (e.g., hostname/IP).
#define NAMESPACE_MCTX_SZ     256

// Built-in group names. These are created automatically when a
// namespace is first loaded or created, and cannot be deleted.
#define NAMESPACE_GROUP_OWNER    "owner"
#define NAMESPACE_GROUP_ADMIN    "admin"
#define NAMESPACE_GROUP_USER     "user"
#define NAMESPACE_GROUP_EVERYONE "everyone"

// Hard-coded owner user. The '@' prefix prevents collision with
// normal alphanumeric usernames. This user bypasses all permission
// checks and is a member of all built-in groups with level 65535.
#define NAMESPACE_OWNER_USER   "@owner"
#define NAMESPACE_OWNER_LEVEL  65535

typedef enum
{
  NAMESPACE_AUTH_OK,             // authentication succeeded
  NAMESPACE_AUTH_BAD_USER,       // username not found
  NAMESPACE_AUTH_BAD_PASS,       // password mismatch
  NAMESPACE_AUTH_NO_HASH,        // user has no password set
  NAMESPACE_AUTH_ERR             // internal error (DB, hashing, etc.)
} namespace_auth_t;

typedef struct namespace
{
  uint32_t          id;                      // DB primary key
  char              name[NAMESPACE_NAME_SZ]; // unique namespace name
  time_t            created;
  void             *mfa_cache;               // opaque (namespace_cache_t *)
  void             *tmfa_cache;              // opaque (tmfa_cache_t *)
  struct namespace *next;                    // linked list chain
} namespace_t;

typedef struct
{
  uint32_t namespaces;        // loaded namespaces
  uint32_t users;             // total users across namespaces (from DB)
  uint64_t auth_attempts;     // lifetime identify attempts
  uint64_t auth_failures;     // lifetime failed attempts
  uint64_t mfa_matches;       // lifetime successful MFA auto-matches
  uint64_t discoveries;       // lifetime user discovery events
} namespace_stats_t;

void namespace_get_stats(namespace_stats_t *out);

// Must be called after db_init(). Loads all existing namespaces from
// the database.
bool namespace_init(void);

// Frees all in-memory records.
void namespace_exit(void);

// Must be called after cmd_init().
void namespace_register_commands(void);

// Must be called after kv_init() and kv_load().
void namespace_register_config(void);

// Find or create a namespace by name. If the namespace does not exist,
// it is created in the database and loaded.
namespace_t *namespace_get(const char *name);

// Does not create.
namespace_t *namespace_find(const char *name);

namespace_t *namespace_find_id(uint32_t id);

// Deletes namespace and all its users, groups, and memberships
// (CASCADE) and frees it.
bool namespace_delete(const char *name);

uint32_t namespace_count(void);

// Return the first loaded namespace, or NULL if none. For system-level
// dispatchers (e.g., botmanctl) that lack a bot-bound namespace but need
// to resolve identity against a real namespace.
namespace_t *namespace_first(void);

// Password is validated against policy and hashed with argon2id before
// storage.
bool namespace_user_create(const namespace_t *ns, const char *username,
    const char *password);

// Create a user without a password. The user must later set a password
// via namespace_user_set_password() or admin reset. Intended for user
// discovery: auto-created accounts from MFA patterns.
bool namespace_user_create_nopass(const namespace_t *ns, const char *username);

// Also removes group memberships (CASCADE).
bool namespace_user_delete(const namespace_t *ns, const char *username);

bool namespace_user_exists(const namespace_t *ns, const char *username);

// Case-insensitive match against a namespace's usernames. On a hit,
// copies the canonically-stored username (not the caller's token) into
// `out` and returns true.
bool namespace_user_lookup_ci(const namespace_t *ns, const char *username,
    char *out, size_t cap);

// Old password must verify first. New password is validated against
// policy and re-hashed.
bool namespace_user_set_password(const namespace_t *ns, const char *username,
    const char *old_password, const char *new_password);

// Verifies username/password against stored hash. method_ctx is
// optional context contributed by the method plugin (e.g., hostname/IP
// from IRC) for logging and future MFA use.
namespace_auth_t namespace_auth(const namespace_t *ns, const char *username,
    const char *password, const char *method_ctx);

bool namespace_password_check(const char *password);

bool namespace_group_create(const namespace_t *ns, const char *name);

bool namespace_group_create_desc(const namespace_t *ns, const char *name,
    const char *description);

// Returns true if name is owner, admin, user, or everyone.
bool namespace_group_is_builtin(const char *name);

// Also removes all memberships (CASCADE). Built-in groups (owner,
// admin, user, everyone) cannot be deleted.
bool namespace_group_delete(const namespace_t *ns, const char *name);

bool namespace_group_set_description(const namespace_t *ns, const char *name,
    const char *description);

bool namespace_group_exists(const namespace_t *ns, const char *name);

// Both user and group must exist in the same namespace. Higher levels
// grant access to more commands. level is 0-65535.
bool namespace_member_add(const namespace_t *ns, const char *username,
    const char *group, uint16_t level);

bool namespace_member_remove(const namespace_t *ns, const char *username,
    const char *group);

// Primary authorization primitive used by the command system. Returns
// level (>= 0) if member, -1 if not a member or error.
int32_t namespace_member_level(const namespace_t *ns, const char *username,
    const char *group);

// Equivalent to: namespace_member_level(ns, username, group) >= 0.
bool namespace_member_check(const namespace_t *ns, const char *username,
    const char *group);

// User must already be a member.
bool namespace_member_set_level(const namespace_t *ns, const char *username,
    const char *group, uint16_t level);

bool namespace_user_set_description(const namespace_t *ns, const char *username,
    const char *description);

// Add an MFA pattern for a user. The pattern must be in the format
// handle!username@hostname where glob characters (* and ?) are
// allowed in the handle and hostname portions. Security constraints:
// - handle must contain at least 3 non-glob characters
// - hostname must contain at least 6 non-glob characters
// - all-glob patterns are rejected
// Maximum patterns per user is configurable (core.namespace.max_mfa).
bool namespace_user_add_mfa(const namespace_t *ns, const char *username,
    const char *pattern);

bool namespace_user_remove_mfa(const namespace_t *ns, const char *username,
    const char *pattern);

typedef void (*namespace_mfa_iter_cb_t)(const char *pattern, void *data);

void namespace_user_list_mfa(const namespace_t *ns, const char *username,
    namespace_mfa_iter_cb_t cb, void *data);

bool namespace_user_has_mfa(const namespace_t *ns, const char *username);

// Match an MFA string against all patterns in a namespace.
// The input is a raw MFA string in the format handle!username@hostname
// (e.g., "doc!docdrow@laptop.theshearerfamily.com"). Each user's MFA
// patterns are checked. The username component of the pattern must
// match exactly; handle and hostname use glob matching (* and ?).
// First match wins. Returns username (static buffer, valid until next
// call), or NULL.
const char *namespace_mfa_match(const namespace_t *ns, const char *mfa_string);

// Resolve the working namespace for a command context, mirroring the
// /namespace cd resolution chain: bot session cd → bot binding for in-bot
// dispatch, or per-client botmanctl session for console dispatch.
// Returns NULL after sending a "no namespace set" error to the caller.
struct cmd_ctx;
namespace_t *namespace_session_resolve(const struct cmd_ctx *ctx);

bool namespace_user_set_passphrase(const namespace_t *ns, const char *username,
    const char *passphrase);

// Used by subsystems that need to attach per-user rows (e.g.,
// memory.conversation_log). Returns user id, or 0 if not found.
uint32_t namespace_user_id(const namespace_t *ns, const char *username);

// Called when any user event is witnessed that matches an MFA pattern.
bool namespace_user_touch_lastseen(const namespace_t *ns, const char *username,
    const char *method, const char *mfa_string);

// ts_out is set to 0 if never seen.
bool namespace_user_get_lastseen(const namespace_t *ns, const char *username,
    time_t *ts_out, char *method_out, size_t method_sz,
    char *mfa_out, size_t mfa_sz);

// When enabled, the bot will automatically create a session for a user
// whose MFA pattern matches.
bool namespace_user_get_autoidentify(const namespace_t *ns,
    const char *username);

bool namespace_user_set_autoidentify(const namespace_t *ns,
    const char *username, bool value);

// Per-user /namespace cd override — the namespace name a user's admin
// commands operate on, persistent across identities and restarts.
// Empty string means "use the bot's bound namespace".
bool namespace_user_get_cd(const namespace_t *ns, const char *username,
    char *out, size_t out_sz);

bool namespace_user_set_cd(const namespace_t *ns, const char *username,
    const char *cd_name);

// Temporary MFAs — the logins minted by !identify.
//
// Unlike permanent user_mfa patterns (globs, stateless, no expiry), a
// temporary MFA is bound to the identifying sender's KEY: the part of
// their metadata that stays the same for as long as they are the same
// session on that method (IRC: user@host, so a nick change keeps it).
// method_identity_key() derives it; every call below takes the key,
// never raw metadata. An entry also records the bot and method kind
// that minted it, and its idle window is that bot's
// bot.<bot>.<kind>.identtimeout, read live (0 = never expires).
//
// Its clock is reset three ways: a resolve (the sender acted as the
// user), namespace_tmfa_seen (the method saw the sender do anything), and
// the sweep (the sender still shares a group chat with the bot). None
// of the three revives an entry already past its window — presence
// vouches for continuity only while sweeps come often enough to see
// it. A resolve past the window deletes the entry and reports
// TMFA_EXPIRED once so the caller can notify; the sweep deletes
// silently. Rows persist in user_mfa_temp and reload with the
// namespace.

// Obligation: success is TMFA_OK == 1, not 0, so a two-state test of
// this reports a match as a failure. Switch on it. TMFA_EXPIRED carries
// the notify-once obligation described above; TMFA_NONE carries none.
typedef enum
{
  TMFA_NONE,                  // no entry matches this key
  TMFA_OK,                    // matched and refreshed; user_out filled
  TMFA_EXPIRED                // matched, idled out, deleted; user_out filled
} tmfa_result_t;

// Upsert a temp MFA for the user (re-identify refreshes the stamp).
// Capped at NAMESPACE_TMFA_MAX entries per user; the stalest is evicted.
bool namespace_tmfa_add(namespace_t *ns, const char *username, const char *bot,
    const char *kind, const char *key);

// The per-message hot path: cache only, no DB query on hit. user_out
// receives the username for OK and EXPIRED.
tmfa_result_t namespace_tmfa_resolve(namespace_t *ns, const char *kind,
    const char *key, char *user_out, size_t user_sz);

// The method saw this key act. Refreshes every entry still inside its
// window and deletes none, so the resolve that follows a user's own
// line is still the one that tells them they expired.
void namespace_tmfa_seen(namespace_t *ns, const char *kind, const char *key);

// The key left the method entirely (IRC QUIT): every entry bound to it
// ends. returns: number of entries removed
uint32_t namespace_tmfa_drop(namespace_t *ns, const char *kind,
    const char *key);

// key == NULL removes every entry the user holds.
// returns: number of entries removed
uint32_t namespace_tmfa_del(const namespace_t *ns, const char *username,
    const char *key);

typedef void (*namespace_tmfa_iter_cb_t)(const char *username,
    const char *key, time_t created, time_t last_seen, void *data);

void namespace_tmfa_iterate(const namespace_t *ns, namespace_tmfa_iter_cb_t cb,
    void *data);

// What the sweep learns about one entry from the bot that minted it.
// ORPHAN (that bot no longer exists) ends the entry whatever its idle
// time, because nothing is left to read its window from.
typedef enum
{
  TMFA_ABSENT = 0,            // shares no group chat with the minting bot
  TMFA_PRESENT,               // still in a group chat with it
  TMFA_ORPHAN                 // the minting bot is gone
} tmfa_presence_t;

// Called with no namespace lock held; may call into method drivers.
typedef tmfa_presence_t (*namespace_tmfa_presence_cb_t)(const char *bot,
    const char *kind, const char *key, void *data);

#define NAMESPACE_TMFA_SWEEP_SEC 300 // min seconds between sweeps

// True at most once per NAMESPACE_TMFA_SWEEP_SEC per namespace — the
// caller that gets true owes one namespace_tmfa_sweep().
bool namespace_tmfa_sweep_due(namespace_t *ns);

// Expire every entry past its window or orphaned; refresh every entry
// inside it whose key `presence` reports PRESENT. Deletes and DB
// writes happen here, so run it on a worker, not a socket thread.
void namespace_tmfa_sweep(namespace_t *ns,
    namespace_tmfa_presence_cb_t presence, void *data);

// Unlike namespace_mfa_match() which searches all users, this checks only
// the patterns belonging to the specified user.
bool namespace_user_mfa_match(const namespace_t *ns, const char *username,
    const char *mfa_string);

typedef void (*namespace_user_iter_cb_t)(const char *username,
    const char *uuid, const char *description, void *data);

void namespace_user_iterate(const namespace_t *ns,
    namespace_user_iter_cb_t cb, void *data);

typedef void (*namespace_group_iter_cb_t)(const char *name,
    const char *description, void *data);

void namespace_group_iterate(const namespace_t *ns,
    namespace_group_iter_cb_t cb, void *data);

typedef void (*namespace_membership_iter_cb_t)(const char *group,
    uint16_t level, void *data);

void namespace_membership_iterate(const namespace_t *ns, const char *username,
    namespace_membership_iter_cb_t cb, void *data);

typedef void (*namespace_group_members_iter_cb_t)(const char *username,
    uint16_t level, void *data);

void namespace_group_members_iterate(const namespace_t *ns,
    const char *groupname,
    namespace_group_members_iter_cb_t cb, void *data);

bool namespace_user_get_info(const namespace_t *ns, const char *username,
    char *uuid_out, size_t uuid_sz,
    char *desc_out, size_t desc_sz);

// Intended for administrative use only. New password must meet policy.
bool namespace_user_reset_password(const namespace_t *ns, const char *username,
    const char *new_password);

typedef void (*namespace_iter_cb_t)(const char *name, void *data);

void namespace_iterate(namespace_iter_cb_t cb, void *data);

// Returns true if username matches NAMESPACE_OWNER_USER. NULL returns false.
bool namespace_is_owner(const char *username);

#ifdef NAMESPACE_INTERNAL

#include "common.h"
#include "clam.h"
#include "db.h"
#include "kv.h"
#include "alloc.h"

#include <argon2.h>
#include <uuid/uuid.h>

// Shared internal state — defined in namespace.c, used across split files.
extern namespace_t     *namespace_list;
extern pthread_mutex_t  namespace_mutex;
extern uint32_t         namespace_total;
extern bool             namespace_ready;

// Atomic, no lock needed.
extern uint64_t         namespace_stat_auth_attempts;
extern uint64_t         namespace_stat_auth_failures;
extern uint64_t         namespace_stat_mfa_matches;
extern uint64_t         namespace_stat_discoveries;

// Argon2id parameters.
#define ARGON2_T_COST    3          // iterations
#define ARGON2_M_COST    65536      // 64 MiB memory
#define ARGON2_P_COST    1          // parallelism
#define ARGON2_SALT_LEN  16         // salt bytes
#define ARGON2_HASH_LEN  32         // hash output bytes
#define ARGON2_ENC_LEN   256        // encoded string buffer

typedef struct
{
  uint32_t pass_min;
  uint32_t pass_max;
  uint32_t max_mfa;
} namespace_cfg_t;

#define NAMESPACE_MAX_MFA_DEFAULT  10

extern namespace_cfg_t namespace_cfg;

#define MFA_CACHE_BUCKETS  64

typedef struct mfa_cache_entry
{
  char                     pattern[NAMESPACE_MFA_PATTERN_SZ];
  char                     username[NAMESPACE_USER_SZ];
  char                     uuid[NAMESPACE_UUID_SZ];
  struct mfa_cache_entry  *next;     // hash chain
} mfa_cache_entry_t;

typedef struct
{
  mfa_cache_entry_t  *buckets[MFA_CACHE_BUCKETS];
  uint32_t            count;         // total entries
  pthread_rwlock_t    lock;
} namespace_cache_t;

// Cache lifecycle (namespace_cache.c).
namespace_cache_t *namespace_cache_create(void);
void namespace_cache_destroy(namespace_cache_t *c);
void namespace_cache_clear(namespace_cache_t *c);
void namespace_cache_populate(namespace_cache_t *c, uint32_t ns_id);
void namespace_cache_invalidate(const namespace_t *ns);
void namespace_cache_ensure(namespace_t *ns);

// Temp-MFA cache (namespace_tmfa.c). One flat list per namespace — entry
// counts are tiny (NAMESPACE_TMFA_MAX per user), exact-match scan only.
#define NAMESPACE_TMFA_MAX          8    // temp MFAs per user; stalest evicted
#define NAMESPACE_TMFA_PERSIST_SEC  60   // min seconds between last_seen writes
#define NAMESPACE_TMFA_BOT_SZ       64   // == BOT_NAME_SZ
#define NAMESPACE_TMFA_KIND_SZ      64   // == METHOD_NAME_SZ

typedef struct tmfa_entry
{
  uint32_t           user_id;
  char               username[NAMESPACE_USER_SZ];
  char               key[NAMESPACE_MFA_PATTERN_SZ];
  char               bot[NAMESPACE_TMFA_BOT_SZ];     // minting bot
  char               kind[NAMESPACE_TMFA_KIND_SZ];   // minting method kind
  time_t             created;
  time_t             last_seen;
  time_t             persisted_at;    // last_seen value last written to DB
  struct tmfa_entry *next;
} tmfa_entry_t;

typedef struct
{
  tmfa_entry_t     *entries;
  uint32_t          count;
  pthread_rwlock_t  lock;
  int64_t           last_sweep;       // __atomic; claimed by namespace_tmfa_sweep_due
} tmfa_cache_t;

void namespace_tmfa_ensure(namespace_t *ns);    // create + populate from DB
void namespace_tmfa_destroy(namespace_t *ns);   // flush dirty stamps, free

// DB user id lookup (namespace.c).
uint32_t namespace_get_user_id(const namespace_t *ns, const char *username);

#endif // NAMESPACE_INTERNAL

#ifdef NAMESPACE_CMD_INTERNAL

#include "common.h"
#include "bot.h"
#include "clam.h"
#include "cmd.h"
#include "colors.h"
#include "db.h"
#include "kv.h"
#include "alloc.h"
#include "validate.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

typedef struct
{
  const cmd_ctx_t *ctx;
  uint32_t         count;
} namespace_cmd_list_state_t;

typedef struct
{
  const cmd_ctx_t *ctx;
  uint32_t         count;
} namespace_cmd_group_state_t;

typedef struct
{
  const cmd_ctx_t *ctx;
  uint32_t         count;
} namespace_cmd_mfa_state_t;

#endif // NAMESPACE_CMD_INTERNAL

#endif // BM_NAMESPACE_H
