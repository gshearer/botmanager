// botmanager — MIT
// In-memory MFA cache: pattern → (username, uuid), populated lazily from DB.

#define NAMESPACE_INTERNAL
#include "namespace.h"
#include "util.h"

#include <string.h>

// MFA cache management

namespace_cache_t *
namespace_cache_create(void)
{
  namespace_cache_t *c = mem_alloc("namespace", "mfa_cache", sizeof(*c));
  memset(c, 0, sizeof(*c));
  pthread_rwlock_init(&c->lock, NULL);
  return(c);
}

// Free all entries and the cache itself.
void
namespace_cache_destroy(namespace_cache_t *c)
{
  if(c == NULL)
    return;

  pthread_rwlock_wrlock(&c->lock);

  for(uint32_t i = 0; i < MFA_CACHE_BUCKETS; i++)
  {
    mfa_cache_entry_t *e = c->buckets[i];

    while(e != NULL)
    {
      mfa_cache_entry_t *next = e->next;
      mem_free(e);
      e = next;
    }

    c->buckets[i] = NULL;
  }

  c->count = 0;

  pthread_rwlock_unlock(&c->lock);
  pthread_rwlock_destroy(&c->lock);
  mem_free(c);
}

// Clear all entries without destroying the cache.
void
namespace_cache_clear(namespace_cache_t *c)
{
  if(c == NULL)
    return;

  for(uint32_t i = 0; i < MFA_CACHE_BUCKETS; i++)
  {
    mfa_cache_entry_t *e = c->buckets[i];

    while(e != NULL)
    {
      mfa_cache_entry_t *next = e->next;
      mem_free(e);
      e = next;
    }

    c->buckets[i] = NULL;
  }

  c->count = 0;
}

// Populate the cache from the database. Caller must hold write lock.
void
namespace_cache_populate(namespace_cache_t *c, uint32_t ns_id)
{
  char         sql[256];
  db_result_t *r;

  namespace_cache_clear(c);

  snprintf(sql, sizeof(sql),
      "SELECT u.uuid, u.username, m.pattern "
      "FROM namespace_user u "
      "JOIN user_mfa m ON u.id = m.user_id "
      "WHERE u.ns_id = %u ORDER BY u.id, m.id",
      ns_id);

  r = db_result_alloc();

  if(db_query(sql, r) != SUCCESS || r->rows == 0)
  {
    db_result_free(r);
    return;
  }

  for(uint32_t i = 0; i < r->rows; i++)
  {
    const char        *uuid     = db_result_get(r, i, 0);
    const char        *username = db_result_get(r, i, 1);
    const char        *pattern  = db_result_get(r, i, 2);
    mfa_cache_entry_t *e;
    uint32_t           bucket;

    if(uuid == NULL || username == NULL || pattern == NULL)
      continue;

    e = mem_alloc("namespace", "mfa_cache_entry", sizeof(*e));

    strlcpy(e->pattern, pattern, NAMESPACE_MFA_PATTERN_SZ);

    strlcpy(e->username, username, NAMESPACE_USER_SZ);

    strlcpy(e->uuid, uuid, NAMESPACE_UUID_SZ);

    bucket = util_fnv1a_ci(pattern) % MFA_CACHE_BUCKETS;
    e->next = c->buckets[bucket];
    c->buckets[bucket] = e;
    c->count++;
  }

  db_result_free(r);
}

// Invalidate (repopulate) a namespace's cache.
void
namespace_cache_invalidate(const namespace_t *ns)
{
  namespace_cache_t *c;

  if(ns == NULL || ns->mfa_cache == NULL)
    return;

  c = (namespace_cache_t *)ns->mfa_cache;

  pthread_rwlock_wrlock(&c->lock);
  namespace_cache_populate(c, ns->id);
  pthread_rwlock_unlock(&c->lock);
}

void
namespace_cache_ensure(namespace_t *ns)
{
  namespace_cache_t *c;

  if(ns->mfa_cache != NULL)
    return;

  c = namespace_cache_create();

  pthread_rwlock_wrlock(&c->lock);
  namespace_cache_populate(c, ns->id);
  pthread_rwlock_unlock(&c->lock);

  ns->mfa_cache = c;
}
