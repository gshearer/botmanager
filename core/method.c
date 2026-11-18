// botmanager — MIT
// Method-plugin registry and subscriber chain into bot drivers.
#define METHOD_INTERNAL
#include "method.h"

// Method type registry — maps driver names to bitmasks and descriptions.

typedef struct
{
  const char   *name;
  method_type_t bit;
  const char   *desc;
} method_type_entry_t;

static const method_type_entry_t method_type_table[] = {
  { "botmanctl", METHOD_T_BOTMANCTL, "Unix socket interface for scripted control" },
  { "irc",       METHOD_T_IRC,       "Internet Relay Chat protocol" },
  { "reachy",    METHOD_T_REACHY,    "Reachy Mini robot voice" },
};

#define METHOD_TYPE_COUNT \
    (sizeof(method_type_table) / sizeof(method_type_table[0]))

// Subscriber freelist management.

static method_sub_t *
sub_get(void)
{
  method_sub_t *s;

  if(method_sub_freelist != NULL)
  {
    s = method_sub_freelist;
    method_sub_freelist = s->next;
    method_sub_free_count--;
    memset(s, 0, sizeof(*s));
    return(s);
  }

  s = mem_alloc("method", "subscriber", sizeof(*s));
  memset(s, 0, sizeof(*s));
  return(s);
}

static void
sub_put(method_sub_t *s)
{
  s->next = method_sub_freelist;
  method_sub_freelist = s;
  method_sub_free_count++;
}

// Instance lifetime
//
// See `include/method.h` for the contract: every handout is a reference
// and the last one out frees. Nothing here ever waits for a holder —
// method_unregister() runs from bot_stop() and the delivery it would be
// waiting for takes method_mutex on its way through.

static void
inst_free(method_inst_t *inst)
{
  clam(CLAM_DEBUG, "method_release", "'%s': instance freed", inst->name);
  mem_free(inst);
}

void
method_hold(method_inst_t *inst)
{
  if(inst == NULL)
    return;

  pthread_mutex_lock(&method_mutex);
  inst->refs++;
  pthread_mutex_unlock(&method_mutex);
}

void
method_release(method_inst_t *inst)
{
  bool last;

  if(inst == NULL)
    return;

  pthread_mutex_lock(&method_mutex);
  last = (--inst->refs == 0);
  pthread_mutex_unlock(&method_mutex);

  if(last)
    inst_free(inst);
}

// Instance management

// Register a new method instance.
// drv: driver interface (must not be NULL)
// Returns a new reference — see method_release().
method_inst_t *
method_register(const method_driver_t *drv, const char *name)
{
  method_inst_t *inst;

  if(drv == NULL || name == NULL || name[0] == '\0')
  {
    clam(CLAM_WARN, "method_register", "invalid arguments");
    return(NULL);
  }

  // create() is required because a NULL handle has exactly one meaning:
  // method_unregister() has retired the instance, and every driver call
  // refuses it (method_get_handle).
  if(drv->create == NULL)
  {
    clam(CLAM_WARN, "method_register",
        "driver '%s' has no create() for '%s'", drv->name, name);
    return(NULL);
  }

  pthread_mutex_lock(&method_mutex);

  // Check for duplicate name.
  for(method_inst_t *m = method_list; m != NULL; m = m->next)
  {
    if(strncasecmp(m->name, name, METHOD_NAME_SZ) == 0)
    {
      pthread_mutex_unlock(&method_mutex);
      clam(CLAM_WARN, "method_register",
          "duplicate instance name: '%s'", name);
      return(NULL);
    }
  }

  inst = mem_alloc("method", "instance", sizeof(*inst));
  memset(inst, 0, sizeof(*inst));
  strlcpy(inst->name, name, METHOD_NAME_SZ);
  inst->driver = drv;
  inst->state = METHOD_ENABLED;

  // One reference for the registry, one for the caller. The failure
  // path below frees directly: nothing has seen the instance yet.
  inst->refs = 2;

  inst->handle = drv->create(name);

  if(inst->handle == NULL)
  {
    pthread_mutex_unlock(&method_mutex);
    clam(CLAM_WARN, "method_register",
        "driver create() failed for '%s'", name);
    mem_free(inst);
    return(NULL);
  }

  // Prepend to list.
  inst->next = method_list;
  method_list = inst;
  method_count++;

  pthread_mutex_unlock(&method_mutex);

  clam(CLAM_INFO, "method_register",
      "registered '%s' (driver: %s)", name, drv->name);
  return(inst);
}

bool
method_unregister(const char *name)
{
  method_inst_t *inst = NULL;
  method_inst_t *prev = NULL;
  method_sub_t  *s;
  void          *handle;
  bool           was_up;

  if(name == NULL || name[0] == '\0')
    return(FAIL);

  pthread_mutex_lock(&method_mutex);

  for(inst = method_list; inst != NULL; prev = inst, inst = inst->next)
    if(strncasecmp(inst->name, name, METHOD_NAME_SZ) == 0)
      break;

  if(inst == NULL)
  {
    pthread_mutex_unlock(&method_mutex);
    clam(CLAM_WARN, "method_unregister", "not found: '%s'", name);
    return(FAIL);
  }

  // Remove all subscribers.
  s = inst->subs;

  while(s != NULL)
  {
    method_sub_t *next = s->next;
    sub_put(s);
    s = next;
  }

  inst->subs = NULL;
  inst->sub_count = 0;

  // Retire the instance *before* the driver state it points at, because
  // something will still try to send through it while destroy() runs:
  // a driver logs on its way down, and a clam destination routed to a
  // bot resolves through bot_resolve_method() — which still hands back
  // this instance, since the binding is only cleared once we return.
  // Not AVAILABLE and holding no handle is what turns that delivery
  // into a refusal instead of a read of freed memory.
  was_up       = (inst->state == METHOD_RUNNING
      || inst->state == METHOD_AVAILABLE);
  handle       = inst->handle;
  inst->handle = NULL;
  inst->state  = METHOD_ENABLED;

  // Unlink before the driver teardown, so a lookup racing it answers
  // "gone" rather than handing out an instance whose driver state is
  // being freed. We still hold the registry's reference, so `inst`
  // itself stays put until the release at the bottom.
  if(prev != NULL)
    prev->next = inst->next;
  else
    method_list = inst->next;

  method_count--;

  pthread_mutex_unlock(&method_mutex);

  // Both driver calls run with method_mutex RELEASED. They are foreign
  // calls: they log, they take their own locks, and a driver that kept
  // the pointer it was registered with gives that reference back here —
  // method_release() takes method_mutex, so under the lock this is a
  // self-deadlock rather than a teardown.
  if(was_up && inst->driver->disconnect != NULL)
  {
    char reason[SIG_REASON_SZ];

    // The registry is where the operator's words meet the drivers: a
    // /quit reason reaches every instance this teardown walks, and a
    // stop outside a shutdown finds this empty and says nothing.
    sig_shutdown_reason(reason, sizeof(reason));
    inst->driver->disconnect(handle, reason);
  }

  if(inst->driver->destroy != NULL && handle != NULL)
    inst->driver->destroy(handle);

  clam(CLAM_INFO, "method_unregister", "unregistered '%s'", name);

  // The registry's own reference, given back. A delivery that resolved
  // this instance a moment ago is still reading it on another thread;
  // it holds too, and whichever of us leaves last does the freeing.
  method_release(inst);
  return(SUCCESS);
}

method_inst_t *
method_find(const char *name)
{
  if(name == NULL || name[0] == '\0')
    return(NULL);

  pthread_mutex_lock(&method_mutex);

  for(method_inst_t *m = method_list; m != NULL; m = m->next)
  {
    if(strncasecmp(m->name, name, METHOD_NAME_SZ) == 0)
    {
      // Taken under the lock that publishes the list, which is what
      // makes it a reference and not a guess: an instance still linked
      // here has not yet reached method_unregister's release.
      m->refs++;
      pthread_mutex_unlock(&method_mutex);
      return(m);
    }
  }

  pthread_mutex_unlock(&method_mutex);
  return(NULL);
}

const char *
method_inst_name(const method_inst_t *inst)
{
  if(inst == NULL)
    return("(null)");

  return(inst->name);
}

const char *
method_inst_kind(const method_inst_t *inst)
{
  if(inst == NULL || inst->driver == NULL)
    return("(null)");

  return(inst->driver->name);
}

method_type_t
method_type_bit(const char *name)
{
  if(name == NULL)
    return(0);

  for(size_t i = 0; i < METHOD_TYPE_COUNT; i++)
    if(strcmp(name, method_type_table[i].name) == 0)
      return(method_type_table[i].bit);

  return(0);
}

const char *
method_type_desc(const char *name)
{
  if(name == NULL)
    return(NULL);

  for(size_t i = 0; i < METHOD_TYPE_COUNT; i++)
    if(strcmp(name, method_type_table[i].name) == 0)
      return(method_type_table[i].desc);

  return(NULL);
}

method_type_t
method_inst_type(const method_inst_t *inst)
{
  if(inst == NULL || inst->driver == NULL)
    return(0);

  return(method_type_bit(inst->driver->name));
}

// NULL once method_unregister() has retired the instance. Every driver
// call in this file reads the handle here exactly once, refuses NULL, and
// hands that copy on: a caller still holding a reference (a delivery
// mid-fan-out, a bot turn) can outlive the retirement, and a second read
// is the one that sees it.
void *
method_get_handle(const method_inst_t *inst)
{
  if(inst == NULL)
    return(NULL);

  return(inst->handle);
}

// Channel member listing

void
method_list_channel(method_inst_t *inst, const char *channel,
    method_chan_member_cb_t cb, void *data)
{
  void *handle;

  if(inst == NULL || channel == NULL || cb == NULL)
    return;

  if(inst->driver->list_channel == NULL)
    return;

  handle = method_get_handle(inst);

  if(handle == NULL)
    return;

  inst->driver->list_channel(handle, channel, cb, data);
}

void
method_list_joined_channels(method_inst_t *inst,
    method_joined_channel_cb_t cb, void *data)
{
  void *handle;

  if(inst == NULL || cb == NULL)
    return;

  if(inst->driver->list_joined_channels == NULL)
    return;

  handle = method_get_handle(inst);

  if(handle == NULL)
    return;

  inst->driver->list_joined_channels(handle, cb, data);
}

// Get the bot's own identity on a method instance.
bool
method_get_self(method_inst_t *inst, char *buf, size_t buf_sz)
{
  void *handle;

  if(inst == NULL || buf == NULL || buf_sz == 0)
    return(FAIL);

  if(inst->driver->get_self == NULL)
    return(FAIL);

  handle = method_get_handle(inst);

  if(handle == NULL)
    return(FAIL);

  return(inst->driver->get_self(handle, buf, buf_sz));
}

// Participant removal

// Read-only probe: what the driver could do to `target` right now. No
// wire traffic, no state change.
method_eject_t
method_eject_probe(method_inst_t *inst, const char *channel,
    const char *target)
{
  void *handle;

  if(inst == NULL || inst->driver == NULL || channel == NULL ||
      target == NULL)
    return(METHOD_EJECT_NONE);

  if(inst->driver->eject_probe == NULL)
    return(METHOD_EJECT_NONE);

  handle = method_get_handle(inst);

  if(handle == NULL)
    return(METHOD_EJECT_NONE);

  return(inst->driver->eject_probe(handle, channel, target));
}

// Issue the removal. Success means the request reached the platform, not
// that the participant is gone — drivers do not wait for confirmation.
bool
method_eject(method_inst_t *inst, const char *channel, const char *target,
    method_eject_t force, const char *reason)
{
  void *handle;
  bool  rc;

  if(inst == NULL || inst->driver == NULL || channel == NULL ||
      target == NULL)
    return(FAIL);

  if(inst->driver->eject == NULL)
    return(FAIL);

  handle = method_get_handle(inst);

  if(handle == NULL)
    return(FAIL);

  rc = inst->driver->eject(handle, channel, target, force,
      reason != NULL ? reason : "");

  // The driver may clamp `force` down to what it can actually do, and it
  // does not report back which rung it used — so log the request, not an
  // outcome core cannot observe.
  if(rc == SUCCESS)
    clam(CLAM_INFO, "method_eject", "'%s': ejected %s from %s (force %d requested)",
        inst->name, target, channel, (int)force);

  return(rc);
}

// Capture — the one optional driver call whose callback belongs to another
// plugin. A consumer's `cb` rides the capture from here until the driver
// finishes it, which can be seconds and can cross that consumer's unload,
// so core files every airborne capture and keeps the pointer safe for all
// of them rather than asking each driver to.

async_rc_t
method_capture_async(method_inst_t *inst, method_image_cb_t cb, void *data)
{
  method_capture_t *cap;
  void             *handle;

  if(inst == NULL || cb == NULL || inst->driver == NULL
      || inst->driver->capture == NULL)
    return(ASYNC_FAILED_UNDELIVERED);

  handle = method_get_handle(inst);

  if(handle == NULL)
    return(ASYNC_FAILED_UNDELIVERED);

  cap = mem_alloc("method", "capture", sizeof(*cap));
  cap->inst = inst;
  cap->cb   = cb;
  cap->data = data;
  method_hold(inst);

  pthread_mutex_lock(&method_capture_mutex);
  cap->next           = method_capture_head;
  method_capture_head = cap;
  pthread_mutex_unlock(&method_capture_mutex);

  if(inst->driver->capture(handle, cap))
    return(ASYNC_AIRBORNE);

  // Refused, so by contract the driver never touched `cap` and it is
  // still on the list exactly as filed.
  pthread_mutex_lock(&method_capture_mutex);

  for(method_capture_t **pp = &method_capture_head; *pp != NULL;
      pp = &(*pp)->next)
  {
    if(*pp != cap)
      continue;

    *pp = cap->next;
    break;
  }

  pthread_mutex_unlock(&method_capture_mutex);

  method_release(inst);
  mem_free(cap);
  return(ASYNC_FAILED_UNDELIVERED);
}

void
method_capture_done(method_capture_t *cap, const void *image,
    size_t image_len, const char *mime)
{
  method_inst_t     *inst = cap->inst;
  method_image_cb_t  cb;
  void              *data;

  // The callback is read in the same critical section the unmap sweep
  // would null it in — read it afterwards and the two interleave.
  pthread_mutex_lock(&method_capture_mutex);

  for(method_capture_t **pp = &method_capture_head; *pp != NULL;
      pp = &(*pp)->next)
  {
    if(*pp != cap)
      continue;

    *pp = cap->next;
    break;
  }

  cb   = cap->cb;
  data = cap->data;

  pthread_mutex_unlock(&method_capture_mutex);

  mem_free(cap);

  if(image == NULL || image_len == 0 || mime == NULL)
  {
    image     = NULL;
    image_len = 0;
    mime      = NULL;
  }

  if(cb != NULL)
    cb(data, image, image_len, mime);

  method_release(inst);
}

// A mapping is about to be unloaded. Any capture whose consumer lives in
// it completes and delivers to nobody; its `data` is leaked, since only
// the consumer knew how to free it and the consumer is what is leaving.
// The residual window is reachyapi_unmap_cb's: a completion that already
// read `cb` is a few instructions from calling it.
static void
method_capture_unmap_cb(uintptr_t lo, uintptr_t hi, void *data)
{
  uint32_t orphaned = 0;

  (void)data;

  pthread_mutex_lock(&method_capture_mutex);

  for(method_capture_t *c = method_capture_head; c != NULL; c = c->next)
  {
    const uintptr_t cb = (uintptr_t)fn_addr(&c->cb);

    if(cb == 0 || cb < lo || cb >= hi)
      continue;

    c->cb   = NULL;
    c->data = NULL;
    orphaned++;
  }

  pthread_mutex_unlock(&method_capture_mutex);

  if(orphaned > 0)
    clam(CLAM_WARN, "method_capture", "%u capture(s) lost their consumer to an "
        "unload; they will complete and deliver nothing", orphaned);
}

// State management

method_state_t
method_get_state(const method_inst_t *inst)
{
  if(inst == NULL)
    return(METHOD_ENABLED);

  return(inst->state);
}

void
method_set_state(method_inst_t *inst, method_state_t state)
{
  method_state_t old;

  if(inst == NULL)
    return;

  old = inst->state;
  inst->state = state;

  // Track connection timestamp for uptime reporting.
  if(state == METHOD_AVAILABLE && old != METHOD_AVAILABLE)
    inst->connected_at = time(NULL);

  else if(state != METHOD_AVAILABLE)
    inst->connected_at = 0;

  clam(CLAM_DEBUG, "method_set_state", "'%s': %s -> %s",
      inst->name, method_state_name(old), method_state_name(state));
}

const char *
method_state_name(method_state_t s)
{
  switch(s)
  {
    case METHOD_ENABLED:   return("ENABLED");
    case METHOD_RUNNING:   return("RUNNING");
    case METHOD_AVAILABLE: return("AVAILABLE");
    default:               return("UNKNOWN");
  }
}

// Message delivery

bool
method_subscribe(method_inst_t *inst, const char *name,
    method_msg_cb_t cb, void *data)
{
  method_sub_t *s;

  if(inst == NULL || name == NULL || name[0] == '\0' || cb == NULL)
  {
    clam(CLAM_WARN, "method_subscribe", "invalid arguments");
    return(FAIL);
  }

  pthread_mutex_lock(&method_mutex);

  // Check for duplicate subscriber name on this instance.
  for(method_sub_t *it = inst->subs; it != NULL; it = it->next)
  {
    if(strncasecmp(it->name, name, METHOD_SUB_NAME_SZ) == 0)
    {
      pthread_mutex_unlock(&method_mutex);
      clam(CLAM_WARN, "method_subscribe",
          "duplicate subscriber '%s' on '%s'", name, inst->name);
      return(FAIL);
    }
  }

  // Cap the subscriber count so method_deliver's fixed-size snapshot
  // array can hold the whole list (no silent truncation on dispatch).
  if(inst->sub_count >= METHOD_MAX_SUBS)
  {
    pthread_mutex_unlock(&method_mutex);
    clam(CLAM_WARN, "method_subscribe",
        "'%s' subscriber cap (%d) reached on '%s'",
        name, METHOD_MAX_SUBS, inst->name);
    return(FAIL);
  }

  s = sub_get();
  strlcpy(s->name, name, METHOD_SUB_NAME_SZ);
  s->cb = cb;
  s->data = data;

  // Prepend to subscriber list.
  s->next = inst->subs;
  inst->subs = s;
  inst->sub_count++;

  pthread_mutex_unlock(&method_mutex);

  clam(CLAM_DEBUG, "method_subscribe",
      "'%s' subscribed to '%s'", name, inst->name);
  return(SUCCESS);
}

bool
method_unsubscribe(method_inst_t *inst, const char *name)
{
  method_sub_t *s, *prev = NULL;

  if(inst == NULL || name == NULL || name[0] == '\0')
    return(FAIL);

  pthread_mutex_lock(&method_mutex);

  for(s = inst->subs; s != NULL; prev = s, s = s->next)
  {
    if(strncasecmp(s->name, name, METHOD_SUB_NAME_SZ) == 0)
    {
      if(prev != NULL)
        prev->next = s->next;
      else
        inst->subs = s->next;

      inst->sub_count--;
      sub_put(s);
      pthread_mutex_unlock(&method_mutex);

      clam(CLAM_DEBUG, "method_unsubscribe",
          "'%s' unsubscribed from '%s'", name, inst->name);
      return(SUCCESS);
    }
  }

  pthread_mutex_unlock(&method_mutex);
  clam(CLAM_DEBUG, "method_unsubscribe",
      "not found: '%s' on '%s'", name, inst->name);
  return(FAIL);
}

void
method_msg_bind(method_msg_t *msg, method_inst_t *inst)
{
  if(msg == NULL)
    return;

  msg->inst = inst;

  // The name is immutable from registration, so it needs no lock — and
  // it is what every copy of this message replies through once the
  // pointer has expired.
  if(inst != NULL)
    strlcpy(msg->inst_name, inst->name, sizeof msg->inst_name);

  else
    msg->inst_name[0] = '\0';
}

void
method_deliver(method_inst_t *inst, method_msg_t *msg)
{
  method_msg_cb_t  cbs[METHOD_MAX_SUBS];
  void            *datas[METHOD_MAX_SUBS];
  size_t           n = 0;
  size_t           i;

  if(inst == NULL || msg == NULL)
    return;

  // Stamp the originating instance.
  method_msg_bind(msg, inst);

  if(msg->timestamp == 0)
    msg->timestamp = time(NULL);

  // Snapshot the subscriber callbacks under the lock, then release it
  // before invoking them. A callback may re-enter the method subsystem
  // on the same thread: a delivery handler can emit a clam() event that
  // a command-bot clam subscriber routes back out via method_find /
  // method_send. method_mutex is non-recursive, so holding it across
  // s->cb() self-deadlocks that thread (and, because clam() holds
  // clam_mutex across its own dispatch loop, wedges every other thread
  // that logs). The cap is enforced in method_subscribe, so the list
  // never outruns the snapshot array.
  //
  // The same lock buys the instance's lifetime for the fan-out. A
  // subscriber reads msg->inst for the length of a whole bot turn, and
  // a reload can unregister underneath it: bot_suspend_method ->
  // bot_stop -> method_unregister used to free the instance while
  // chatbot_log_line was still reading its kind.
  pthread_mutex_lock(&method_mutex);

  for(method_sub_t *s = inst->subs; s != NULL && n < METHOD_MAX_SUBS;
      s = s->next)
  {
    s->count++;
    cbs[n]   = s->cb;
    datas[n] = s->data;
    n++;
  }

  inst->msg_in++;
  inst->refs++;

  pthread_mutex_unlock(&method_mutex);

  for(i = 0; i < n; i++)
    cbs[i](msg, datas[i]);

  method_release(inst);
}

// Connection management

bool
method_connect(method_inst_t *inst)
{
  void *handle;

  if(inst == NULL)
    return(FAIL);

  if(inst->driver->connect == NULL)
    return(SUCCESS);

  handle = method_get_handle(inst);

  if(handle == NULL)
    return(FAIL);

  return(inst->driver->connect(handle));
}

// Outbound messaging

bool
method_send(method_inst_t *inst, const char *target, const char *text)
{
  char           buf[METHOD_TEXT_SZ];
  method_state_t state;
  void          *handle;
  bool           rc;

  if(inst == NULL || target == NULL || text == NULL)
    return(FAIL);

  if(inst->driver->send == NULL)
  {
    clam(CLAM_WARN, "method_send",
        "'%s': driver does not implement send()", inst->name);
    return(FAIL);
  }

  // Advisory, and deliberately so: nothing holds a lock across the
  // check and the send, so the driver may retire one instruction later
  // and the send is refused downstream instead. One load, so the
  // refusal names the state it actually tested.
  state = inst->state;

  if(state != METHOD_AVAILABLE)
  {
    clam(CLAM_WARN, "method_send",
        "'%s': not available (state: %s)",
        inst->name, method_state_name(state));
    return(FAIL);
  }

  handle = method_get_handle(inst);

  if(handle == NULL)
    return(FAIL);

  color_translate(buf, sizeof(buf), text, inst->driver->colors);

  rc = inst->driver->send(handle, target, buf);

  if(rc == SUCCESS)
    __atomic_add_fetch(&inst->msg_out, 1, __ATOMIC_RELAXED);

  return(rc);
}

// Send an action/emote via a method instance. Drivers with native support
// (e.g., IRC CTCP ACTION) implement send_emote in their vtable. When a
// driver does not provide it, fall back to a plain send() with the text
// wrapped in asterisks so it still reads as an action.
bool
method_send_emote(method_inst_t *inst, const char *target, const char *text)
{
  char           buf[METHOD_TEXT_SZ];
  method_state_t state;
  void          *handle;
  bool           rc;

  if(inst == NULL || target == NULL || text == NULL)
    return(FAIL);

  // Advisory for the same reason as method_send's check above.
  state = inst->state;

  if(state != METHOD_AVAILABLE)
  {
    clam(CLAM_WARN, "method_send_emote",
        "'%s': not available (state: %s)",
        inst->name, method_state_name(state));
    return(FAIL);
  }

  handle = method_get_handle(inst);

  if(handle == NULL)
    return(FAIL);

  color_translate(buf, sizeof(buf), text, inst->driver->colors);

  if(inst->driver->send_emote != NULL)
    rc = inst->driver->send_emote(handle, target, buf);

  else if(inst->driver->send != NULL)
  {
    // Fallback: "*text*" via plain send. The precision reserves room for
    // both asterisks and the terminator, so a full-length emote loses its
    // tail rather than its closing marker.
    char wrapped[METHOD_TEXT_SZ];

    snprintf(wrapped, sizeof(wrapped), "*%.*s*",
        (int)(sizeof(wrapped) - 3), buf);
    rc = inst->driver->send(handle, target, wrapped);
  }

  else
  {
    clam(CLAM_WARN, "method_send_emote",
        "'%s': driver has neither send_emote() nor send()", inst->name);
    return(FAIL);
  }

  if(rc == SUCCESS)
    __atomic_add_fetch(&inst->msg_out, 1, __ATOMIC_RELAXED);

  return(rc);
}

// Get capability bitmask for an instance's driver.
method_cap_t
method_inst_caps(const method_inst_t *inst)
{
  if(inst == NULL || inst->driver == NULL)
    return(0);
  return(inst->driver->caps);
}

// Authentication context

bool
method_get_context(method_inst_t *inst, const char *sender,
    char *ctx, size_t ctx_sz)
{
  void *handle;

  if(inst == NULL || sender == NULL || ctx == NULL || ctx_sz == 0)
    return(FAIL);

  if(inst->driver->get_context == NULL)
    return(FAIL);

  handle = method_get_handle(inst);

  if(handle == NULL)
    return(FAIL);

  return(inst->driver->get_context(handle, sender, ctx, ctx_sz));
}

bool
method_identity_key(const method_inst_t *inst, const char *metadata,
    char *key, size_t key_sz)
{
  if(inst == NULL || metadata == NULL || metadata[0] == '\0' ||
     key == NULL || key_sz == 0)
    return(FAIL);

  if(inst->driver->identity_key != NULL)
    return(inst->driver->identity_key(metadata, key, key_sz));

  return(strlcpy(key, metadata, key_sz) < key_sz ? SUCCESS : FAIL);
}

bool
method_identity_present(method_inst_t *inst, const char *key)
{
  void *handle;

  if(inst == NULL || key == NULL || key[0] == '\0' ||
     inst->driver->identity_present == NULL)
    return(false);

  // A retired instance holds no handle (method_unregister); that is a
  // roster nobody can vouch for, so it answers absent.
  handle = method_get_handle(inst);

  if(handle == NULL)
    return(false);

  return(inst->driver->identity_present(handle, key));
}

// Type registry iteration

void
method_iterate_types(method_type_iter_cb_t cb, void *data)
{
  if(cb == NULL)
    return;

  for(size_t i = 0; i < METHOD_TYPE_COUNT; i++)
    cb(method_type_table[i].name, method_type_table[i].bit,
        method_type_table[i].desc, data);
}

// Instance iteration

// Per-instance snapshot row for iterate_instances. Lets the iteration
// invoke callbacks with method_mutex released — a callback may emit
// (cmd_reply -> method_send -> clam() -> clam_cmd_shared_cb ->
// method_find), which re-locks method_mutex on the same thread; calling
// the callback under the lock self-deadlocks. Mirrors the snapshot
// pattern already used by method_iterate_drivers.
typedef struct
{
  char           name[METHOD_NAME_SZ];
  char           kind[METHOD_NAME_SZ];
  method_state_t state;
  uint64_t       msg_in;
  uint64_t       msg_out;
  uint32_t       sub_count;
  time_t         connected_at;
} method_inst_snap_t;

void
method_iterate_instances(method_inst_iter_cb_t cb, void *data)
{
  // Cap is generous — method instances are inherently few (one per
  // method driver). Excess is dropped silently, matching
  // method_iterate_drivers' MAX_DRIVER_KINDS behaviour.
  #define MAX_ITER_INSTANCES 64

  method_inst_snap_t snap[MAX_ITER_INSTANCES];
  uint32_t           count = 0;
  uint32_t           i;

  if(cb == NULL)
    return;

  pthread_mutex_lock(&method_mutex);

  for(method_inst_t *m = method_list;
      m != NULL && count < MAX_ITER_INSTANCES; m = m->next)
  {
    method_inst_snap_t *s = &snap[count];
    const char         *kind = (m->driver != NULL && m->driver->name != NULL)
        ? m->driver->name : "(unknown)";

    snprintf(s->name, sizeof(s->name), "%s", m->name);
    snprintf(s->kind, sizeof(s->kind), "%s", kind);
    s->state        = m->state;
    s->msg_in       = m->msg_in;
    s->msg_out      = __atomic_load_n(&m->msg_out, __ATOMIC_RELAXED);
    s->sub_count    = m->sub_count;
    s->connected_at = m->connected_at;
    count++;
  }

  pthread_mutex_unlock(&method_mutex);

  for(i = 0; i < count; i++)
    cb(snap[i].name, snap[i].kind, snap[i].state, snap[i].msg_in,
        snap[i].msg_out, snap[i].sub_count, snap[i].connected_at, data);

  #undef MAX_ITER_INSTANCES
}

// Statistics

void
method_iterate_drivers(method_driver_iter_cb_t cb, void *data)
{
  #define MAX_DRIVER_KINDS 16
  char     kinds[MAX_DRIVER_KINDS][METHOD_NAME_SZ];
  uint32_t count = 0;

  if(cb == NULL)
    return;

  // Collect unique driver names under the lock.
  pthread_mutex_lock(&method_mutex);

  for(method_inst_t *m = method_list; m != NULL; m = m->next)
  {
    bool dup = false;

    if(m->driver == NULL || m->driver->name == NULL)
      continue;

    // Check for duplicate.
    for(uint32_t i = 0; i < count; i++)
    {
      if(strcmp(kinds[i], m->driver->name) == 0)
      {
        dup = true;
        break;
      }
    }

    if(!dup && count < MAX_DRIVER_KINDS)
    {
      strlcpy(kinds[count], m->driver->name, METHOD_NAME_SZ);
      count++;
    }
  }

  pthread_mutex_unlock(&method_mutex);

  // Invoke callbacks outside the lock.
  for(uint32_t i = 0; i < count; i++)
    cb(kinds[i], data);

  #undef MAX_DRIVER_KINDS
}

void
method_audit_iterate(method_audit_cb_t cb, void *data)
{
  if(cb == NULL)
    return;

  pthread_mutex_lock(&method_mutex);

  for(method_inst_t *m = method_list; m != NULL; m = m->next)
    cb(m->name, "driver", m->driver, data);

  pthread_mutex_unlock(&method_mutex);
}

void
method_get_stats(method_stats_t *out)
{
  if(out == NULL)
    return;

  pthread_mutex_lock(&method_mutex);

  out->instances     = method_count;
  out->subscribers   = 0;
  out->total_msg_in  = 0;
  out->total_msg_out = 0;

  for(method_inst_t *m = method_list; m != NULL; m = m->next)
  {
    out->subscribers   += m->sub_count;
    out->total_msg_in  += m->msg_in;
    out->total_msg_out += __atomic_load_n(&m->msg_out, __ATOMIC_RELAXED);
  }

  pthread_mutex_unlock(&method_mutex);
}

// Lifecycle

// Initialize the method subsystem.
// Sets up the mutex and marks the subsystem ready.
void
method_init(void)
{
  pthread_mutex_init(&method_mutex, NULL);
  plugin_unmap_notify_register(method_capture_unmap_cb, NULL);
  method_ready = true;

  clam(CLAM_INFO, "method_init", "method subsystem initialized");
}

// Shut down the method subsystem.
// Unregisters all instances, frees the subscriber freelist,
// and destroys the mutex.
void
method_exit(void)
{
  if(!method_ready)
    return;

  clam(CLAM_INFO, "method_exit",
      "shutting down (%u instances, %u freelisted subs)",
      method_count, method_sub_free_count);

  method_ready = false;
  plugin_unmap_notify_unregister(method_capture_unmap_cb);

  // Unregister all instances. Walk the list carefully since
  // method_unregister modifies it, so we always remove the head.
  while(method_list != NULL)
  {
    char name[METHOD_NAME_SZ];

    strlcpy(name, method_list->name, METHOD_NAME_SZ);
    method_unregister(name);
  }

  // Free the subscriber freelist.
  {
    method_sub_t *s = method_sub_freelist;

    while(s != NULL)
    {
      method_sub_t *next = s->next;
      mem_free(s);
      s = next;
    }
  }

  method_sub_freelist = NULL;
  method_sub_free_count = 0;

  pthread_mutex_destroy(&method_mutex);
}
