// botmanager — MIT
// IRC method plugin: socket lifecycle, protocol dispatch, per-channel state.
#define IRC_INTERNAL
#define IRC_DRIVER_INTERNAL
#include "irc.h"

static void irc_reconnect_task(task_t *t);
static void irc_sock_cb(const sock_event_t *event, void *user_data);

// Driver state lifetime
//
// Three holders can outlive irc_destroy(): the socket session (a
// callback may be running on the epoll worker right now), an armed
// reconnect task, and the method instance itself. irc_destroy() is
// called from a teardown the callback it would wait for can be blocked
// behind — so it hands back its own reference and leaves. Whoever is
// last out does the freeing.
//
// `st->inst` is the same bargain seen from the other side: core's
// method instance is reference counted too, and the reference taken in
// irc_connect() is what keeps it readable for a callback still running
// here after core has unregistered it.

static void
irc_state_hold(irc_state_t *st)
{
  __atomic_add_fetch(&st->refs, 1, __ATOMIC_RELAXED);
}

static void
irc_state_release(irc_state_t *st)
{
  if(__atomic_sub_fetch(&st->refs, 1, __ATOMIC_ACQ_REL) != 0)
    return;

  // Say so before the teardown, not after. clam() fans out to its
  // destinations on this thread, and one of them can be a bot bound to
  // this very driver — a delivery that reaches irc_session_ref() and
  // takes a mutex the two lines below have already destroyed.
  clam(CLAM_DEBUG, "irc", "[%s] state released", st->inst_name);

  // The method instance reference irc_connect() took. Held for as long
  // as st->inst is readable — an epoll worker still inside this driver
  // is exactly who core's unregister cannot wait for.
  method_release(st->inst);
  st->inst = NULL;

  irc_chan_clear_all(st);
  pthread_mutex_destroy(&st->chan_mutex);
  pthread_mutex_destroy(&st->sess_lock);
  mem_free(st);
}

// The socket service calls this once, after the last reference to the
// session has gone — i.e. once no sock callback can reach us again.
static void
irc_sock_done(void *user_data)
{
  irc_state_release(user_data);
}

sock_session_t *
irc_session_ref(irc_state_t *st)
{
  sock_session_t *s;

  pthread_mutex_lock(&st->sess_lock);
  s = st->session;

  if(s != NULL)
    sock_hold(s);

  pthread_mutex_unlock(&st->sess_lock);

  return(s);
}

// Detach the session and hand the owner's reference to the caller, who
// owes it a sock_destroy().
static sock_session_t *
irc_session_take(irc_state_t *st)
{
  sock_session_t *s;

  pthread_mutex_lock(&st->sess_lock);
  s = st->session;
  st->session = NULL;
  pthread_mutex_unlock(&st->sess_lock);

  return(s);
}

// Create the session if there is none, and return it referenced. NULL
// means the driver is dead or the socket service refused.
//
// sock_create() logs, and clam() holds clam_mutex across a fan-out that
// a bot:irc: destination carries back into irc_send() -> irc_session_ref()
// -> sess_lock. Building the session under sess_lock therefore closes a
// lock-order cycle, so it is built with the lock released and installed
// afterwards; a loser of that race destroys the session it just made.
static sock_session_t *
irc_session_open(irc_state_t *st)
{
  sock_session_t *s;
  sock_session_t *fresh;

  pthread_mutex_lock(&st->sess_lock);
  s = st->session;

  if(s != NULL)
    sock_hold(s);

  pthread_mutex_unlock(&st->sess_lock);

  if(s != NULL || st->dead)
    return(s);

  fresh = sock_create(st->inst_name, SOCK_TCP, irc_sock_cb, st);

  if(fresh == NULL)
    return(NULL);

  pthread_mutex_lock(&st->sess_lock);

  if(st->session == NULL && !st->dead)
  {
    // The reference this takes is the session's, given back by
    // irc_sock_done() once no socket callback can reach us again.
    irc_state_hold(st);
    sock_set_done(fresh, irc_sock_done);
    st->session = fresh;
    fresh       = NULL;
  }

  s = st->session;

  if(s != NULL)
    sock_hold(s);

  pthread_mutex_unlock(&st->sess_lock);

  if(fresh != NULL)
    sock_destroy(fresh);

  return(s);
}

// Arm the reconnect backoff. The task carries a reference for the whole
// of its wait, because nothing on the teardown path can wait for it.
//
// task_add_deferred() logs, so it runs with sess_lock released for the
// reason irc_session_open() does. `reconnect_arming` reserves the slot
// across that window; whoever clears it — a cancel, or the task itself
// firing early — is telling us the handle is no longer wanted.
static void
irc_arm_reconnect(irc_state_t *st)
{
  char          tname[METHOD_NAME_SZ + 16];
  task_handle_t h;
  uint32_t      delay;
  bool          wanted;

  snprintf(tname, sizeof(tname), "irc_recon_%s", st->inst_name);

  pthread_mutex_lock(&st->sess_lock);

  // One backoff at a time, and none at all once the driver is dead.
  if(st->dead || st->reconnect_arming || st->reconnect_task != TASK_HANDLE_NONE)
  {
    pthread_mutex_unlock(&st->sess_lock);
    return;
  }

  st->reconnect_arming = true;
  delay                = st->reconnect_delay;
  irc_state_hold(st);
  pthread_mutex_unlock(&st->sess_lock);

  h = task_add_deferred(tname, TASK_THREAD, 100, delay * 1000,
      irc_reconnect_task, st);

  pthread_mutex_lock(&st->sess_lock);
  wanted = st->reconnect_arming;
  st->reconnect_arming = false;

  if(wanted)
    st->reconnect_task = h;

  pthread_mutex_unlock(&st->sess_lock);

  // Nothing was scheduled, so the reference is ours to give back; and a
  // task nobody wants any more is ours to unwind, on task_cancel()'s
  // usual terms.
  if(h == TASK_HANDLE_NONE)
    irc_state_release(st);

  else if(!wanted && task_cancel(h))
    irc_state_release(st);
}

// Retire the driver: no new session, no new backoff, and every socket
// callback from here on is a no-op. Idempotent — both halves of the
// teardown (disconnect then destroy) call it, and either may be the
// first if the instance was never connected.
static void
irc_mark_dead(irc_state_t *st)
{
  pthread_mutex_lock(&st->sess_lock);
  st->dead = true;
  pthread_mutex_unlock(&st->sess_lock);
}

// Cancel an armed backoff. task_cancel() reports whether it dequeued the
// task before it ever ran — the only case in which its reference is
// ours to drop. Clearing `reconnect_arming` hands a backoff still being
// submitted the same job, since its handle is not ours to see yet.
static void
irc_cancel_reconnect(irc_state_t *st)
{
  task_handle_t h;

  pthread_mutex_lock(&st->sess_lock);
  h = st->reconnect_task;
  st->reconnect_task   = TASK_HANDLE_NONE;
  st->reconnect_arming = false;
  pthread_mutex_unlock(&st->sess_lock);

  if(task_cancel(h))
    irc_state_release(st);
}

static bool
irc_resolve_server(irc_state_t *st)
{
  char prefix[KV_KEY_SZ];
  char key[KV_KEY_SZ];
  const char *v;
  irc_srv_list_t srvs;
  irc_srv_entry_t entries[IRC_MAX_SRVS];
  uint32_t idx;
  const char *srv;

  // Collect server names for this network.
  snprintf(prefix, sizeof(prefix), IRC_NET_PREFIX "%s.", st->network);

  memset(&srvs, 0, sizeof(srvs));
  kv_iterate_prefix(prefix, irc_srv_list_cb, &srvs);

  if(srvs.count == 0)
    return(FAIL);

  // Build sortable entries with priorities.
  for(uint32_t i = 0; i < srvs.count; i++)
  {
    snprintf(entries[i].name, IRC_SRV_NAME_SZ, "%s", srvs.names[i]);

    snprintf(key, sizeof(key), IRC_NET_PREFIX "%s.%s.priority",
        st->network, srvs.names[i]);
    entries[i].priority = (uint16_t)kv_get_uint(key);
  }

  // Sort by priority (lower = preferred).
  for(uint32_t i = 0; i < srvs.count - 1; i++)
  {
    for(uint32_t j = i + 1; j < srvs.count; j++)
    {
      if(entries[j].priority < entries[i].priority)
      {
        irc_srv_entry_t tmp = entries[i];
        entries[i] = entries[j];
        entries[j] = tmp;
      }
    }
  }

  // Pick server at server_idx, wrapping around.
  idx = st->server_idx % srvs.count;
  srv = entries[idx].name;

  // Read address.
  snprintf(key, sizeof(key), IRC_NET_PREFIX "%s.%s.address",
      st->network, srv);
  v = kv_get_str(key);

  if(v == NULL || v[0] == '\0')
    return(FAIL);

  strlcpy(st->host, v, IRC_HOST_SZ);

  // Read port.
  snprintf(key, sizeof(key), IRC_NET_PREFIX "%s.%s.port",
      st->network, srv);
  st->port = (uint16_t)kv_get_uint(key);

  if(st->port == 0)
    st->port = 6667;

  // Read TLS settings.
  snprintf(key, sizeof(key), IRC_NET_PREFIX "%s.%s.tls",
      st->network, srv);
  st->tls = (uint8_t)kv_get_uint(key);

  snprintf(key, sizeof(key), IRC_NET_PREFIX "%s.%s.tls_verify",
      st->network, srv);
  st->tls_verify = (uint8_t)kv_get_uint(key);

  // Read per-server operator credentials. Both must be present for the
  // bot to attempt OPER at registration (see irc_handle_welcome).
  snprintf(key, sizeof(key), IRC_NET_PREFIX "%s.%s.operator_name",
      st->network, srv);
  v = kv_get_str(key);
  snprintf(st->operator_name, sizeof(st->operator_name), "%s", v ? v : "");

  snprintf(key, sizeof(key), IRC_NET_PREFIX "%s.%s.operator_password",
      st->network, srv);
  v = kv_get_str(key);
  snprintf(st->operator_pass, sizeof(st->operator_pass), "%s", v ? v : "");

  // An empty pair is the normal case for a bot that is not meant to be an
  // oper. A half-set pair is a wiped or mistyped credential, and OPER is
  // then skipped as silently as if it had never been configured.
  if((st->operator_name[0] == '\0') != (st->operator_pass[0] == '\0'))
    clam(CLAM_WARN, "irc", "only one of " IRC_NET_PREFIX "%s.%s.operator_name"
        "/_password is set — OPER will not be attempted", st->network, srv);

  // Read per-server output-queueing flag.
  snprintf(key, sizeof(key), IRC_NET_PREFIX "%s.%s.no_output_queueing",
      st->network, srv);
  st->no_output_queueing = (kv_get_uint(key) != 0);

  return(SUCCESS);
}

static bool
irc_load_config(irc_state_t *st)
{
  const char *v;
  char key[KV_KEY_SZ];

  // --- Instance-level keys (bot.<botname>.irc.*) ---

  snprintf(key, sizeof(key), "%snetwork", st->kv_prefix);
  v = kv_get_str(key);

  if(v == NULL || v[0] == '\0')
  {
    clam(CLAM_WARN, "irc", "%snetwork is not configured", st->kv_prefix);
    return(FAIL);
  }

  strlcpy(st->network, v, IRC_NET_NAME_SZ);

  snprintf(key, sizeof(key), "%snick", st->kv_prefix);
  v = kv_get_str(key);

  if(v != NULL)
    strlcpy(st->nick, v, IRC_NICK_SZ);

  snprintf(key, sizeof(key), "%snick2", st->kv_prefix);
  v = kv_get_str(key);

  if(v != NULL)
    strlcpy(st->nick2, v, IRC_NICK_SZ);

  snprintf(key, sizeof(key), "%snick3", st->kv_prefix);
  v = kv_get_str(key);

  if(v != NULL)
    strlcpy(st->nick3, v, IRC_NICK_SZ);

  snprintf(key, sizeof(key), "%suser", st->kv_prefix);
  v = kv_get_str(key);

  if(v != NULL)
    strlcpy(st->user, v, IRC_NICK_SZ);

  snprintf(key, sizeof(key), "%srealname", st->kv_prefix);
  v = kv_get_str(key);

  if(v != NULL)
    strlcpy(st->realname, v, KV_STR_SZ);

  // --- Network-level keys (irc.net.<name>.*) ---

  snprintf(key, sizeof(key), IRC_NET_PREFIX "%s.pass", st->network);
  v = kv_get_str(key);

  if(v != NULL)
    strlcpy(st->pass, v, KV_STR_SZ);

  snprintf(key, sizeof(key), IRC_NET_PREFIX "%s.reconnect_delay",
      st->network);
  st->reconnect_delay = (uint32_t)kv_get_uint(key);

  if(st->reconnect_delay == 0)
    st->reconnect_delay = 30;

  // Resolve the current server from the network definition.
  // irc_resolve_server() handles wrapping internally.
  if(irc_resolve_server(st) != SUCCESS)
  {
    clam(CLAM_WARN, "irc",
        "network '%s' has no servers defined", st->network);
    return(FAIL);
  }

  // Validate required fields.
  if(st->nick[0] == '\0')
  {
    clam(CLAM_WARN, "irc", "%snick is not configured", st->kv_prefix);
    return(FAIL);
  }

  // Default user to nick if not set.
  if(st->user[0] == '\0')
    snprintf(st->user, IRC_NICK_SZ, "%s", st->nick);

  // Reset nick attempt counter for fresh connection.
  st->nick_attempt = 0;

  return(SUCCESS);
}


static void
irc_handle_self_join(irc_state_t *st, const char *channel)
{
  const char *channame;
  char key[KV_KEY_SZ];
  uint64_t announce;
  const char *text;
  char expanded[IRC_LINE_SZ];

  if(channel == NULL || channel[0] != '#')
    return;

  // Warm the nick->user@host context cache for everyone already
  // present: identity is stateless per-message now, so a member must
  // be resolvable before their first line — the 352 replies land in
  // irc_handle_whoreply.
  irc_send_raw(st, "WHO %s", channel);

  // Strip '#' for KV key lookup.
  channame = channel + 1;

  // Check announce flag.
  snprintf(key, sizeof(key), "%schan.%s.announce",
      st->kv_prefix, channame);
  announce = kv_get_uint(key);

  if(announce == 0)
    return;

  // Read announcetext.
  snprintf(key, sizeof(key), "%schan.%s.announcetext",
      st->kv_prefix, channame);
  text = kv_get_str(key);

  if(text == NULL || text[0] == '\0')
    return;

  // Expand variables and send.
  irc_expand_vars(text, expanded, sizeof(expanded), st, channel);

  if(expanded[0] != '\0')
    irc_send_privmsg(st, channel, expanded);
}

// kv_iterate_prefix callback: extract unique channel names from keys.
// Key format: "bot.<name>.irc.chan.<channame>.<property>"
// Runs under KV lock — must not call kv_* functions.
void
irc_chan_collect_cb(const char *key, kv_type_t type,
    const char *value_str, void *data)
{
  irc_chan_collect_t *cc = data;
  const char *suffix;
  const char *dot;
  size_t nlen;

  (void)type;
  (void)value_str;

  if(cc->count >= IRC_MAX_CHANS)
    return;

  // Extract channel name: everything between prefix and the next '.'.
  suffix = key + cc->prefix_len;
  dot = strchr(suffix, '.');

  if(dot == NULL)
    return;

  nlen = (size_t)(dot - suffix);

  if(nlen == 0 || nlen >= IRC_CHAN_SZ)
    return;

  for(uint32_t i = 0; i < cc->count; i++)
    if(strncmp(cc->names[i], suffix, nlen) == 0 &&
        cc->names[i][nlen] == '\0')
      return;

  memcpy(cc->names[cc->count], suffix, nlen);
  cc->names[cc->count][nlen] = '\0';
  cc->count++;
}

// Compose one of a channel's KV keys. False when it would not fit: a key
// that overruns KV_KEY_SZ addresses a different, shorter row, and this
// project has already paid once for two long channel names collapsing
// onto one (include/kv.h).
static bool
irc_chan_key(char *out, size_t out_sz, const char *prefix,
    const char *chan, const char *prop)
{
  return(snprintf(out, out_sz, "%s%s%s", prefix, chan, prop)
      < (int)out_sz);
}

static void
irc_join_channels(irc_state_t *st)
{
  // Build the channel prefix: "bot.<botname>.irc.chan."
  char chan_prefix[KV_KEY_SZ];
  irc_chan_collect_t cc;

  snprintf(chan_prefix, sizeof(chan_prefix), "%schan.", st->kv_prefix);

  // Discover all configured channels.
  memset(&cc, 0, sizeof(cc));
  cc.prefix_len = strlen(chan_prefix);

  kv_iterate_prefix(chan_prefix, irc_chan_collect_cb, &cc);

  // Silence here is what made one bot's absence from its own channel
  // invisible: registration had succeeded and the state was AVAILABLE.
  if(cc.count == 0)
  {
    clam(CLAM_WARN, "irc", "no channels configured under '%s' — %s joins "
        "nothing", chan_prefix, st->cur_nick);
    return;
  }

  // Join each channel that has autojoin enabled.
  for(uint32_t i = 0; i < cc.count; i++)
  {
    char key[KV_KEY_SZ];
    uint64_t autojoin;
    const char *chankey;

    // Check autojoin. Silence would be wrong here for the same reason
    // the empty list above is: the channel is configured, and not
    // joining it is the thing nobody could see.
    if(!irc_chan_key(key, sizeof(key), chan_prefix, cc.names[i],
        ".autojoin"))
    {
      clam(CLAM_WARN, "irc", "channel name too long to key — not joining "
          "#%s", cc.names[i]);
      continue;
    }

    autojoin = kv_get_uint(key);

    if(autojoin == 0)
      continue;

    // Read channel key (password).
    chankey = irc_chan_key(key, sizeof(key), chan_prefix, cc.names[i],
        ".key") ? kv_get_str(key) : NULL;

    if(chankey != NULL && chankey[0] != '\0')
    {
      clam(CLAM_INFO, "irc", "joining #%s (with key)", cc.names[i]);
      irc_send_raw(st, "JOIN #%s %s", cc.names[i], chankey);
    }

    else
    {
      clam(CLAM_INFO, "irc", "joining #%s", cc.names[i]);
      irc_send_raw(st, "JOIN #%s", cc.names[i]);
    }
  }
}

// IRC message handling

// Handle a PRIVMSG: deliver to subscribers via method abstraction.
static void
irc_handle_privmsg(irc_state_t *st, const irc_parsed_msg_t *p)
{
  method_msg_t msg;
  char target[METHOD_CHANNEL_SZ];
  const char *body;

  // Refresh the sender's user@host — consumers build "nick!<ctx>" and
  // need the full MFA triple. A line is the freshest evidence there is,
  // so it overwrites whatever JOIN or WHO recorded earlier.
  if(p->user[0] != '\0' && p->host[0] != '\0')
  {
    char uh[IRC_USERHOST_SZ];

    snprintf(uh, sizeof(uh), "%s@%s", p->user, p->host);
    irc_user_seen(st, p->nick, uh);
  }

  // Build message context on stack.
  memset(&msg, 0, sizeof(msg));

  strlcpy(msg.sender, p->nick, METHOD_SENDER_SZ);

  // Determine channel: if the target is our nick, it's a DM (leave empty).
  // Extract the first word from params as the target.
  {
    const char *end = strchr(p->params, ' ');
    size_t tlen = end ? (size_t)(end - p->params) : strlen(p->params);

    if(tlen >= METHOD_CHANNEL_SZ) tlen = METHOD_CHANNEL_SZ - 1;

    memcpy(target, p->params, tlen);
    target[tlen] = '\0';
  }

  if(target[0] != '\0' &&
      strncasecmp(target, st->cur_nick, IRC_NICK_SZ) != 0)
    memcpy(msg.channel, target, METHOD_CHANNEL_SZ);

  // Detect CTCP ACTION ("\x01ACTION <text>\x01" or unterminated variant).
  // Flag the message as an action and strip the CTCP markers so subscribers
  // see only the human-readable text. Non-ACTION CTCPs are dropped: we do
  // not want to accidentally deliver PING/VERSION payloads as chat lines.
  body = p->trailing;
  if(body[0] == '\001')
  {
    const char *after = body + 1;
    if(strncmp(after, "ACTION ", 7) == 0 || strcmp(after, "ACTION") == 0)
    {
      const char *at = after + (after[6] == ' ' ? 7 : 6);
      size_t len = strlen(at);
      if(len > 0 && at[len - 1] == '\001') len--;  // strip trailing marker
      if(len >= METHOD_TEXT_SZ) len = METHOD_TEXT_SZ - 1;
      memcpy(msg.text, at, len);
      msg.text[len] = '\0';
      msg.is_action = true;
    }

    else
      // Non-ACTION CTCP — ignore (PING, VERSION, etc. are not chat lines).
      return;
  }

  else
    strlcpy(msg.text, body, METHOD_TEXT_SZ);
  msg.timestamp = time(NULL);

  // Store full prefix in metadata for diagnostics / auth context.
  strlcpy(msg.metadata, p->prefix, METHOD_META_SZ);

  // Project the prefix onto the generic identity tuple consumers see.
  // Failure (malformed prefix, unsafe bytes) leaves all four fields
  // empty — the message still delivers, but identity matching cannot
  // tie it to a dossier. That's acceptable: the chat plugin treats an
  // empty tuple as "unknown sender" and either creates an anonymous
  // dossier or skips depending on the bot's anonymous_dossiers knob.
  (void)irc_identity_fill_quad(p->prefix,
      msg.nickname,    sizeof(msg.nickname),
      msg.username,    sizeof(msg.username),
      msg.hostname,    sizeof(msg.hostname),
      msg.verified_id, sizeof(msg.verified_id));

  method_deliver(st->inst, &msg);
}

// Kick-unidentified deferred task

// Closure for the delayed kick check.
typedef struct
{
  char inst_name[METHOD_NAME_SZ]; // method instance name (e.g. "mybot_irc")
  char channel[IRC_CHAN_SZ + 1];  // full channel name including '#'
  char nick[IRC_NICK_SZ];        // nick at time of join
  char host[IRC_HOST_SZ];        // host at time of join (for MFA context)
} irc_kick_check_t;

// Derive the bot name from an IRC method instance name by stripping "_irc".
// out: output buffer (must be at least METHOD_NAME_SZ)
static void
irc_botname_from_inst(const char *inst_name, char *out, size_t out_sz)
{
  const char *suffix = "_irc";
  size_t nlen = strlen(inst_name);
  size_t slen = strlen(suffix);

  if(nlen > slen && strcmp(inst_name + nlen - slen, suffix) == 0)
  {
    size_t copy = nlen - slen;

    if(copy >= out_sz)
      copy = out_sz - 1;

    memcpy(out, inst_name, copy);
    out[copy] = '\0';
  }

  else
    strlcpy(out, inst_name, out_sz);
}

// Deferred task callback: check if user is still unidentified, kick if so.
static void
irc_kick_unident_task(task_t *t)
{
  irc_kick_check_t *kc = t->data;
  method_inst_t *inst;
  irc_state_t *st;
  irc_channel_t *ch;
  bool have_ops;
  bool still_here = false;
  char botname[METHOD_NAME_SZ] = {0};
  bot_inst_t *bot;
  char ubuf[USERNS_USER_SZ];
  const char *channame;
  char key[KV_KEY_SZ];
  const char *msg;

  t->state = TASK_ENDED;

  if(kc == NULL)
    return;

  // Resolve method instance.
  inst = method_find(kc->inst_name);

  if(inst == NULL)
    goto done;

  st = method_get_handle(inst);

  if(st == NULL || !st->connected)
    goto done;

  // Check bot still has ops on the channel.
  pthread_mutex_lock(&st->chan_mutex);

  ch = irc_chan_find(st, kc->channel);
  have_ops = (ch != NULL) ? ch->have_ops : false;

  if(ch != NULL)
    still_here = (irc_member_find(ch, kc->nick) != NULL);

  pthread_mutex_unlock(&st->chan_mutex);

  if(!have_ops || !still_here)
    goto done;

  // Check if user is now identified.
  irc_botname_from_inst(kc->inst_name, botname, sizeof(botname));

  bot = bot_find(botname);

  if(bot == NULL)
    goto done;

  // Resolve via the method context map (real nick!user@host — the
  // stateless resolver needs exact metadata, not a glob).
  if(bot_identity_resolve(bot, inst, kc->nick, NULL,
      ubuf, sizeof(ubuf)))
  {
    // User identified in time.
    goto done;
  }

  // Still unidentified — kick.
  channame = (kc->channel[0] == '#') ?
      kc->channel + 1 : kc->channel;

  // Registered with the channel's group (irc.h) when the channel was
  // added, so the declaration answers here and there is none to restate.
  // An empty reason is what `set kv --clear` on the key asks for, and
  // KICK takes one.
  snprintf(key, sizeof(key), "%schan.%s.admin.kick_unident_msg",
      st->kv_prefix, channame);
  msg = kv_get_str(key);

  irc_send_raw(st, "KICK %s %s :%s", kc->channel, kc->nick, msg);
  clam(CLAM_INFO, "irc", "%s: kicked unidentified user %s",
      kc->channel, kc->nick);

done:

  method_release(inst);
  mem_free(kc);
}

static void irc_handle_ping    (irc_state_t *, const irc_parsed_msg_t *);
static void irc_handle_welcome (irc_state_t *, const irc_parsed_msg_t *);
static void irc_handle_namreply(irc_state_t *, const irc_parsed_msg_t *);
static void irc_handle_endnames(irc_state_t *, const irc_parsed_msg_t *);
static void irc_handle_topic332(irc_state_t *, const irc_parsed_msg_t *);
static void irc_handle_youreoper(irc_state_t *, const irc_parsed_msg_t *);
static void irc_handle_badpassword(irc_state_t *, const irc_parsed_msg_t *);
static void irc_handle_whoreply(irc_state_t *, const irc_parsed_msg_t *);
static void irc_handle_join    (irc_state_t *, const irc_parsed_msg_t *);
static void irc_handle_part    (irc_state_t *, const irc_parsed_msg_t *);
static void irc_handle_quit    (irc_state_t *, const irc_parsed_msg_t *);
static void irc_handle_kick    (irc_state_t *, const irc_parsed_msg_t *);
static void irc_handle_nick    (irc_state_t *, const irc_parsed_msg_t *);
static void irc_handle_topic   (irc_state_t *, const irc_parsed_msg_t *);
static void irc_handle_mode    (irc_state_t *, const irc_parsed_msg_t *);
static void irc_handle_nickinuse(irc_state_t *, const irc_parsed_msg_t *);
static void irc_handle_error   (irc_state_t *, const irc_parsed_msg_t *);

static const struct {
  const char *cmd;
  void      (*fn)(irc_state_t *, const irc_parsed_msg_t *);
} irc_cmd_table[] = {
  { "PING",    irc_handle_ping     },
  { "001",     irc_handle_welcome  },
  { "352",     irc_handle_whoreply },
  { "353",     irc_handle_namreply },
  { "366",     irc_handle_endnames },
  { "381",     irc_handle_youreoper},
  { "464",     irc_handle_badpassword},
  { "491",     irc_handle_badpassword},
  { "332",     irc_handle_topic332 },
  { "JOIN",    irc_handle_join     },
  { "PART",    irc_handle_part     },
  { "QUIT",    irc_handle_quit     },
  { "KICK",    irc_handle_kick     },
  { "NICK",    irc_handle_nick     },
  { "TOPIC",   irc_handle_topic    },
  { "MODE",    irc_handle_mode     },
  { "PRIVMSG", irc_handle_privmsg  },
  { "433",     irc_handle_nickinuse},
  { "ERROR",   irc_handle_error    },
  { NULL,      NULL                }
};

static void
irc_handle_ping(irc_state_t *st, const irc_parsed_msg_t *p)
{
  irc_send_raw(st, "PONG :%s", p->has_trailing ? p->trailing : "");
}

static void
irc_handle_welcome(irc_state_t *st, const irc_parsed_msg_t *p)
{
  (void)p;
  st->registered = true;
  clam(CLAM_INFO, "irc", "registered as %s on %s", st->cur_nick, st->host);
  method_set_state(st->inst, METHOD_AVAILABLE);

  // Request IRC-operator status before joining, so any relaxed flood
  // limits the server grants opers already apply to the autojoin burst.
  // Both credentials must be configured for this server. The password
  // is never logged.
  if(st->operator_name[0] != '\0' && st->operator_pass[0] != '\0')
  {
    clam(CLAM_INFO, "irc", "requesting operator status as '%s'",
        st->operator_name);
    irc_send_raw(st, "OPER %s %s", st->operator_name, st->operator_pass);
  }

  else
    clam(CLAM_INFO, "irc", "no operator credentials for %s on %s — OPER not "
        "attempted, operator-only actions such as KILL are unavailable",
        st->network, st->host);

  irc_join_channels(st);
}

// RPL_YOUREOPER — the server granted the OPER request made at
// registration. This is the only confirmation that the bot holds IRC
// operator privileges, and it is what lets irc_eject reach for KILL.
static void
irc_handle_youreoper(irc_state_t *st, const irc_parsed_msg_t *p)
{
  (void)p;

  __atomic_store_n(&st->is_oper, true, __ATOMIC_RELAXED);
  clam(CLAM_INFO, "irc", "granted IRC operator status");
}

// ERR_PASSWDMISMATCH (464) and ERR_NOOPERHOST (491) — the server refused
// a credential we offered. Past registration the only one the bot offers
// is the OPER pair, and its refusal is otherwise invisible: is_oper stays
// false and irc_eject silently loses KILL. Before registration a 464 is
// the server password instead, and the link is about to close.
static void
irc_handle_badpassword(irc_state_t *st, const irc_parsed_msg_t *p)
{
  const char *why = p->has_trailing ? p->trailing : "no reason given";

  if(!st->registered)
  {
    clam(CLAM_WARN, "irc", "%s on %s rejected the server password (%s: %s) — "
        "the link will close", st->network, st->host, p->command, why);
    return;
  }

  clam(CLAM_WARN, "irc", "%s on %s refused OPER as '%s' (%s: %s) — check "
      "operator_name/_password; operator-only actions such as KILL are "
      "unavailable", st->network, st->host, st->operator_name, p->command,
      why);
}

static void
irc_handle_namreply(irc_state_t *st, const irc_parsed_msg_t *p)
{
  // Find the channel name (last word in params starting with # or &).
  const char *chan = NULL;
  const char *s = p->params;

  while(*s != '\0')
  {
    if(*s == '#' || *s == '&')
    {
      chan = s;
      break;
    }

    s++;
  }

  if(chan == NULL || !p->has_trailing)
    return;

  // Extract channel name (up to space or end).
  char channel[IRC_CHAN_SZ + 1];
  size_t i = 0;
  const char *p_nick;

  while(chan[i] != '\0' && chan[i] != ' ' && i < IRC_CHAN_SZ)
  {
    channel[i] = chan[i];
    i++;
  }

  channel[i] = '\0';

  // Parse nicks from trailing, capturing mode prefixes (@+%~&).
  p_nick = p->trailing;

  while(*p_nick != '\0')
  {
    uint8_t flags = 0;
    char nick[IRC_NICK_SZ];
    size_t nlen = 0;

    while(*p_nick == ' ')
      p_nick++;

    if(*p_nick == '\0')
      break;

    while(*p_nick == '@' || *p_nick == '+' || *p_nick == '%' ||
          *p_nick == '~' || *p_nick == '&')
    {
      if(*p_nick == '@') flags |= IRC_MFLAG_OP;
      else if(*p_nick == '+') flags |= IRC_MFLAG_VOICE;
      else if(*p_nick == '%') flags |= IRC_MFLAG_HALFOP;
      else if(*p_nick == '~') flags |= IRC_MFLAG_OWNER;
      else if(*p_nick == '&') flags |= IRC_MFLAG_ADMIN;
      p_nick++;
    }

    while(*p_nick != '\0' && *p_nick != ' ' && nlen < IRC_NICK_SZ - 1)
      nick[nlen++] = *p_nick++;

    nick[nlen] = '\0';

    if(nlen == 0)
      continue;

    irc_chan_add_nick(st, channel, nick);

    if(flags != 0)
    {
      irc_channel_t *ch;

      pthread_mutex_lock(&st->chan_mutex);

      ch = irc_chan_find(st, channel);

      if(ch != NULL)
      {
        irc_member_t *m = irc_member_find(ch, nick);

        if(m != NULL)
          m->mode_flags = flags;
      }

      pthread_mutex_unlock(&st->chan_mutex);
    }
  }
}

static void
irc_handle_endnames(irc_state_t *st, const irc_parsed_msg_t *p)
{
  const char *s = p->params;
  char channel[IRC_CHAN_SZ + 1];
  size_t ci = 0;
  irc_channel_t *ch;
  bool has_ops;

  while(*s != '\0' && *s != ' ')
    s++;

  while(*s == ' ')
    s++;

  while(*s != '\0' && *s != ' ' && ci < IRC_CHAN_SZ)
  {
    channel[ci] = *s++;
    ci++;
  }

  channel[ci] = '\0';

  if(channel[0] != '#' && channel[0] != '&')
    return;

  pthread_mutex_lock(&st->chan_mutex);

  ch = irc_chan_find(st, channel);

  if(ch != NULL)
  {
    irc_member_t *self = irc_member_find(ch, st->cur_nick);

    if(self != NULL && (self->mode_flags & IRC_MFLAG_OP))
      ch->have_ops = true;
  }

  has_ops = (ch != NULL) ? ch->have_ops : false;

  pthread_mutex_unlock(&st->chan_mutex);

  if(has_ops)
    irc_apply_chan_admin(st, channel);
}

static void
irc_handle_topic332(irc_state_t *st, const irc_parsed_msg_t *p)
{
  const char *s = p->params;
  char channel[IRC_CHAN_SZ + 1];
  size_t ci = 0;
  irc_channel_t *ch;

  while(*s != '\0' && *s != ' ')
    s++;

  while(*s == ' ')
    s++;

  while(*s != '\0' && *s != ' ' && ci < IRC_CHAN_SZ)
  {
    channel[ci] = *s++;
    ci++;
  }

  channel[ci] = '\0';

  if(!p->has_trailing || (channel[0] != '#' && channel[0] != '&'))
    return;

  pthread_mutex_lock(&st->chan_mutex);

  ch = irc_chan_find(st, channel);

  if(ch != NULL)
    strlcpy(ch->topic, p->trailing, IRC_LINE_SZ);

  pthread_mutex_unlock(&st->chan_mutex);
}

// RPL_WHOREPLY (352): "<me> <channel> <user> <host> <server> <nick> ..."
// One reply per member. The WHO fired on join is what fills in the
// user@host that NAMES (nicks only) could not supply.
static void
irc_handle_whoreply(irc_state_t *st, const irc_parsed_msg_t *p)
{
  char user[IRC_NICK_SZ] = {0};
  char host[IRC_HOST_SZ] = {0};
  char nick[IRC_NICK_SZ] = {0};
  char uh[IRC_USERHOST_SZ];
  const char *tok = p->params;
  uint32_t field = 0;

  // Walk space-separated params: field 2 = user, 3 = host, 5 = nick.
  while(*tok != '\0')
  {
    const char *end = strchr(tok, ' ');
    size_t len = (end != NULL) ? (size_t)(end - tok) : strlen(tok);

    if(field == 2 && len < sizeof(user))
    {
      memcpy(user, tok, len);
      user[len] = '\0';
    }

    else if(field == 3 && len < sizeof(host))
    {
      memcpy(host, tok, len);
      host[len] = '\0';
    }

    else if(field == 5 && len < sizeof(nick))
    {
      memcpy(nick, tok, len);
      nick[len] = '\0';
      break;
    }

    if(end == NULL)
      break;

    tok = end + 1;
    field++;
  }

  if(user[0] == '\0' || host[0] == '\0' || nick[0] == '\0')
    return;

  snprintf(uh, sizeof(uh), "%s@%s", user, host);
  irc_user_seen(st, nick, uh);
}

static void
irc_handle_join(irc_state_t *st, const irc_parsed_msg_t *p)
{
  // Channel is in trailing or params depending on server.
  const char *channel = p->has_trailing ? p->trailing : p->params;
  const char *channame;
  char key[KV_KEY_SZ];
  irc_channel_t *ch;
  bool have_ops;
  char botname[METHOD_NAME_SZ] = {0};
  bot_inst_t *bot;
  char mfa[IRC_MFA_SZ];
  char ubuf[USERNS_USER_SZ];
  uint32_t delay;
  irc_kick_check_t *kc;

  if(channel[0] == '\0')
    return;

  irc_chan_add_nick(st, channel, p->nick);

  // Record the joiner's user@host from the JOIN prefix so they are
  // resolvable before their first line. This runs after the member
  // exists, which is what gives irc_user_seen() somewhere to write.
  if(p->user[0] != '\0' && p->host[0] != '\0')
  {
    char uh[IRC_USERHOST_SZ];

    snprintf(uh, sizeof(uh), "%s@%s", p->user, p->host);
    irc_user_seen(st, p->nick, uh);
  }

  // Handle our own joins.
  if(strncasecmp(p->nick, st->cur_nick, IRC_NICK_SZ) == 0)
  {
    clam(CLAM_INFO, "irc", "joined %s", channel);
    irc_handle_self_join(st, channel);
    return;
  }

  if(channel[0] != '#')
    return;

  // Kick-unident enforcement: unidentified joiner on an admin-managed channel.
  channame = channel + 1;
  snprintf(key, sizeof(key), "%schan.%s.admin.enabled",
      st->kv_prefix, channame);

  if(kv_get_uint(key) == 0)
    return;

  snprintf(key, sizeof(key), "%schan.%s.admin.kick_unident",
      st->kv_prefix, channame);

  if(kv_get_uint(key) == 0)
    return;

  pthread_mutex_lock(&st->chan_mutex);
  ch = irc_chan_find(st, channel);
  have_ops = (ch != NULL) ? ch->have_ops : false;
  pthread_mutex_unlock(&st->chan_mutex);

  if(!have_ops)
    return;

  irc_botname_from_inst(st->inst_name, botname, sizeof(botname));
  bot = bot_find(botname);
  snprintf(mfa, sizeof(mfa), "%s!%s@%s", p->nick, p->user, p->host);

  if(bot != NULL &&
     bot_identity_resolve(bot, st->inst, p->nick, mfa,
        ubuf, sizeof(ubuf)))
    return;

  snprintf(key, sizeof(key), "%schan.%s.admin.kick_unident_delay",
      st->kv_prefix, channame);
  delay = (uint32_t)kv_get_uint_or_default(key);

  kc = mem_alloc("irc", "kick_check", sizeof(*kc));
  strlcpy(kc->inst_name, st->inst_name, sizeof(kc->inst_name));
  strlcpy(kc->channel, channel, sizeof(kc->channel));
  strlcpy(kc->nick, p->nick, sizeof(kc->nick));
  strlcpy(kc->host, p->host, sizeof(kc->host));

  task_add_deferred("irc-kick-unident",
      TASK_ANY, 200, delay * 1000, irc_kick_unident_task, kc);
}

static void
irc_handle_part(irc_state_t *st, const irc_parsed_msg_t *p)
{
  char channel[IRC_CHAN_SZ + 1];
  size_t i = 0;

  while(p->params[i] != '\0' && p->params[i] != ' ' && i < IRC_CHAN_SZ)
  {
    channel[i] = p->params[i];
    i++;
  }

  channel[i] = '\0';

  if(strncasecmp(p->nick, st->cur_nick, IRC_NICK_SZ) == 0)
    irc_chan_remove(st, channel);
  else
    irc_chan_remove_nick(st, channel, p->nick);
}

static void
irc_handle_quit(irc_state_t *st, const irc_parsed_msg_t *p)
{
  irc_chan_remove_nick_all(st, p->nick);
}

static void
irc_handle_kick(irc_state_t *st, const irc_parsed_msg_t *p)
{
  char channel[IRC_CHAN_SZ + 1];
  char kicked[IRC_NICK_SZ];
  size_t i = 0;
  const char *k;
  size_t j = 0;

  while(p->params[i] != '\0' && p->params[i] != ' ' && i < IRC_CHAN_SZ)
  {
    channel[i] = p->params[i];
    i++;
  }

  channel[i] = '\0';

  k = p->params + i;

  while(*k == ' ')
    k++;

  while(*k != '\0' && *k != ' ' && j < IRC_NICK_SZ - 1)
    kicked[j++] = *k++;

  kicked[j] = '\0';

  if(strncasecmp(kicked, st->cur_nick, IRC_NICK_SZ) == 0)
    irc_chan_remove(st, channel);
  else
    irc_chan_remove_nick(st, channel, kicked);
}

static void
irc_handle_nick(irc_state_t *st, const irc_parsed_msg_t *p)
{
  const char  *raw_nick = p->has_trailing ? p->trailing : p->params;
  char         new_nick[IRC_NICK_SZ];
  method_msg_t nmsg;

  if(raw_nick[0] == '\0')
    return;

  // The argument arrives in a line-sized field but names a nick, and every
  // other nick this driver stores is IRC_NICK_SZ. Clamp once, here, so the
  // rename, the delivered message and the MFA all agree on the same string.
  strlcpy(new_nick, raw_nick, sizeof(new_nick));

  irc_chan_rename_nick(st, p->nick, new_nick);

  if(strncasecmp(p->nick, st->cur_nick, IRC_NICK_SZ) == 0)
    strlcpy(st->cur_nick, new_nick, IRC_NICK_SZ);

  // Deliver NICK_CHANGE so dossier-aware bots can merge both identities.
  // The new identity goes in the regular nickname/username/hostname/
  // verified_id fields; the old identity goes in prev_*. Chat collapses
  // both into the same dossier without re-running the scorer.
  memset(&nmsg, 0, sizeof(nmsg));
  nmsg.kind = METHOD_MSG_NICK_CHANGE;
  strlcpy(nmsg.sender, p->nick, METHOD_SENDER_SZ);
  strlcpy(nmsg.text, new_nick, METHOD_TEXT_SZ);
  snprintf(nmsg.metadata, METHOD_META_SZ, "%s!%s@%s",
      new_nick, p->user, p->host);
  strlcpy(nmsg.prev_metadata, p->prefix, METHOD_META_SZ);

  (void)irc_identity_fill_quad(nmsg.metadata,
      nmsg.nickname,    sizeof(nmsg.nickname),
      nmsg.username,    sizeof(nmsg.username),
      nmsg.hostname,    sizeof(nmsg.hostname),
      nmsg.verified_id, sizeof(nmsg.verified_id));

  (void)irc_identity_fill_quad(nmsg.prev_metadata,
      nmsg.prev_nickname,    sizeof(nmsg.prev_nickname),
      nmsg.prev_username,    sizeof(nmsg.prev_username),
      nmsg.prev_hostname,    sizeof(nmsg.prev_hostname),
      nmsg.prev_verified_id, sizeof(nmsg.prev_verified_id));

  nmsg.timestamp = time(NULL);
  method_deliver(st->inst, &nmsg);
}

static void
irc_handle_topic(irc_state_t *st, const irc_parsed_msg_t *p)
{
  char channel[IRC_CHAN_SZ + 1];
  size_t ci = 0;
  const char *new_topic;
  irc_channel_t *ch;
  bool have_ops = false;
  const char *channame;
  const char *wanted;
  char key[KV_KEY_SZ];

  while(p->params[ci] != '\0' && p->params[ci] != ' ' && ci < IRC_CHAN_SZ)
  {
    channel[ci] = p->params[ci];
    ci++;
  }

  channel[ci] = '\0';

  if(channel[0] != '#' && channel[0] != '&')
    return;

  new_topic = p->has_trailing ? p->trailing : "";

  pthread_mutex_lock(&st->chan_mutex);

  ch = irc_chan_find(st, channel);

  if(ch != NULL)
  {
    strlcpy(ch->topic, new_topic, IRC_LINE_SZ);
    have_ops = ch->have_ops;
  }

  pthread_mutex_unlock(&st->chan_mutex);

  if(!have_ops || strncasecmp(p->nick, st->cur_nick, IRC_NICK_SZ) == 0)
    return;

  channame = channel + 1;
  snprintf(key, sizeof(key), "%schan.%s.admin.enabled",
      st->kv_prefix, channame);

  if(kv_get_uint(key) == 0)
    return;

  snprintf(key, sizeof(key), "%schan.%s.admin.topic.enabled",
      st->kv_prefix, channame);

  if(kv_get_uint(key) == 0)
    return;

  snprintf(key, sizeof(key), "%schan.%s.admin.topic.value",
      st->kv_prefix, channame);
  wanted = kv_get_str(key);

  if(wanted != NULL && wanted[0] != '\0' && strcmp(new_topic, wanted) != 0)
  {
    irc_send_raw(st, "TOPIC %s :%s", channel, wanted);
    clam(CLAM_INFO, "irc", "%s: restored topic (changed by %s)",
        channel, p->nick);
  }
}

static void
irc_handle_mode(irc_state_t *st, const irc_parsed_msg_t *p)
{
  char channel[IRC_CHAN_SZ + 1];
  size_t ci = 0;
  const char *mp;
  const char *mode_str;
  bool adding = true;
  bool key_removed = false;
  const char *param_ptr;
  bool is_self;
  irc_channel_t *ch;
  bool had_ops;
  bool now_has_ops;
  const char *channame;
  const char *val;
  char key[KV_KEY_SZ];

  while(p->params[ci] != '\0' && p->params[ci] != ' ' && ci < IRC_CHAN_SZ)
  {
    channel[ci] = p->params[ci];
    ci++;
  }

  channel[ci] = '\0';

  if(channel[0] != '#' && channel[0] != '&')
    return;

  mp = p->params + ci;

  while(*mp == ' ')
    mp++;

  if(*mp == '\0')
    return;

  mode_str = mp;

  while(*mp != '\0' && *mp != ' ')
    mp++;

  while(*mp == ' ')
    mp++;

  // mp now points at the first parameter nick (or '\0').
  param_ptr = mp;
  is_self = (strncasecmp(p->nick, st->cur_nick, IRC_NICK_SZ) == 0);

  pthread_mutex_lock(&st->chan_mutex);

  ch = irc_chan_find(st, channel);
  had_ops = (ch != NULL) ? ch->have_ops : false;

  for(const char *mc = mode_str; *mc != '\0' && *mc != ' '; mc++)
  {
    uint8_t flag;
    bool takes_param;

    if(*mc == '+')
    {
      adding = true;
      continue;
    }

    if(*mc == '-')
    {
      adding = false;
      continue;
    }

    flag = irc_mode_to_flag(*mc);

    takes_param = (*mc == 'o' || *mc == 'v' || *mc == 'h' ||
        *mc == 'q' || *mc == 'a' || *mc == 'k' || *mc == 'b' ||
        (*mc == 'l' && adding));

    if(*mc == 'k' && !adding)
      key_removed = true;

    if(takes_param)
    {
      char param_nick[IRC_NICK_SZ];
      size_t pn = 0;

      while(*param_ptr != '\0' && *param_ptr != ' ' &&
          pn < IRC_NICK_SZ - 1)
        param_nick[pn++] = *param_ptr++;

      param_nick[pn] = '\0';

      while(*param_ptr == ' ')
        param_ptr++;

      if(flag != 0 && ch != NULL && pn > 0)
      {
        irc_member_t *m = irc_member_find(ch, param_nick);

        if(m != NULL)
        {
          if(adding)
            m->mode_flags |= flag;
          else
            m->mode_flags &= ~flag;
        }

        if(flag == IRC_MFLAG_OP &&
            strncasecmp(param_nick, st->cur_nick, IRC_NICK_SZ) == 0)
        {
          ch->have_ops = adding;

          if(!adding)
            clam(CLAM_INFO, "irc", "%s: lost ops (deopped by %s)",
                channel, p->nick);
        }
      }
    }
  }

  now_has_ops = (ch != NULL) ? ch->have_ops : false;

  pthread_mutex_unlock(&st->chan_mutex);

  if(!had_ops && now_has_ops)
    irc_apply_chan_admin(st, channel);

  if(!key_removed || !now_has_ops || is_self)
    return;

  channame = (channel[0] == '#') ? channel + 1 : channel;
  snprintf(key, sizeof(key), "%schan.%s.admin.enabled",
      st->kv_prefix, channame);

  if(kv_get_uint(key) == 0)
    return;

  snprintf(key, sizeof(key), "%schan.%s.admin.key.enabled",
      st->kv_prefix, channame);

  if(kv_get_uint(key) == 0)
    return;

  snprintf(key, sizeof(key), "%schan.%s.admin.key.value",
      st->kv_prefix, channame);
  val = kv_get_str(key);

  if(val != NULL && val[0] != '\0')
  {
    irc_send_raw(st, "MODE %s +k %s", channel, val);
    clam(CLAM_INFO, "irc", "%s: restored channel key (removed by %s)",
        channel, p->nick);
  }
}

static void
irc_handle_nickinuse(irc_state_t *st, const irc_parsed_msg_t *p)
{
  const char *next = NULL;

  (void)p;
  st->nick_attempt++;

  if(st->nick_attempt == 1 && st->nick2[0] != '\0')
    next = st->nick2;
  else if(st->nick_attempt == 2 && st->nick3[0] != '\0')
    next = st->nick3;

  if(next != NULL)
  {
    strlcpy(st->cur_nick, next, IRC_NICK_SZ);
    clam(CLAM_WARN, "irc", "nick in use, trying '%s'", st->cur_nick);
    irc_send_raw(st, "NICK %s", st->cur_nick);
  }

  else
    clam(CLAM_WARN, "irc", "all configured nicks are in use");
}

static void
irc_handle_error(irc_state_t *st, const irc_parsed_msg_t *p)
{
  clam(CLAM_WARN, "irc", "server error: %s",
      p->has_trailing ? p->trailing : p->params);
  st->connected = false;
}

// Report a user's line to the identity layer: anything they do keeps
// their !identify login alive, and a QUIT — they left the network —
// ends it. A server's line carries no user@host and is not reported.
static void
irc_witness(irc_state_t *st, const irc_parsed_msg_t *p)
{
  char        botname[METHOD_NAME_SZ];
  bot_inst_t *bot;

  if(p->user[0] == '\0' || p->host[0] == '\0' || st->inst == NULL)
    return;

  irc_botname_from_inst(st->inst_name, botname, sizeof(botname));
  bot = bot_find(botname);

  if(bot == NULL)
    return;

  if(strcmp(p->command, "QUIT") == 0)
    bot_identity_gone(bot, st->inst, p->prefix);

  else
    bot_identity_seen(bot, st->inst, p->prefix);
}

// A message addressed to our own nick. Private scope is where a command
// carrying a secret is confined (`identify <user> <password>` is
// CMD_SCOPE_PRIVATE), and the raw log is written before anything knows
// which command a line holds — so the raw log withholds all of its text.
static bool
irc_line_is_private_to_us(const irc_state_t *st, const irc_parsed_msg_t *p)
{
  size_t tlen;

  if(strcmp(p->command, "PRIVMSG") != 0 && strcmp(p->command, "NOTICE") != 0)
    return(false);

  tlen = strcspn(p->params, " ");

  return(tlen > 0 && tlen == strnlen(st->cur_nick, IRC_NICK_SZ) &&
      strncasecmp(p->params, st->cur_nick, tlen) == 0);
}

static void
irc_handle_line(irc_state_t *st, const char *line)
{
  irc_parsed_msg_t p;
  size_t i;

  // A line the parser refused was not the line the server sent; the
  // parser has already said which field did not fit.
  if(irc_parse_line(line, &p) != SUCCESS)
  {
    clam(CLAM_DEBUG3, "irc", "<< %s", line);
    return;
  }

  if(irc_line_is_private_to_us(st, &p))
    clam(CLAM_DEBUG3, "irc", "<< :%s %s %s :<%zu bytes withheld>",
        p.prefix, p.command, p.params, strlen(p.trailing));

  else
    clam(CLAM_DEBUG3, "irc", "<< %s", line);

  irc_witness(st, &p);

  for(i = 0; irc_cmd_table[i].cmd != NULL; i++)
  {
    if(strcmp(p.command, irc_cmd_table[i].cmd) == 0)
    {
      irc_cmd_table[i].fn(st, &p);
      return;
    }
  }

  clam(CLAM_DEBUG2, "irc", "%s %s %s%s%s",
      p.command, p.params,
      p.has_trailing ? ":" : "",
      p.has_trailing ? p.trailing : "",
      "");
}

// Buffer processing

// Extract complete lines from the read buffer and dispatch them.
static void
irc_process_buffer(irc_state_t *st)
{
  char *start = st->buf;
  char *end;
  size_t remaining;

  // A single read can carry many lines, and handling one can take long
  // enough for the bot to be destroyed underneath us — every handler
  // reaches st->inst, which core has retired by then even though our
  // reference keeps it readable.
  while(!st->dead && (end = strstr(start, "\r\n")) != NULL)
  {
    *end = '\0';

    if(start[0] != '\0')
      irc_handle_line(st, start);

    start = end + 2;
  }

  // Shift remaining data to front of buffer.
  remaining = (size_t)(st->buf + st->buf_len - start);

  if(remaining > 0 && start != st->buf)
    memmove(st->buf, start, remaining);

  st->buf_len = remaining;

  if(st->buf_len >= IRC_BUF_SZ - 1)
  {
    clam(CLAM_WARN, "irc", "read buffer overflow, discarding %zu bytes",
        st->buf_len);
    st->buf_len = 0;
  }
}

// Socket event callback (invoked on epoll worker thread)

static void
irc_sock_cb(const sock_event_t *event, void *user_data)
{
  irc_state_t *st = user_data;

  // The reference the session holds keeps `st` alive and the one
  // irc_connect() took keeps `st->inst` readable, but a retired
  // instance holds no driver handle and answers every send with a
  // refusal. A dead driver therefore reports nothing and parses
  // nothing — there is no state left worth updating.
  if(st->dead)
    return;

  switch(event->type)
  {
    case SOCK_EVENT_CONNECTED:
      st->connected = true;
      method_set_state(st->inst, METHOD_RUNNING);
      irc_send_registration(st);
      break;

    case SOCK_EVENT_DATA:
    {
      // Append incoming data to the line assembly buffer.
      size_t avail = IRC_BUF_SZ - st->buf_len - 1;
      size_t copy = event->data_len;

      if(copy > avail)
        copy = avail;

      if(copy > 0)
      {
        memcpy(st->buf + st->buf_len, event->data, copy);
        st->buf_len += copy;
        st->buf[st->buf_len] = '\0';
      }

      irc_process_buffer(st);
      break;
    }

    case SOCK_EVENT_DISCONNECT:
      st->registered = false;
      st->connected = false;
      st->buf_len = 0;
      st->server_idx++;  // try next server on reconnect
      method_set_state(st->inst, METHOD_ENABLED);

      // Every roster went with the connection. Kept, it would name
      // whoever left while we were gone for as long as we stay in the
      // channel — a rejoin only adds — and the member lists answer
      // get_context() and !identify presence. Rejoin reads autojoin
      // from KV, not from this table, and its WHO refills it.
      irc_chan_clear_all(st);

      if(!pool_shutting_down() && !st->shutdown)
      {
        clam(CLAM_INFO, "irc",
            "reconnecting in %us", st->reconnect_delay);

        irc_arm_reconnect(st);
      }

      break;

    case SOCK_EVENT_ERROR:
      clam(CLAM_WARN, "irc", "socket error: %s",
          event->err ? strerror(event->err) : "unknown");

      st->registered = false;
      st->connected = false;
      st->buf_len = 0;
      st->server_idx++;  // try next server on reconnect
      method_set_state(st->inst, METHOD_ENABLED);

      // As on DISCONNECT: the rosters went with the connection.
      irc_chan_clear_all(st);

      if(!pool_shutting_down() && !st->shutdown)
      {
        clam(CLAM_INFO, "irc",
            "reconnecting in %us", st->reconnect_delay);

        irc_arm_reconnect(st);
      }

      break;
  }
}

// Connection and reconnection

// Attempt to connect to the IRC server via the core socket service.
static void
irc_attempt_connect(irc_state_t *st)
{
  sock_session_t *s;

  if(pool_shutting_down() || st->shutdown || st->dead)
    return;

  // Operator status is per-connection: the new session starts without it
  // until this server answers OPER with a 381 of its own.
  __atomic_store_n(&st->is_oper, false, __ATOMIC_RELAXED);

  // Reload config (may have changed since last attempt).
  if(irc_load_config(st) != SUCCESS)
  {
    clam(CLAM_WARN, "irc",
        "configuration incomplete, retrying in %us", st->reconnect_delay);
    irc_arm_reconnect(st);
    return;
  }

  // Create session if needed (first connect or after destroy).
  s = irc_session_open(st);

  if(s == NULL)
  {
    clam(CLAM_WARN, "irc", "failed to create socket session");
    irc_arm_reconnect(st);
    return;
  }

  // Enable TLS if the network server requires it.
  if(st->tls)
    sock_set_tls(s, st->tls_verify);

  // Initiate async connect (DNS + TCP).
  if(sock_connect(s, st->host, st->port, NULL) != SUCCESS)
  {
    clam(CLAM_WARN, "irc", "sock_connect failed, retrying in %us",
        st->reconnect_delay);
    sock_release(s);
    irc_arm_reconnect(st);
    return;
  }

  sock_release(s);
  clam(CLAM_DEBUG, "irc", "connecting to %s:%u", st->host, st->port);
}

// Deferred task callback for reconnection.
static void
irc_reconnect_task(task_t *t)
{
  irc_state_t    *st = t->data;
  sock_session_t *old;

  // Clear the pending-task handle so irc_disconnect does not try to
  // cancel a task that is already firing — and so the next backoff can
  // arm, since irc_arm_reconnect refuses while one is outstanding.
  // Clearing `reconnect_arming` too covers firing before the arming
  // thread has stored our handle: it would otherwise store a handle
  // that has already run, and nothing would ever arm again.
  pthread_mutex_lock(&st->sess_lock);
  st->reconnect_task   = TASK_HANDLE_NONE;
  st->reconnect_arming = false;
  pthread_mutex_unlock(&st->sess_lock);

  // Another path (explicit stop, destroy, shutdown) may have disabled
  // us between scheduling and firing. Bail before touching the session.
  if(st->dead || st->shutdown || pool_shutting_down())
  {
    t->state = TASK_ENDED;
    irc_state_release(st);
    return;
  }

  // Destroy stale session before reconnecting.
  old = irc_session_take(st);

  if(old != NULL)
    sock_destroy(old);

  irc_attempt_connect(st);
  t->state = TASK_ENDED;

  irc_state_release(st);
}

// Method driver callbacks

static void *
irc_create(const char *inst_name)
{
  irc_state_t *st = mem_alloc("irc", "state", sizeof(*st));
  char botname[BOT_NAME_SZ] = {0};

  memset(st, 0, sizeof(*st));

  strlcpy(st->inst_name, inst_name, sizeof(st->inst_name));

  // Convention: inst_name = "{botname}_irc" (set by admin_cmd_bot_bind).
  irc_botname_from_inst(inst_name, botname, sizeof(botname));

  snprintf(st->kv_prefix, sizeof(st->kv_prefix),
      "bot.%s.irc.", botname);

  st->reconnect_delay = 30;
  st->refs            = 1;   // the method instance's, given back by destroy()

  pthread_mutex_init(&st->chan_mutex, NULL);
  pthread_mutex_init(&st->sess_lock, NULL);
  return(st);
}

// Give up the method instance's claim on the driver state. Runs from a
// teardown the callback it would wait for can be blocked behind — see
// the lifetime note on irc_state_t — so it hands back every reference
// this side owns and returns immediately. Anything still in flight
// frees the state itself.
static void
irc_destroy(void *handle)
{
  irc_state_t    *st = handle;
  sock_session_t *s;

  irc_mark_dead(st);
  s = irc_session_take(st);
  irc_cancel_reconnect(st);

  if(s != NULL)
    sock_destroy(s);

  irc_state_release(st);
}

// Gracefully disconnect from the IRC server. Sends a QUIT message
// when registration was complete, tears down any socket (even
// half-open sessions mid-handshake to avoid leaked fds that remain
// visible to the peer), and neutralises any pending reconnect task
// so it does not fire after the method has been stopped.
static void
irc_disconnect(void *handle, const char *reason)
{
  irc_state_t    *st = handle;
  sock_session_t *s;

  st->shutdown = true;
  __atomic_store_n(&st->is_oper, false, __ATOMIC_RELAXED);

  // method_unregister() is the only caller of a driver's disconnect(),
  // and it calls destroy() five lines later — so this instance is
  // finished, and saying so here is what keeps the sock_close() below
  // from running irc_sock_cb on THIS thread while the epoll worker is
  // running it on its own (measured, TSan 2026-08-15: two concurrent
  // DISCONNECT deliveries writing st->registered/connected/buf_len).
  // It also stops this side reaching st->inst well before the last
  // reference to it goes, rather than in the instant after destroy().
  irc_mark_dead(st);

  // Cancel any pending deferred reconnect so the scheduler drops it
  // before the delay expires. Without this, a stop/start cycle during
  // the reconnect backoff could fire a spurious second connection
  // (previously observed on Libera as a stale pacmanpundit_ nick).
  irc_cancel_reconnect(st);

  irc_chan_clear_all(st);

  // Always close an existing session, connected or not. A half-open
  // session whose fd we leak here remains visible to the peer and
  // only clears on ping-timeout (several minutes on Libera).
  s = irc_session_ref(st);

  if(s != NULL)
  {
    // The last thing a channel sees of this bot. `reason` carries the
    // operator's words when /quit supplied any and is empty otherwise;
    // it reaches the wire verbatim because it was already stripped of
    // the CR and LF that would end the QUIT early and forge a command
    // after it (sig_reason_sanitize).
    if(st->connected)
      irc_send_raw(st, "QUIT :%s",
          reason[0] != '\0' ? reason : "shutting down");

    sock_close(s);
    sock_release(s);
  }
}

static bool
irc_send(void *handle, const char *target, const char *text)
{
  irc_state_t *st = handle;

  if(!st->connected || !st->registered)
    return(FAIL);

  return(irc_send_privmsg(st, target, text));
}

// Send a CTCP ACTION (the on-the-wire form of /me) to the given target.
// The text is wrapped in CTCP \x01 markers inside a normal PRIVMSG.
static bool
irc_send_emote(void *handle, const char *target, const char *text)
{
  irc_state_t *st = handle;
  char buf[IRC_LINE_SZ];
  int n;

  if(!st->connected || !st->registered)
    return(FAIL);

  // Keep within IRC's 512-byte wire limit; the 9-byte overhead for
  // "ACTION " + two \x01 is small, so split on spaces if needed.
  n = snprintf(buf, sizeof(buf), "\001ACTION %s\001", text);
  if(n < 0) return(FAIL);

  return(irc_send_privmsg(st, target, buf));
}

// Answer with the sender's live user@host. The identity layer builds
// "<nick>!<ctx>" from this and matches it against MFA patterns, so a
// stale answer here authenticates the wrong person — hence the member
// lists, refreshed by JOIN/WHO/PRIVMSG and torn down by PART/QUIT/KICK,
// rather than a cache with a life of its own.
static bool
irc_get_context(void *handle, const char *sender,
    char *ctx, size_t ctx_sz)
{
  irc_state_t *st = handle;

  return(irc_user_userhost(st, sender, ctx, ctx_sz));
}

// An !identify login binds to the user@host of "nick!user@host", so a
// nick change keeps it. A prefix without both halves is a server's,
// and no login binds to one.
static bool
irc_identity_key(const char *metadata, char *key, size_t key_sz)
{
  const char *bang = strchr(metadata, '!');

  if(bang == NULL || bang[1] == '\0' || strchr(bang + 1, '@') == NULL)
    return(FAIL);

  return(strlcpy(key, bang + 1, key_sz) < key_sz ? SUCCESS : FAIL);
}

static bool
irc_identity_present(void *handle, const char *key)
{
  irc_state_t *st = handle;

  return(irc_userhost_present(st, key));
}

// List members of an IRC channel, invoking cb for each nick.
//
// The nicks are snapshotted under chan_mutex and the callback runs
// after it is dropped, because the natural thing to do with a member
// is ask the driver about them — `!id` in a channel calls straight
// back into get_context() for every nick it is handed. Holding the
// lock across the callback would deadlock on the first one.
static void
irc_list_channel(void *handle, const char *channel,
    method_chan_member_cb_t cb, void *data)
{
  irc_state_t   *st = handle;
  irc_channel_t *ch;
  char         (*nicks)[IRC_NICK_SZ];
  uint32_t       count = 0;
  uint32_t       i;

  pthread_mutex_lock(&st->chan_mutex);

  ch = irc_chan_find(st, channel);

  if(ch == NULL || ch->member_count == 0)
  {
    pthread_mutex_unlock(&st->chan_mutex);
    return;
  }

  nicks = mem_alloc("irc", "member_snapshot",
      (size_t)ch->member_count * sizeof(*nicks));

  for(const irc_member_t *m = ch->members;
      m != NULL && count < ch->member_count; m = m->next)
    snprintf(nicks[count++], IRC_NICK_SZ, "%s", m->nick);

  pthread_mutex_unlock(&st->chan_mutex);

  for(i = 0; i < count; i++)
    cb(nicks[i], data);

  mem_free(nicks);
}

// List channels the bot is currently joined to. Entries are added on
// JOIN and removed on PART/KICK/QUIT/disconnect, so the list reflects
// live membership — not the autojoin KV configuration. Callback runs
// with chan_mutex held; it must not acquire additional IRC locks or
// call back into the IRC driver.
static void
irc_list_joined_channels(void *handle,
    method_joined_channel_cb_t cb, void *data)
{
  irc_state_t *st = handle;

  pthread_mutex_lock(&st->chan_mutex);

  for(irc_channel_t *ch = st->channels; ch != NULL; ch = ch->next)
    cb(ch->name, data);

  pthread_mutex_unlock(&st->chan_mutex);
}

// Get the bot's current IRC nickname.
static bool
irc_get_self(void *handle, char *buf, size_t buf_sz)
{
  irc_state_t *st = handle;

  if(st->cur_nick[0] == '\0')
    return(FAIL);

  strlcpy(buf, st->cur_nick, buf_sz);
  return(SUCCESS);
}

// Participant removal (KICK / KILL)

// Fold `reason` into a form safe for a line-oriented protocol: CR and LF
// are dropped outright, the result is truncated, and an empty reason
// becomes a neutral placeholder so the trailing parameter is never bare.
// Reasons originate in caller-side flavor text; none of it is trusted to
// respect a wire boundary.
static void
irc_eject_reason(char *out, size_t out_sz, const char *reason)
{
  size_t n = 0;

  if(reason == NULL)
    reason = "";

  for(const char *p = reason; *p != '\0' && n < out_sz - 1; p++)
  {
    if(*p == '\r' || *p == '\n')
      continue;

    out[n++] = *p;
  }

  out[n] = '\0';

  if(n == 0)
    snprintf(out, out_sz, "ejected");
}

// Report the harshest removal available against `target` right now,
// without touching the wire. Operator status outranks channel ops: a
// KILL removes the target from the network, a KICK only from the room.
static method_eject_t
irc_eject_probe(void *handle, const char *channel, const char *target)
{
  irc_state_t *st = handle;
  irc_channel_t *ch;
  bool present;
  bool have_ops;

  if(st == NULL || !st->connected || channel == NULL || target == NULL)
    return(METHOD_EJECT_NONE);

  pthread_mutex_lock(&st->chan_mutex);

  ch       = irc_chan_find(st, channel);
  present  = (ch != NULL && irc_member_find(ch, target) != NULL);
  have_ops = (ch != NULL && ch->have_ops);

  pthread_mutex_unlock(&st->chan_mutex);

  if(!present)
    return(METHOD_EJECT_NONE);

  if(__atomic_load_n(&st->is_oper, __ATOMIC_RELAXED))
    return(METHOD_EJECT_SERVER);

  if(have_ops)
    return(METHOD_EJECT_ROOM);

  return(METHOD_EJECT_NONE);
}

// Remove `target` from `channel`. `force` is clamped to what the driver
// can actually do at this instant, so a caller racing a deop or a PART
// degrades to a weaker removal — or none — instead of emitting a command
// the server would reject.
static bool
irc_eject(void *handle, const char *channel, const char *target,
    method_eject_t force, const char *reason)
{
  irc_state_t *st = handle;
  method_eject_t avail;
  char why[IRC_EJECT_REASON_SZ];

  if(st == NULL || channel == NULL || target == NULL)
    return(FAIL);

  avail = irc_eject_probe(handle, channel, target);

  if(force > avail)
    force = avail;

  if(force == METHOD_EJECT_NONE)
    return(FAIL);

  irc_eject_reason(why, sizeof(why), reason);

  if(force == METHOD_EJECT_SERVER)
    return(irc_send_raw(st, "KILL %s :%s", target, why));

  return(irc_send_raw(st, "KICK %s %s :%s", channel, target, why));
}

// IRC network/server configuration management

bool
irc_valid_name(const char *name)
{
  if(name == NULL || name[0] == '\0')
    return(false);

  for(const char *p = name; *p != '\0'; p++)
    if(!isalnum((unsigned char)*p) && *p != '-' && *p != '_')
      return(false);

  return(true);
}

void
irc_address_to_key(const char *address, char *out, size_t out_sz)
{
  size_t i;

  for(i = 0; address[i] != '\0' && i < out_sz - 1; i++)
  {
    if(address[i] == '.' || address[i] == ':')
      out[i] = '-';
    else
      out[i] = address[i];
  }

  out[i] = '\0';
}

bool
irc_extract_segment(const char *key, uint32_t segment,
    char *out, size_t out_sz)
{
  const char *p = key;
  uint32_t seg = 0;
  const char *end;
  size_t len;

  while(seg < segment)
  {
    p = strchr(p, '.');

    if(p == NULL)
      return(FAIL);

    p++;
    seg++;
  }

  end = strchr(p, '.');
  len = end ? (size_t)(end - p) : strlen(p);

  if(len == 0 || len >= out_sz)
    return(FAIL);

  memcpy(out, p, len);
  out[len] = '\0';
  return(SUCCESS);
}

// Restore dynamic irc.net.* KV entries from the database on init.
// Called during plugin init, before kv_load() runs globally.
void
irc_init_networks(void)
{
  db_result_t *r = db_result_alloc();
  uint32_t restored = 0;

  if(db_query("SELECT key, type, value FROM kv "
               "WHERE key LIKE 'irc.net.%'", r) != SUCCESS)
  {
    // Indistinguishable from "no networks are defined" unless it says
    // so, and every network definition is missing for the whole run.
    clam(CLAM_WARN, "irc", "network restore failed: %s",
        r->error[0] != '\0' ? r->error : "(no driver error)");
    db_result_free(r);
    return;
  }

  for(uint32_t i = 0; i < r->rows; i++)
  {
    const char *db_key  = db_result_get(r, i, 0);
    const char *db_type = db_result_get(r, i, 1);
    const char *db_val  = db_result_get(r, i, 2);
    kv_type_t type;

    if(db_key == NULL || db_type == NULL || db_val == NULL)
      continue;

    type = (kv_type_t)atoi(db_type);

    if(kv_register(db_key, type, db_val, NULL, NULL, NULL) == SUCCESS)
      restored++;
  }

  db_result_free(r);

  if(restored > 0)
    clam(CLAM_INFO, "irc",
        "restored %u network configuration entries", restored);
}

// Re-declare the per-channel KV group for every channel the database
// remembers. It has to happen in init(): the only other thing that
// materializes these keys is core's kv_claim_orphans(), which runs
// *after* bot_restore() — so a bot whose RPL_WELCOME beats that call
// walks an empty channel list and joins nothing, silently.
//
// Registering the group rather than the raw rows is also what survives a
// plugin reload: core reclaims every Class-A KV entry at unload, and
// nothing else re-declares these.
void
irc_init_channels(void)
{
  db_result_t *r = db_result_alloc();
  uint32_t     restored = 0;

  // Keys are "bot.<botname>.irc.chan.<channel>.<property>", so the two
  // segments the group needs are 2 and 5.
  //
  // ⚠ Only a channel with an AUTOJOIN row is a configured one. Other
  // plugins park per-channel knobs under the same prefix and register them
  // lazily on the first line heard there (urlgrabber.*, image_vision.*),
  // so a channel the bot was merely `irc join`ed to for one test left rows
  // behind. Matching any row restored the whole group for it, the group
  // persisted autojoin=true, and the transient join became permanent —
  // board #109: botman autojoined 77 channels and hit the server's 405.
  if(db_query("SELECT DISTINCT split_part(key, '.', 2) AS bot, "
      "split_part(key, '.', 5) AS chan FROM kv "
      "WHERE key LIKE 'bot.%.irc.chan.%.autojoin'", r) != SUCCESS)
  {
    // Indistinguishable from "no channels are configured" unless it says
    // so, and every bot then autojoins nothing for the whole run.
    clam(CLAM_WARN, "irc", "channel restore failed: %s",
        r->error[0] != '\0' ? r->error : "(no driver error)");
    db_result_free(r);
    return;
  }

  for(uint32_t i = 0; i < r->rows; i++)
  {
    const char *botname = db_result_get(r, i, 0);
    const char *channel = db_result_get(r, i, 1);

    if(botname == NULL || botname[0] == '\0' ||
        channel == NULL || channel[0] == '\0')
      continue;

    if(plugin_kv_group_register(&irc_kv_groups[0], botname, channel) > 0)
      restored++;
  }

  db_result_free(r);

  if(restored > 0)
    clam(CLAM_INFO, "irc", "restored %u channel configurations", restored);
}

// Collect unique server names within a network. Shared between
// irc_resolve_server() and irc_commands.c listing functions.
void
irc_srv_list_cb(const char *key, kv_type_t type,
    const char *val, void *data)
{
  irc_srv_list_t *list = data;
  char name[IRC_SRV_NAME_SZ];

  (void)type;
  (void)val;

  // Key format: irc.net.<NETWORK>.<SERVER>.<PROPERTY>
  // Server is segment 3.
  if(irc_extract_segment(key, 3, name, sizeof(name)) != SUCCESS)
    return;

  // Deduplicate.
  for(uint32_t i = 0; i < list->count; i++)
    if(strcmp(list->names[i], name) == 0)
      return;

  if(list->count < IRC_MAX_SRVS)
  {
    snprintf(list->names[list->count], IRC_SRV_NAME_SZ, "%s", name);
    list->count++;
  }
}

// Driver struct

// Initiate an IRC connection. Resolves the method instance back-pointer
// and begins the async connect sequence (config load, DNS, TCP).
// returns: SUCCESS or FAIL (instance not found)
static bool
irc_connect(void *handle)
{
  irc_state_t *st = handle;

  // Resolve the back-pointer to the method instance. It is a held
  // reference, given back in irc_state_release(); a re-entered
  // connect() must not take a second one.
  if(st->inst == NULL)
    st->inst = method_find(st->inst_name);

  if(st->inst == NULL)
  {
    clam(CLAM_WARN, "irc", "connect: method instance '%s' not found",
        st->inst_name);
    return(FAIL);
  }

  irc_attempt_connect(st);
  return(SUCCESS);
}

// KV callbacks

// When the primary nick is set, auto-populate nick2 (nick_) and nick3
// (nick__) so the bot always has alternate nicknames available.
void
irc_nick_kv_cb(const char *key, void *data)
{
  const char *nick;
  char key2[KV_KEY_SZ];
  char key3[KV_KEY_SZ];
  char val2[IRC_NICK_SZ];
  char val3[IRC_NICK_SZ];

  (void)data;

  nick = kv_get_str(key);

  if(nick == NULL || nick[0] == '\0')
    return;

  // key is "bot.<botname>.irc.nick" — derive nick2/nick3 by appending
  // "2" and "3" to the key, and "_" / "__" to the nick value.
  snprintf(key2, sizeof(key2), "%s2", key);
  snprintf(key3, sizeof(key3), "%s3", key);

  snprintf(val2, sizeof(val2), "%s_", nick);
  snprintf(val3, sizeof(val3), "%s__", nick);

  kv_set_str(key2, val2);
  kv_set_str(key3, val3);
}

// Plugin lifecycle callbacks

static bool
irc_init(void)
{
  // KV schema auto-registered by plugin loader.

  // Restore the dynamic irc.net.* and bot.*.irc.chan.* entries from the
  // DB so kv_load() can populate them. Must happen before kv_load(),
  // which runs once every plugin has init'd.
  irc_init_networks();
  irc_init_channels();

  // Register all /irc and /show irc operator commands.
  irc_register_commands();

  return(SUCCESS);
}

static bool
irc_start(void)
{
  // The IRC driver is made available through the plugin descriptor's
  // ext field. Method instances are created on demand by bot_start()
  // when a bot binds to IRC. Identity scoring is now done generically
  // by the chat plugin against the quad-tuple fields we populate on
  // each delivered method_msg_t — no cross-plugin registration here.
  clam(CLAM_INFO, "irc", "method plugin started (driver available)");
  return(SUCCESS);
}

// PLIFE-5 Class-B audit: count method instances still holding our
// vtable. Runs under method_mutex — count and nothing else.
static void
irc_count_bound_cb(const char *subject, const char *field, const void *ptr,
    void *data)
{
  uint32_t *n = data;

  (void)subject;

  if(strcmp(field, "driver") == 0 && ptr == (const void *)&irc_driver)
    (*n)++;
}

static bool
irc_stop(void)
{
  uint32_t bound = 0;

  // Per-instance disconnect is handled by the driver disconnect
  // callback when bot_stop() or bot_destroy() is called — and that is
  // also what cancels a pending reconnect task. So a surviving instance
  // means both a vtable pointer into our .text and, possibly, a
  // deferred task still armed. Core's bot-binding guard does not cover
  // us: irc_driver is a method_driver_t, not a bot_driver_t.
  method_audit_iterate(irc_count_bound_cb, &bound);

  if(bound > 0)
  {
    clam(CLAM_WARN, "irc",
        "stop refused: %u method instance(s) still bound to the irc "
        "driver; stop and destroy the bot first", bound);
    return(FAIL);
  }

  return(SUCCESS);
}

// Tear down the IRC plugin. Both command subtrees go in one call each --
// cmd_unregister_path() frees depth-first, so no parent is ever left
// holding a freed child.
static void
irc_deinit(void)
{
  // Per-instance cleanup is handled by the driver destroy callback
  // when method_unregister() is called from bot_stop()/bot_destroy().

  // /irc and everything under it: network|server|channel and their
  // add/del/list leaves, plus join, part and irc-schema.
  cmd_unregister_path("irc");

  // The /show irc subtree. Its root is registered under the internal
  // name "show-irc" (abbrev "irc") to avoid colliding with root /irc.
  cmd_unregister_path("show/show-irc");
}

// KV schema and plugin descriptor

// No plugin-level KV schema. IRC network definitions
// (plugin.irc.network.<name>.server.<N>.host, etc.) are dynamic and
// created at runtime via direct KV manipulation.

const plugin_desc_t bm_plugin_desc = {
  .api_version     = PLUGIN_API_VERSION,
  .name            = "irc",
  .version         = "1.0",
  .type            = PLUGIN_METHOD,
  .kind            = "irc",
  .provides        = { { .name = "method_irc" } },
  .provides_count  = 1,
  .requires_count  = 0,
  .kv_schema            = NULL,
  .kv_schema_count      = 0,
  .kv_inst_schema       = irc_inst_kv_schema,
  .kv_inst_schema_count = sizeof(irc_inst_kv_schema) / sizeof(irc_inst_kv_schema[0]),
  .init            = irc_init,
  .start           = irc_start,
  .stop            = irc_stop,
  .deinit          = irc_deinit,
  .ext             = &irc_driver,
  .kv_groups       = irc_kv_groups,
  .kv_groups_count = IRC_KV_GROUPS_COUNT,
};
