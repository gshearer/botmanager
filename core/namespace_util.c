// botmanager — MIT
// User profile field setters, iteration, and utility helpers.

#define NAMESPACE_INTERNAL
#include "namespace.h"

#include <string.h>

// User profile field setters

static bool
user_set_field(const namespace_t *ns, const char *username,
    const char *column, const char *value, size_t max_len)
{
  char *esc_user;
  char *esc_val;
  char sql[512];
  db_result_t *r;
  bool updated;

  if(!namespace_ready || ns == NULL || username == NULL || value == NULL)
    return(FAIL);

  if(strlen(value) > max_len)
  {
    clam(CLAM_WARN, "namespace", "value too long for %s (max %zu)",
        column, max_len);
    return(FAIL);
  }

  esc_user = db_escape(username);
  esc_val = db_escape(value);
  if(esc_user == NULL || esc_val == NULL)
  {
    if(esc_user != NULL) mem_free(esc_user);
    if(esc_val != NULL) mem_free(esc_val);
    return(FAIL);
  }

  snprintf(sql, sizeof(sql),
      "UPDATE namespace_user SET %s = '%s' "
      "WHERE ns_id = %u AND username = '%s'",
      column, esc_val, ns->id, esc_user);

  mem_free(esc_user);
  mem_free(esc_val);

  r = db_result_alloc();
  if(db_query(sql, r) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace", "cannot update %s for '%s': %s",
        column, username, r->error);
    db_result_free(r);
    return(FAIL);
  }

  updated = (r->rows_affected > 0);
  db_result_free(r);

  return(updated ? SUCCESS : FAIL);
}

bool
namespace_user_set_description(const namespace_t *ns, const char *username,
    const char *description)
{
  return(user_set_field(ns, username, "description",
      description, NAMESPACE_DESC_SZ - 1));
}

bool
namespace_user_set_passphrase(const namespace_t *ns, const char *username,
    const char *passphrase)
{
  return(user_set_field(ns, username, "passphrase",
      passphrase, NAMESPACE_PASS_SZ - 1));
}

// Last-seen tracking

bool
namespace_user_touch_lastseen(const namespace_t *ns, const char *username,
    const char *method, const char *mfa_string)
{
  char *esc_user;
  char *esc_method;
  char *esc_mfa;
  char sql[768];
  db_result_t *r;
  bool updated;

  if(!namespace_ready || ns == NULL || username == NULL)
    return(FAIL);

  esc_user = db_escape(username);
  esc_method = (method != NULL) ? db_escape(method) : NULL;
  esc_mfa = (mfa_string != NULL) ? db_escape(mfa_string) : NULL;

  if(esc_user == NULL)
  {
    if(esc_method != NULL) mem_free(esc_method);
    if(esc_mfa != NULL) mem_free(esc_mfa);
    return(FAIL);
  }

  snprintf(sql, sizeof(sql),
      "UPDATE namespace_user SET lastseen = NOW(), "
      "lastseen_method = '%s', lastseen_mfa = '%s' "
      "WHERE ns_id = %u AND username = '%s'",
      esc_method ? esc_method : "",
      esc_mfa ? esc_mfa : "",
      ns->id, esc_user);

  mem_free(esc_user);
  if(esc_method != NULL) mem_free(esc_method);
  if(esc_mfa != NULL) mem_free(esc_mfa);

  r = db_result_alloc();
  if(db_query(sql, r) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace", "cannot update lastseen for '%s': %s",
        username, r->error);
    db_result_free(r);
    return(FAIL);
  }

  updated = (r->rows_affected > 0);
  db_result_free(r);
  return(updated ? SUCCESS : FAIL);
}

bool
namespace_user_get_lastseen(const namespace_t *ns, const char *username,
    time_t *ts_out, char *method_out, size_t method_sz,
    char *mfa_out, size_t mfa_sz)
{
  char *esc_user;
  char sql[256];
  db_result_t *r;
  const char *ts_str;
  const char *meth;
  const char *mfa;

  if(!namespace_ready || ns == NULL || username == NULL)
    return(FAIL);

  esc_user = db_escape(username);
  if(esc_user == NULL)
    return(FAIL);

  snprintf(sql, sizeof(sql),
      "SELECT EXTRACT(EPOCH FROM lastseen)::BIGINT, "
      "COALESCE(lastseen_method, ''), COALESCE(lastseen_mfa, '') "
      "FROM namespace_user WHERE ns_id = %u AND username = '%s'",
      ns->id, esc_user);

  mem_free(esc_user);

  r = db_result_alloc();
  if(db_query(sql, r) != SUCCESS || r->rows == 0)
  {
    db_result_free(r);
    return(FAIL);
  }

  ts_str = db_result_get(r, 0, 0);
  meth   = db_result_get(r, 0, 1);
  mfa    = db_result_get(r, 0, 2);

  if(ts_out != NULL)
    *ts_out = (ts_str != NULL) ? (time_t)strtoll(ts_str, NULL, 10) : 0;

  if(method_out != NULL && method_sz > 0)
    strlcpy(method_out, meth ? meth : "", method_sz);

  if(mfa_out != NULL && mfa_sz > 0)
    strlcpy(mfa_out, mfa ? mfa : "", mfa_sz);

  db_result_free(r);
  return(SUCCESS);
}

// Listing / iteration

void
namespace_user_iterate(const namespace_t *ns,
    namespace_user_iter_cb_t cb, void *data)
{
  char sql[256];
  db_result_t *r;

  if(!namespace_ready || ns == NULL || cb == NULL)
    return;

  snprintf(sql, sizeof(sql),
      "SELECT username, COALESCE(uuid, ''), COALESCE(description, '') "
      "FROM namespace_user WHERE ns_id = %u ORDER BY username",
      ns->id);

  r = db_result_alloc();
  if(db_query(sql, r) != SUCCESS)
  {
    db_result_free(r);
    return;
  }

  for(uint32_t i = 0; i < r->rows; i++)
  {
    const char *user = db_result_get(r, i, 0);
    const char *uuid = db_result_get(r, i, 1);
    const char *desc = db_result_get(r, i, 2);

    if(user != NULL)
      cb(user, uuid ? uuid : "", desc ? desc : "", data);
  }

  db_result_free(r);
}

void
namespace_group_iterate(const namespace_t *ns,
    namespace_group_iter_cb_t cb, void *data)
{
  char sql[256];
  db_result_t *r;

  if(!namespace_ready || ns == NULL || cb == NULL)
    return;

  snprintf(sql, sizeof(sql),
      "SELECT name, COALESCE(description, '') "
      "FROM namespace_group WHERE ns_id = %u ORDER BY name",
      ns->id);

  r = db_result_alloc();
  if(db_query(sql, r) != SUCCESS)
  {
    db_result_free(r);
    return;
  }

  for(uint32_t i = 0; i < r->rows; i++)
  {
    const char *name = db_result_get(r, i, 0);
    const char *desc = db_result_get(r, i, 1);

    if(name != NULL)
      cb(name, desc ? desc : "", data);
  }

  db_result_free(r);
}

void
namespace_membership_iterate(const namespace_t *ns, const char *username,
    namespace_membership_iter_cb_t cb, void *data)
{
  char *esc_user;
  char sql[512];
  db_result_t *r;

  if(!namespace_ready || ns == NULL || username == NULL || cb == NULL)
    return;

  esc_user = db_escape(username);
  if(esc_user == NULL)
    return;

  snprintf(sql, sizeof(sql),
      "SELECT g.name, m.level FROM namespace_member m "
      "JOIN namespace_user u ON m.user_id = u.id "
      "JOIN namespace_group g ON m.group_id = g.id "
      "WHERE u.ns_id = %u AND u.username = '%s' "
      "ORDER BY g.name",
      ns->id, esc_user);

  mem_free(esc_user);

  r = db_result_alloc();
  if(db_query(sql, r) != SUCCESS)
  {
    db_result_free(r);
    return;
  }

  for(uint32_t i = 0; i < r->rows; i++)
  {
    const char *group = db_result_get(r, i, 0);
    const char *lvl   = db_result_get(r, i, 1);

    if(group != NULL)
      cb(group, (uint16_t)(lvl ? atoi(lvl) : 0), data);
  }

  db_result_free(r);
}

// Group members iteration

void
namespace_group_members_iterate(const namespace_t *ns, const char *groupname,
    namespace_group_members_iter_cb_t cb, void *data)
{
  char *esc_group;
  char sql[512];
  db_result_t *r;

  if(!namespace_ready || ns == NULL || groupname == NULL || cb == NULL)
    return;

  esc_group = db_escape(groupname);
  if(esc_group == NULL)
    return;

  snprintf(sql, sizeof(sql),
      "SELECT u.username, m.level FROM namespace_member m "
      "JOIN namespace_user u ON m.user_id = u.id "
      "JOIN namespace_group g ON m.group_id = g.id "
      "WHERE u.ns_id = %u AND g.name = '%s' "
      "ORDER BY m.level DESC, u.username",
      ns->id, esc_group);

  mem_free(esc_group);

  r = db_result_alloc();
  if(db_query(sql, r) != SUCCESS)
  {
    db_result_free(r);
    return;
  }

  for(uint32_t i = 0; i < r->rows; i++)
  {
    const char *user = db_result_get(r, i, 0);
    const char *lvl  = db_result_get(r, i, 1);

    if(user != NULL)
      cb(user, (uint16_t)(lvl ? atoi(lvl) : 0), data);
  }

  db_result_free(r);
}

// User info lookup

bool
namespace_user_get_info(const namespace_t *ns, const char *username,
    char *uuid_out, size_t uuid_sz,
    char *desc_out, size_t desc_sz)
{
  char *esc_user;
  char sql[256];
  db_result_t *r;
  const char *uuid;
  const char *desc;

  if(!namespace_ready || ns == NULL || username == NULL)
    return(FAIL);

  esc_user = db_escape(username);
  if(esc_user == NULL)
    return(FAIL);

  snprintf(sql, sizeof(sql),
      "SELECT COALESCE(uuid, ''), COALESCE(description, '') "
      "FROM namespace_user WHERE ns_id = %u AND username = '%s'",
      ns->id, esc_user);

  mem_free(esc_user);

  r = db_result_alloc();
  if(db_query(sql, r) != SUCCESS)
  {
    db_result_free(r);
    return(FAIL);
  }

  if(r->rows == 0)
  {
    db_result_free(r);
    return(FAIL);
  }

  uuid = db_result_get(r, 0, 0);
  desc = db_result_get(r, 0, 1);

  if(uuid_out != NULL && uuid_sz > 0)
    strlcpy(uuid_out, uuid ? uuid : "", uuid_sz);

  if(desc_out != NULL && desc_sz > 0)
    strlcpy(desc_out, desc ? desc : "", desc_sz);

  db_result_free(r);
  return(SUCCESS);
}

// Autoidentify flag

bool
namespace_user_get_autoidentify(const namespace_t *ns, const char *username)
{
  char *esc_user;
  char sql[256];
  db_result_t *r;
  const char *val;
  bool result;

  if(!namespace_ready || ns == NULL || username == NULL)
    return(false);

  esc_user = db_escape(username);
  if(esc_user == NULL)
    return(false);

  snprintf(sql, sizeof(sql),
      "SELECT autoidentify FROM namespace_user "
      "WHERE ns_id = %u AND username = '%s'",
      ns->id, esc_user);

  mem_free(esc_user);

  r = db_result_alloc();
  if(db_query(sql, r) != SUCCESS || r->rows == 0)
  {
    db_result_free(r);
    return(false);
  }

  val = db_result_get(r, 0, 0);
  result = (val != NULL && (val[0] == 't' || val[0] == '1'));

  db_result_free(r);
  return(result);
}

bool
namespace_user_set_autoidentify(const namespace_t *ns, const char *username,
    bool value)
{
  char *esc_user;
  char sql[256];
  db_result_t *r;
  bool updated;

  if(!namespace_ready || ns == NULL || username == NULL)
    return(FAIL);

  esc_user = db_escape(username);
  if(esc_user == NULL)
    return(FAIL);

  snprintf(sql, sizeof(sql),
      "UPDATE namespace_user SET autoidentify = %s "
      "WHERE ns_id = %u AND username = '%s'",
      value ? "TRUE" : "FALSE", ns->id, esc_user);

  mem_free(esc_user);

  r = db_result_alloc();
  if(db_query(sql, r) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace", "cannot set autoidentify for '%s': %s",
        username, r->error);
    db_result_free(r);
    return(FAIL);
  }

  updated = (r->rows_affected > 0);
  db_result_free(r);
  return(updated ? SUCCESS : FAIL);
}

// Per-user /namespace cd override

bool
namespace_user_get_cd(const namespace_t *ns, const char *username,
    char *out, size_t out_sz)
{
  char *esc_user;
  char sql[256];
  db_result_t *r;
  const char *val;

  if(out == NULL || out_sz == 0)
    return(FAIL);

  out[0] = '\0';

  if(!namespace_ready || ns == NULL || username == NULL)
    return(FAIL);

  esc_user = db_escape(username);
  if(esc_user == NULL)
    return(FAIL);

  snprintf(sql, sizeof(sql),
      "SELECT namespace_cd FROM namespace_user "
      "WHERE ns_id = %u AND username = '%s'",
      ns->id, esc_user);

  mem_free(esc_user);

  r = db_result_alloc();

  if(db_query(sql, r) != SUCCESS || r->rows == 0)
  {
    db_result_free(r);
    return(FAIL);
  }

  val = db_result_get(r, 0, 0);

  if(val != NULL)
    snprintf(out, out_sz, "%s", val);

  db_result_free(r);
  return(SUCCESS);
}

bool
namespace_user_set_cd(const namespace_t *ns, const char *username,
    const char *cd_name)
{
  char *esc_user;
  char *esc_cd;
  char sql[384];
  db_result_t *r;
  bool updated;

  if(!namespace_ready || ns == NULL || username == NULL)
    return(FAIL);

  esc_user = db_escape(username);
  if(esc_user == NULL)
    return(FAIL);

  esc_cd = db_escape(cd_name != NULL ? cd_name : "");

  if(esc_cd == NULL)
  {
    mem_free(esc_user);
    return(FAIL);
  }

  snprintf(sql, sizeof(sql),
      "UPDATE namespace_user SET namespace_cd = '%s' "
      "WHERE ns_id = %u AND username = '%s'",
      esc_cd, ns->id, esc_user);

  mem_free(esc_user);
  mem_free(esc_cd);

  r = db_result_alloc();

  if(db_query(sql, r) != SUCCESS)
  {
    clam(CLAM_WARN, "namespace", "cannot set cd for '%s': %s",
        username, r->error);
    db_result_free(r);
    return(FAIL);
  }

  updated = (r->rows_affected > 0);
  db_result_free(r);
  return(updated ? SUCCESS : FAIL);
}

// Owner identity

// The callback is handed a name and nothing else, so a snapshot taken
// under the lock is the whole of what it needs — and the lock can then
// be released for the length of the fan-out, which it must be: a
// callback may reply, and cmd_reply reaches clam() and the identity
// surface, both of which come back through this lock.
//
// Walking the list across that release — the shape this replaced —
// re-read `ns->next` out of a node a concurrent namespace_delete() had
// freed in the gap, and followed it. Copying first is what makes the
// walk itself unable to leave the list.
void
namespace_iterate(namespace_iter_cb_t cb, void *data)
{
  char    (*names)[NAMESPACE_NAME_SZ] = NULL;
  uint32_t  count = 0;
  uint32_t  n     = 0;

  if(cb == NULL)
    return;

  pthread_mutex_lock(&namespace_mutex);

  for(const namespace_t *ns = namespace_list; ns != NULL; ns = ns->next)
    count++;

  if(count > 0)
  {
    names = mem_alloc("namespace", "iter_snap", count * sizeof(*names));

    for(const namespace_t *ns = namespace_list; ns != NULL && n < count;
        ns = ns->next)
      strlcpy(names[n++], ns->name, NAMESPACE_NAME_SZ);
  }

  pthread_mutex_unlock(&namespace_mutex);

  for(uint32_t i = 0; i < n; i++)
    cb(names[i], data);

  if(names != NULL)
    mem_free(names);
}

bool
namespace_is_owner(const char *username)
{
  if(username == NULL)
    return(false);

  return(strcmp(username, NAMESPACE_OWNER_USER) == 0);
}
