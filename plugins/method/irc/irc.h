#ifndef BM_IRC_H
#define BM_IRC_H

#include "common.h"
#include "kv.h"
#include "method.h"
#include "sock.h"
#include "task.h"

#define IRC_BUF_SZ      4096
#define IRC_LINE_SZ     512

// Ceiling on the line this driver actually emits, before its CRLF — the
// budget irc_send_privmsg splits against.
//
// Not 510. The RFC's 512 counts the prefix the SERVER prepends,
// ":nick!user@host ", which we do not know when we format the line and
// which moves with the nick, the ident and whatever the host is cloaked
// to. Budgeting only for our own bytes was measured wrong on 2026-08-25:
// a locally-correct 509-byte PRIVMSG reached other clients at 557, and
// ngIRCd cut it to 510 with a "[CUT]" marker where the tail had been.
//
// Computing the difference exactly is the wrong fix — the prefix varies
// per connection, and clients and servers in the wild are not uniformly
// strict about the limit anyway (operator ruling, 2026-08-25). 400 leaves
// ~110 bytes of headroom, against the 48 this network actually prepends
// — a margin, deliberately, not a proof: a long enough nick and an
// uncloaked host can still outgrow any fixed number, and the point of a
// round one is that it does not pretend otherwise.
#define IRC_PRIVMSG_LINE_BUDGET 400
#define IRC_NICK_SZ     32
#define IRC_HOST_SZ     256

// "user@host" — the two halves of a prefix that survive a nick change,
// and the only thing an MFA pattern is matched against beyond the nick.
#define IRC_USERHOST_SZ (IRC_NICK_SZ + IRC_HOST_SZ + 2)

// "nick!user@host" — an MFA pattern rebuilt from the parsed parts.
#define IRC_MFA_SZ      (IRC_NICK_SZ + IRC_USERHOST_SZ + 1)

// The *received* prefix, sized from the three fields it feeds so that
// nothing a peer can legally send is shortened on the way in: the parsed
// host reaches bot_identity_resolve() and namespace_mfa_match(), and a
// silently rewritten one is an authority decision made on bytes nobody
// sent. A prefix that overflows even this is refused, not clamped.
#define IRC_PREFIX_SZ   IRC_MFA_SZ

// Sanitised KICK/KILL reason. Short enough that the command envelope
// (verb, channel, target) always fits inside IRC_LINE_SZ.
#define IRC_EJECT_REASON_SZ 200

// IRC network/server configuration name limits.
//
// A server is named in configuration by its address with dots and colons
// dashed out, and that name is a KV key *segment* rather than a hostname:
// the whole composed key has to fit KV_KEY_SZ, or it addresses a
// different, shorter row (include/kv.h). So this bounds the segment, the
// static assert below proves the longest key made from it fits, and the
// `host` argument validators bound the address to match — an address too
// long to key is refused at the boundary instead of collapsing onto
// another server's row.
#define IRC_NET_NAME_SZ 32
#define IRC_SRV_NAME_SZ 128

// KV key prefix for IRC network configuration.
// Full key format: irc.net.<NETWORK>.<SERVER>.<PROPERTY>
// Properties: address, port, priority, tls, tls_verify
#define IRC_NET_PREFIX  "irc.net."

// Longest of them, and the one to re-check when a property is added:
// prefix + network + '.' + server + ".no_output_queueing".
_Static_assert((sizeof(IRC_NET_PREFIX) - 1) + (IRC_NET_NAME_SZ - 1) + 1
    + (IRC_SRV_NAME_SZ - 1) + (sizeof(".no_output_queueing") - 1) + 1
    <= KV_KEY_SZ,
    "irc.net.<network>.<server>.<property> must fit a KV key");

// Maximum networks, servers, and channels for listing.
#define IRC_MAX_NETS    64
#define IRC_MAX_SRVS    64
#define IRC_MAX_CHANS   64

// Channel name size (without # prefix) for KV key segments.
#define IRC_CHAN_SZ     64
#define IRC_CHAN_MAX_MEMBERS 512

// "bot." + a BOT_NAME_SZ name + ".irc." never reaches 80, and saying so is
// what lets the compiler prove every derived key fits KV_KEY_SZ — including
// the per-channel admin keys, which append a second IRC_CHAN_SZ segment.
// Same reasoning, same number, as the reachy driver's REACHY_KV_PREFIX_SZ.
#define IRC_KV_PREFIX_SZ 80

// The same idea one segment deeper: "bot.<name>.irc.chan.<channel>." is
// the root of every per-channel setting, and its longest leaf is
// ".admin.kick_unident_delay".
#define IRC_KV_CHAN_PREFIX_SZ 144

// Member mode flags (tracked from NAMES prefixes and MODE changes).
#define IRC_MFLAG_OP     0x01  // @ — channel operator
#define IRC_MFLAG_VOICE  0x02  // + — voiced
#define IRC_MFLAG_HALFOP 0x04  // % — half-operator
#define IRC_MFLAG_OWNER  0x08  // ~ — channel owner
#define IRC_MFLAG_ADMIN  0x10  // & — channel admin (protected)

// Parsed IRC protocol message.
typedef struct
{
  char prefix[IRC_PREFIX_SZ];       // full prefix string
  char nick[IRC_NICK_SZ];          // extracted nick from prefix
  char user[IRC_NICK_SZ];          // extracted user from prefix
  char host[IRC_HOST_SZ];          // extracted host from prefix
  char command[32];                 // PRIVMSG, PING, 001, etc.
  char params[IRC_LINE_SZ];        // middle parameters
  char trailing[IRC_LINE_SZ];      // text after final ':'
  bool has_trailing;
} irc_parsed_msg_t;

// Per-channel member tracking.
//
// `userhost` is the member's live "user@host", refreshed in place by
// every JOIN, WHO reply and line they speak, and carried across a NICK
// because the rename edits this same node. It is empty only in the
// window between a NAMES reply (nicks only) and the WHO that follows
// it, where "we do not know yet" is the honest answer.
typedef struct irc_member
{
  char                nick[IRC_NICK_SZ];
  char                userhost[IRC_USERHOST_SZ];
  uint8_t             mode_flags;     // IRC_MFLAG_* bitmask
  struct irc_member  *next;
} irc_member_t;

typedef struct irc_channel
{
  char                 name[IRC_CHAN_SZ + 1]; // includes '#' prefix
  irc_member_t        *members;
  uint32_t             member_count;
  bool                 have_ops;      // true when bot has +o on this channel
  char                 topic[IRC_LINE_SZ]; // current topic (from 332/TOPIC)
  struct irc_channel  *next;
} irc_channel_t;

// IRC method instance state (opaque handle).
typedef struct
{
  // Instance identity.
  char              inst_name[METHOD_NAME_SZ];
  char              kv_prefix[IRC_KV_PREFIX_SZ]; // "bot.<botname>.irc."
  method_inst_t    *inst;           // set by connect(), not create()

  // Lifetime. irc_destroy() runs on a thread the epoll worker's
  // callback can be waiting on, so it must never wait for that callback
  // to drain. Instead the state is reference counted — one for the
  // method instance, one for the socket session (given back by its done
  // hook), one per armed reconnect task — and `dead` tells a callback
  // that arrives anyway to touch nothing. `inst` is core's, and the
  // reference connect() took keeps it alive for exactly as long as this
  // state is; `dead` still gates it, because a retired instance has no
  // driver handle left to act on.
  uint32_t          refs;
  _Atomic bool      dead;

  // Guards `session` and `reconnect_task` — the two handles that outlive
  // the thread that set them. Held for pointer swaps only, never across
  // a socket callback or a connect.
  pthread_mutex_t   sess_lock;

  // Socket session (core socket service).
  sock_session_t   *session;

  // Connection state.
  bool              registered;     // true after RPL_WELCOME (001)
  bool              connected;      // true while socket is open
  bool              shutdown;       // signal to stop reconnecting

  // True once the server answers OPER with RPL_YOUREOPER (381). Written
  // on the socket-reader thread, read from command worker threads —
  // written at most once per connection, so relaxed atomics suffice and
  // no mutex is warranted. Never survives a reconnect.
  bool              is_oper;

  // Read buffer for partial line assembly.
  char              buf[IRC_BUF_SZ];
  size_t            buf_len;

  // Configuration snapshot (read from KV at each connect attempt).
  char              network[IRC_NET_NAME_SZ]; // plugin.irc.network.<name>
  char              host[IRC_HOST_SZ];        // resolved from network
  uint16_t          port;                     // resolved from network
  uint8_t           tls;                      // resolved from network
  uint8_t           tls_verify;               // resolved from network

  // Per-server operator credentials (irc.net.<net>.<srv>.operator_*).
  // When both are set the bot sends OPER at registration to become an
  // IRC operator on the connecting server.
  char              operator_name[KV_STR_SZ];
  char              operator_pass[KV_STR_SZ];

  // Per-server flag: skip internal output queueing when the server
  // relaxes flood limits for the bot
  // (irc.net.<net>.<srv>.no_output_queueing).
  bool              no_output_queueing;

  char              nick[IRC_NICK_SZ];        // preferred nick
  char              nick2[IRC_NICK_SZ];       // first fallback
  char              nick3[IRC_NICK_SZ];       // second fallback
  char              cur_nick[IRC_NICK_SZ];    // current nick (may differ after 433)
  uint8_t           nick_attempt;             // 0=nick, 1=nick2, 2=nick3
  char              user[IRC_NICK_SZ];
  char              realname[KV_STR_SZ];
  char              pass[KV_STR_SZ];          // resolved from network
  uint32_t          reconnect_delay;          // resolved from network
  uint32_t          server_idx;               // current server index in network

  // Pending reconnect task. Set when task_add_deferred schedules a
  // reconnect; cleared by the task itself when it fires, and
  // cancelled by irc_disconnect so the task doesn't fire after the
  // method has been stopped.
  //
  // `reconnect_arming` reserves that slot while irc_arm_reconnect() is
  // submitting with sess_lock released — task_add_deferred() logs, and
  // clam() reaches back into sess_lock through a bot:irc: destination.
  // Anyone who clears it is refusing the backoff being submitted.
  task_handle_t     reconnect_task;
  bool              reconnect_arming;

  // Channel member tracking. Also backs get_context(): a member's
  // `userhost` is the authoritative nick -> user@host mapping, so
  // there is no second cache to fall out of step with this one.
  irc_channel_t    *channels;
  pthread_mutex_t   chan_mutex;
} irc_state_t;

#ifdef IRC_INTERNAL

#include "bot.h"
#include "clam.h"
#include "cmd.h"
#include "db.h"
#include "alloc.h"
#include "plugin.h"
#include "pool.h"
#include "task.h"
#include "version.h"

#include <ctype.h>
#include <stdarg.h>
#include "validate.h"
#include "irc_identity.h"

// Server name collection (shared by resolve and listing).
typedef struct
{
  char     names[IRC_MAX_SRVS][IRC_SRV_NAME_SZ];
  uint32_t count;
} irc_srv_list_t;

// Shared helper functions (defined in irc.c, used by irc_commands.c).
bool irc_extract_segment(const char *key, uint32_t segment,
    char *out, size_t out_sz);
void irc_srv_list_cb(const char *key, kv_type_t type,
    const char *val, void *data);
void irc_chan_collect_cb(const char *key, kv_type_t type,
    const char *val, void *data);
void irc_init_networks(void);
void irc_init_channels(void);

// A referenced socket session, or NULL when there is none. The caller
// must sock_release() it — that reference is the whole reason a send
// from a command thread cannot race the owner destroying the bot.
sock_session_t *irc_session_ref(irc_state_t *st);

bool irc_send_raw(irc_state_t *st, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
void irc_register_commands(void);

// Line parsing (irc_parse.c); the formatters below are irc_protocol.c.
// Both refuse rather than shorten anything an identity is resolved
// from: FAIL means the prefix, or the nick/user/host of a user prefix,
// did not fit, and the line is not the one the peer sent. A server-name
// prefix, over-long params and over-long trailing text are truncated
// and logged instead — they carry a message, not an identity.
bool irc_parse_prefix(const char *prefix, char *nick, char *user, char *host);
bool irc_parse_line(const char *line, irc_parsed_msg_t *out);
bool irc_send_privmsg(irc_state_t *st, const char *target, const char *text);
void irc_send_registration(irc_state_t *st);
void irc_expand_vars(const char *tmpl, char *out, size_t out_sz,
    const irc_state_t *st, const char *channel);

// Server entry for sorting by priority during resolution.
typedef struct
{
  char     name[IRC_SRV_NAME_SZ];
  uint16_t priority;
} irc_srv_entry_t;

// Callback data for channel discovery via kv_iterate_prefix().
typedef struct
{
  char     names[IRC_MAX_CHANS][IRC_CHAN_SZ];
  uint32_t count;
  size_t   prefix_len;  // length of "bot.<name>.irc.chan."
} irc_chan_collect_t;

// Callback data for collecting unique network names.
typedef struct
{
  char     names[IRC_MAX_NETS][IRC_NET_NAME_SZ];
  uint32_t count;
} irc_net_list_t;

void irc_nick_kv_cb(const char *key, void *data);

// Instance-level KV schema: bare suffixes cloned into
// "bot.<botname>.irc.<suffix>" when a bot binds to IRC.
static const plugin_kv_entry_t irc_inst_kv_schema[] = {
  { "network",   KV_STR,    "",           "IRC network name to connect to",  NULL },
  { "nick",      KV_STR,    "",           "Primary nickname",                irc_nick_kv_cb },
  { "nick2",     KV_STR,    "",           "First alternate nickname",        NULL },
  { "nick3",     KV_STR,    "",           "Second alternate nickname",       NULL },
  { "user",      KV_STR,    "",           "IRC username (ident)",            NULL },
  { "realname",  KV_STR,    "BotManager", "IRC realname (GECOS) field",      NULL },
  { "prefix",    KV_STR,    "!",          "Command prefix character for this bot on IRC", NULL },
};

// Per-channel KV schema: suffixes appended to
// "bot.<botname>.irc.chan.<channel>." when a channel is added.
static const plugin_kv_entry_t irc_chan_kv_schema[] = {
  { "autojoin",     KV_BOOL,   "true",  "Auto-join this channel on connect (true/false)" },
  { "key",          KV_STR,    "",      "Channel key (password) for joining" },
  { "announce",     KV_BOOL,   "false", "Send announce text on join (true/false)" },
  { "announcetext", KV_STR,    "",      "Text to send to channel on join" },

  // Channel administration (enforced when bot has +o).
  { "admin.enabled",            KV_BOOL,   "false", "Enable channel administration when bot has ops" },
  { "admin.key.enabled",        KV_BOOL,   "false", "Maintain a channel key (+k)" },
  { "admin.key.value",          KV_STR,    "",      "Channel key to enforce" },
  { "admin.topic.enabled",      KV_BOOL,   "false", "Maintain channel topic" },
  { "admin.topic.value",        KV_STR,    "",      "Topic to enforce" },
  { "admin.kick_unident",       KV_BOOL,   "false", "Kick users who are not identified to the bot" },
  { "admin.kick_unident_delay", KV_UINT16, "30",    "Seconds to wait before kicking unidentified user" },
  { "admin.kick_unident_msg",   KV_STR,
      "You must identify to use this channel",
      "Kick message for unidentified users" },
};

#define IRC_CHAN_KV_COUNT \
    (sizeof(irc_chan_kv_schema) / sizeof(irc_chan_kv_schema[0]))

// Per-server KV schema: suffixes appended to
// "irc.net.<network>.<server>." when a server is added.
static const plugin_kv_entry_t irc_srv_kv_schema[] = {
  { "address",    KV_STR,    "",     "Server hostname or IP address" },
  { "port",       KV_UINT16, "6667", "Server port number" },
  { "priority",   KV_UINT16, "100",  "Server selection priority (lower = preferred)" },
  { "tls",        KV_BOOL,   "false", "Enable TLS encryption (true/false)" },
  { "tls_verify", KV_BOOL,   "true",  "Verify TLS certificate (true/false)" },

  // IRC-operator credentials. When both are set the bot sends OPER at
  // registration to gain operator privileges on this server.
  { "operator_name",     KV_STR, "", "IRC operator name (OPER) for this server" },
  { "operator_password", KV_STR, "", "IRC operator password (OPER) for this server" },

  // On servers that relax or remove flood limits for the bot (e.g. once
  // it holds operator status), internal output pacing is unnecessary.
  { "no_output_queueing", KV_BOOL, "false",
      "Skip internal output queueing on this server (bot has relaxed flood limits)" },
};

#define IRC_SRV_KV_COUNT \
    (sizeof(irc_srv_kv_schema) / sizeof(irc_srv_kv_schema[0]))

// Named KV schema groups for IRC dynamic entities.
static const plugin_kv_group_t irc_kv_groups[] = {
  {
    .name         = "channel",
    .description  = "Per-channel IRC configuration",
    .key_prefix   = "bot.%s.irc.chan.%s.",
    .prefix_args  = 2,
    .cmd_name     = "channel",
    .schema       = irc_chan_kv_schema,
    .schema_count = IRC_CHAN_KV_COUNT,
  },
  {
    .name         = "server",
    .description  = "Per-server IRC network configuration",
    .key_prefix   = "irc.net.%s.%s.",
    .prefix_args  = 2,
    .cmd_name     = "server",
    .schema       = irc_srv_kv_schema,
    .schema_count = IRC_SRV_KV_COUNT,
  },
};

#define IRC_KV_GROUPS_COUNT \
    (sizeof(irc_kv_groups) / sizeof(irc_kv_groups[0]))

// Channel member tracking helpers (defined in irc_channel.c).
irc_channel_t *irc_chan_find(irc_state_t *st, const char *channel);
irc_channel_t *irc_chan_get(irc_state_t *st, const char *channel);
irc_member_t  *irc_member_find(irc_channel_t *ch, const char *nick);
void irc_chan_add_nick(irc_state_t *st, const char *channel, const char *nick);
void irc_chan_remove_nick(irc_state_t *st, const char *channel, const char *nick);
void irc_chan_remove_nick_all(irc_state_t *st, const char *nick);
void irc_chan_rename_nick(irc_state_t *st, const char *old_nick, const char *new_nick);
void irc_chan_remove(irc_state_t *st, const char *channel);
void irc_chan_clear_all(irc_state_t *st);

// Nick -> user@host projection over the member lists (irc_channel.c).
// `irc_user_seen` refreshes every channel that tracks the nick and is a
// no-op for a stranger; `irc_user_userhost` answers FAIL when no shared
// channel knows them, which the identity layer reads as "anonymous".
void irc_user_seen(irc_state_t *st, const char *nick, const char *userhost);
bool irc_user_userhost(irc_state_t *st, const char *nick,
    char *out, size_t out_sz);

// True when a shared channel holds a member whose user@host is
// `userhost` — the presence half of an !identify login. Same member
// lists, so a roster emptied by a lost connection answers false.
bool irc_userhost_present(irc_state_t *st, const char *userhost);

// Mode/admin helpers (defined in irc_channel.c).
uint8_t irc_mode_to_flag(char mode);
void    irc_apply_chan_admin(irc_state_t *st, const char *channel);

// Shared validation (defined in irc.c, used by arg descriptors).
bool irc_valid_name(const char *name);
void irc_address_to_key(const char *address, char *out, size_t out_sz);

#endif // IRC_INTERNAL

// irc.c's own material. IRC_INTERNAL is shared by all five translation
// units of this driver, so anything `static` that only irc.c defines has
// to sit behind its own guard — otherwise every other TU is told a
// function exists that it will never see, which is exactly the
// "declared static but never defined" the compiler used to report.
// irc_commands.c has the same arrangement below.
#ifdef IRC_DRIVER_INTERNAL

// Forward declarations (irc.c only).
static void irc_sock_cb(const sock_event_t *event, void *user_data);
static void irc_reconnect_task(task_t *t);
static void irc_attempt_connect(irc_state_t *st);

// Forward declarations for driver vtable.
static void *irc_create(const char *inst_name);
static void irc_destroy(void *handle);
static bool irc_connect(void *handle);
static void irc_disconnect(void *handle, const char *reason);
static bool irc_send(void *handle, const char *target, const char *text);
static bool irc_send_emote(void *handle, const char *target, const char *text);
static bool irc_get_context(void *handle, const char *sender,
    char *ctx, size_t ctx_sz);
static bool irc_identity_key(const char *metadata, char *key,
    size_t key_sz);
static bool irc_identity_present(void *handle, const char *key);
static void irc_list_channel(void *handle, const char *channel,
    method_chan_member_cb_t cb, void *data);
static void irc_list_joined_channels(void *handle,
    method_joined_channel_cb_t cb, void *data);
static bool irc_get_self(void *handle, char *buf, size_t buf_sz);
static method_eject_t irc_eject_probe(void *handle, const char *channel,
    const char *target);
static bool irc_eject(void *handle, const char *channel, const char *target,
    method_eject_t force, const char *reason);

// IRC color table for mIRC-compatible color codes.
static const color_table_t irc_colors = {
  .red    = IRC_RED,
  .green  = IRC_GREEN,
  .yellow = IRC_YELLOW,
  .blue   = IRC_BLUE,
  .purple = IRC_PURPLE,
  .cyan   = IRC_CYAN,
  .white  = IRC_WHITE,
  .orange = IRC_ORANGE,
  .gray   = IRC_GRAY,
  .bold   = "\002",
  .reset  = IRC_RESET,
};

// IRC method driver vtable. Identity is published per-message through
// method_msg_t's nickname/username/hostname/verified_id fields (filled
// by irc_identity_fill_quad on delivery), so the driver itself carries
// only the protocol essentials.
static const method_driver_t irc_driver = {
  .name          = "irc",
  .caps          = METHOD_CAP_EMOTE | METHOD_CAP_EJECT,
  .colors        = &irc_colors,
  .create        = irc_create,
  .destroy       = irc_destroy,
  .connect       = irc_connect,
  .disconnect    = irc_disconnect,
  .send          = irc_send,
  .send_emote    = irc_send_emote,
  .get_context   = irc_get_context,
  .identity_key  = irc_identity_key,
  .identity_present = irc_identity_present,
  .list_channel  = irc_list_channel,
  .list_joined_channels = irc_list_joined_channels,
  .get_self      = irc_get_self,
  .eject_probe   = irc_eject_probe,
  .eject         = irc_eject,
};

#endif // IRC_DRIVER_INTERNAL

// irc_commands.c's own material — see the note above IRC_DRIVER_INTERNAL.
#ifdef IRC_CMD_INTERNAL

// Argument specs for IRC subcommands.
static const cmd_arg_desc_t ad_irc_netname[] = {
  { "name", CMD_ARG_CUSTOM, CMD_ARG_REQUIRED, IRC_NET_NAME_SZ - 1, irc_valid_name },
};

static const cmd_arg_desc_t ad_irc_srv_add[] = {
  { "network", CMD_ARG_CUSTOM,   CMD_ARG_REQUIRED, IRC_NET_NAME_SZ - 1, irc_valid_name },
  { "host",    CMD_ARG_HOSTNAME, CMD_ARG_REQUIRED, IRC_SRV_NAME_SZ - 1, NULL },
  { "port",    CMD_ARG_PORT,     CMD_ARG_OPTIONAL, 8,                   NULL },
};

static const cmd_arg_desc_t ad_irc_srv_del[] = {
  { "network", CMD_ARG_CUSTOM,   CMD_ARG_REQUIRED, IRC_NET_NAME_SZ - 1, irc_valid_name },
  { "host",    CMD_ARG_HOSTNAME, CMD_ARG_REQUIRED, IRC_SRV_NAME_SZ - 1, NULL },
};

static const cmd_arg_desc_t ad_irc_srv_list[] = {
  { "network", CMD_ARG_CUSTOM, CMD_ARG_OPTIONAL, IRC_NET_NAME_SZ - 1, irc_valid_name },
};

static const cmd_arg_desc_t ad_irc_chan_add[] = {
  { "bot",     CMD_ARG_ALNUM,   CMD_ARG_REQUIRED, BOT_NAME_SZ - 1, NULL },
  { "channel", CMD_ARG_CHANNEL, CMD_ARG_REQUIRED, IRC_CHAN_SZ - 1, NULL },
  { "key",     CMD_ARG_NONE,    CMD_ARG_OPTIONAL, 0,               NULL },
};

static const cmd_arg_desc_t ad_irc_chan_del[] = {
  { "bot",     CMD_ARG_ALNUM,   CMD_ARG_REQUIRED, BOT_NAME_SZ - 1, NULL },
  { "channel", CMD_ARG_CHANNEL, CMD_ARG_REQUIRED, IRC_CHAN_SZ - 1, NULL },
};

static const cmd_arg_desc_t ad_irc_chan_list[] = {
  { "bot", CMD_ARG_ALNUM, CMD_ARG_REQUIRED, BOT_NAME_SZ - 1, NULL },
};

#endif // IRC_CMD_INTERNAL

#endif // BM_IRC_H
