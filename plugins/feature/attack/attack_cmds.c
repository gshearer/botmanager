// botmanager — MIT
// attack command surface: `!attack <nick>`, the turn engine that resolves
// one blow. Registered users only, group chat only — both enforced by
// the command system's per-leaf gate, never re-checked here.
//
// The database is authoritative for round state, and one plugin-global
// mutex serialises the whole read-modify-write of a turn so two blows
// arriving on different worker threads cannot both decrement the same
// combatant's health.

#define ATTACK_INTERNAL
#include "attack.h"

#include "bot.h"
#include "colors.h"
#include "kv.h"
#include "util.h"

#include <ctype.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>

// Serialises steps 5-10 of a turn: load the round, enrol, gate the wave,
// roll, write, announce. Target resolution and the presence probe run
// *outside* it — they mutate nothing and would only widen the window
// while holding a lock the method drivers know nothing about. The decay
// task takes the same lock for the same reason (see attack.h).
pthread_mutex_t atk_turn_lock = PTHREAD_MUTEX_INITIALIZER;

// ------------------------------------------------------------------ //
// Resolution helpers                                                  //
// ------------------------------------------------------------------ //

typedef struct
{
  const char *nick;
  uint32_t    seen;    // members enumerated at all
  bool        found;
} atk_presence_t;

static void
atk_presence_cb(const char *nick, void *data)
{
  atk_presence_t *p = data;

  p->seen++;

  if(nick != NULL && strcasecmp(nick, p->nick) == 0)
    p->found = true;
}

// Is `nick` in this room? A driver with no member tracking enumerates
// nobody, which must read as "cannot tell", never as "absent".
//
// Not static since ATK-BOT-2: the turn task asks it BEFORE it commits to
// a target, because unlike a person a bot cannot read the refusal and
// pick somebody else — it would come back to the same absent name every
// tick and say so out loud each time.
bool
atk_target_present(const cmd_ctx_t *ctx, const char *nick)
{
  atk_presence_t p = { .nick = nick, .seen = 0, .found = false };

  method_list_channel(ctx->msg->inst, ctx->msg->channel,
      atk_presence_cb, &p);

  return(p.seen == 0 || p.found);
}

// Map a typed nickname onto a namespace-scoped username: first by
// resolving the nick's identity (temp MFA or pattern, via the method
// context map), then by taking the token as a username outright.
// Anything else is a ghost.
static bool
atk_resolve_target(const cmd_ctx_t *ctx, const namespace_t *ns,
    const char *nick, char *out, size_t cap, char *bot, size_t bot_cap)
{
  char name[ATK_BOT_SZ];

  bot[0] = '\0';

  if(bot_identity_resolve(ctx->bot, ctx->msg->inst, nick, NULL,
      out, cap) && out[0] != '\0')
    return(true);

  // A bot the operator has let into the pit, before the namespace is
  // asked: its account is created on demand and would answer the lookup
  // below from then on, which would leave a bot that has since been
  // switched OFF still addressable. Asking here keeps the knob the whole
  // of the permission it is meant to be.
  if(atk_bot_resolve(ctx->msg->inst, nick, name, sizeof(name)) &&
      atk_bot_account(ns, name, out, cap))
  {
    strlcpy(bot, name, bot_cap);
    return(true);
  }

  if(namespace_user_lookup_ci(ns, nick, out, cap))
    return(true);

  return(false);
}

// ------------------------------------------------------------------ //
// attack --end                                                        //
// ------------------------------------------------------------------ //

// Ending a game is not winning one: the round is retired with no slayer,
// no fallen, and not one kill, death or point of damage recorded. Live
// afflictions need no attention here — a round that is no longer active
// stops its own afflictions from ever ticking again, and the decay task
// sweeps their rows on its next pass.
//
// This needs no command definition and no permission gate of its own: it
// is the `attack` leaf's own argument, so "anyone who can attack can end
// it" is satisfied by construction. And an IRC nickname can never begin
// with '-' (RFC 2812), so the comparison cannot shadow a real target.
static void
atk_cmd_end(const cmd_ctx_t *ctx, const namespace_t *ns)
{
  atk_round_t round;
  char        age [UTIL_DURATION_SZ];
  char        line[ATK_LINE_SZ];
  const char *who;
  bool        found;
  bool        ended = FAIL;

  who = (ctx->msg->nickname[0] != '\0') ? ctx->msg->nickname : ctx->username;

  pthread_mutex_lock(&atk_turn_lock);

  found = atk_db_round_find(ns->id, method_inst_name(ctx->msg->inst),
      ctx->msg->channel, &round);

  if(found)
    ended = atk_db_round_abandon(round.id);

  pthread_mutex_unlock(&atk_turn_lock);

  if(!found)
  {
    cmd_reply(ctx, "⚔ Nothing is happening here.");
    return;
  }

  // The UPDATE is what ends the round; announcing the end without it
  // leaves the pit open and every fighter's next blow lands in it.
  if(ended != SUCCESS)
  {
    cmd_reply(ctx, "⚔ The fight refuses to end. Try again in a moment.");
    return;
  }

  util_fmt_duration((time_t)round.age, age, sizeof(age));

  snprintf(line, sizeof(line),
      "⚔ " CLR_CYAN "%s" CLR_RESET " calls the fight. It ran %s and "
      "nobody won it. The next blow starts a new one.", who, age);
  cmd_reply(ctx, line);

  clam(CLAM_INFO, ATK_CTX, "round %" PRId64 " ended by %s after %" PRId64 "s",
      round.id, ctx->username, round.age);
}

// ------------------------------------------------------------------ //
// The door                                                            //
// ------------------------------------------------------------------ //

// Always the LAST thing a turn does: the caller has released the turn
// lock and every death line has already gone out. On IRC the strongest
// removal is a KILL, and nothing written afterwards ever reaches the
// fallen — which is why this takes no lock, sends nothing, and is never
// called from inside the announcement. Returns the force used, for the
// caller's log line.
static method_eject_t
atk_eject(const cmd_ctx_t *ctx, const atk_tunables_t *t,
    const char *src_nick, const char *nick)
{
  method_eject_t force;
  char           reason[128];

  if(!t->eject_on_death)
    return(METHOD_EJECT_NONE);

  force = method_eject_probe(ctx->msg->inst, ctx->msg->channel, nick);

  if(force != METHOD_EJECT_NONE)
  {
    snprintf(reason, sizeof(reason), "slain by %s in the pit", src_nick);
    method_eject(ctx->msg->inst, ctx->msg->channel, nick, force, reason);
  }

  return(force);
}

// ------------------------------------------------------------------ //
// The sweep                                                           //
// ------------------------------------------------------------------ //

// A blow that went wide, from the roster to the last line spoken. It is
// called with the turn lock HELD and returns with it still held: the
// ejects belong to the caller, which releases the lock first and only
// then opens the door on everyone this took.
//
// FAIL means the blow did not go wide after all and the caller should
// land it as an ordinary one — the ledger has not been touched, because
// the whole write is one transaction that either committed or did not.
//
// Two things this deliberately does NOT do. It rolls nothing: the number,
// the tier and the bonus were all settled before it was called, and one
// roll landing identically on everybody is what makes the line read as a
// single blow rather than as a flurry of them. And it never speaks the
// trout — that joke belongs to a blow aimed at somebody, and a blow that
// went wide killed nobody in particular.
static bool
atk_sweep_turn(const cmd_ctx_t *ctx, const atk_round_t *round,
    uint32_t ns_id, const char *src_nick, const char *src_class,
    const char *tgt_user, const char *tgt_nick, atk_flavour_t tier,
    const atk_move_t *move, int32_t dmg, uint32_t bonus,
    atk_victim_t *victim, uint32_t *n_victim)
{
  atk_sweep_t sweep;
  char        line[ATK_LINE_SZ];
  const char *fallen_user = "";
  uint32_t    n;
  uint32_t    fell  = 0;
  uint32_t    aimed = 0;        // where in the roster the named target sits
  uint32_t    i;
  bool        found = false;

  *n_victim = 0;

  n = atk_db_living(round->id, ctx->username, victim, ATK_MAX_PLAYERS);

  // With a single other combatant standing, a sweep is indistinguishable
  // from an ordinary blow and the second line is pure noise — so it
  // degrades silently rather than announcing a flourish nobody can see.
  if(n < 2)
    return(FAIL);

  for(i = 0; i < n; i++)
  {
    victim[i].hp_left = (victim[i].hp > dmg) ? victim[i].hp - dmg : 0;
    victim[i].fell    = (victim[i].hp_left == 0);

    if(strcasecmp(victim[i].user, tgt_user) == 0)
    {
      aimed = i;
      found = true;
    }

    if(victim[i].fell)
    {
      // The roster is ordered by username, so the first of the fallen is
      // the one the round records: every one of them is at zero, and the
      // tie has to break somewhere a later reader can predict.
      if(fell == 0)
        fallen_user = victim[i].user;

      fell++;
    }
  }

  // Reachable only past ATK_MAX_PLAYERS, where the roster was cut before
  // it reached whoever was actually named. A blow that skipped its own
  // target is not a blow that went wide, so it lands as an ordinary one.
  if(!found)
  {
    clam(CLAM_WARN, ATK_CTX, "round %" PRId64 ": sweep declined — %s is "
        "past the %d-combatant roster", round->id, tgt_user,
        ATK_MAX_PLAYERS);
    return(FAIL);
  }

  sweep = (atk_sweep_t){
    .round_id = round->id,
    .ns_id    = ns_id,
    .src_user = ctx->username,
    .src_nick = src_nick,
    .tgt_user = tgt_user,
    .dmg      = dmg,
    .wave     = round->wave,
    .crit     = (tier == ATK_FLAV_CRITICAL),
    .new_top  = (tier == ATK_FLAV_CRITICAL && dmg > round->top_crit),
    .victim   = victim,
    .n_victim = n,
    .fallen   = fallen_user,
    .n_fallen = fell,
  };

  if(atk_db_sweep_apply(&sweep) != SUCCESS)
    return(FAIL);

  // The class move still speaks, and it speaks against whoever was named:
  // the words are the attacker's own and going wide does not take them
  // away. The health tail is the named target's, exactly as it would be
  // on an ordinary blow.
  atk_render_blow(line, sizeof(line), src_nick, tgt_nick, tier, move, dmg,
      bonus, victim[aimed].hp_left, victim[aimed].hp_max, NULL, 0);
  atk_chatter_note(round->id, line);
  cmd_reply(ctx, line);

  atk_render_sweep(line, sizeof(line), tier, dmg, victim, n);
  atk_chatter_note(round->id, line);
  cmd_reply(ctx, line);

  // EVERY death line goes out here, before the caller ejects anybody —
  // all of them, never interleaved with the door. A sweep is the easiest
  // place in this plugin to break that law, because it is the only turn
  // that can kill more than one combatant at once.
  for(i = 0; i < n; i++)
    if(victim[i].fell)
    {
      atk_move_t last;
      const bool own = (atk_class_move(src_class, ATK_SEC_DEATH, 0, 0, &last)
          == SUCCESS);

      atk_render_death(line, sizeof(line), src_nick, victim[i].nick,
          own ? &last : NULL);
      atk_chatter_note(round->id, line);
      cmd_reply(ctx, line);
    }

  clam(CLAM_INFO, ATK_CTX, "round %" PRId64 ": %s swept the pit for %d "
      "(%" PRIu32 " hit, %" PRIu32 " fell)", round->id, ctx->username, dmg,
      n, fell);

  *n_victim = n;
  return(SUCCESS);
}

// ------------------------------------------------------------------ //
// Enrolment                                                           //
// ------------------------------------------------------------------ //

// Put one combatant on the roster and read back the row that governs
// their turn. A class is dealt only to somebody who was not already
// standing there: the stem rides the INSERT alone, so a second draw
// would be discarded anyway — and discarding one would burn a name out
// of the round's pool that a crowded pit may not have to spare.
//
// `dealt` carries the round's taken classes in and any newly dealt one
// back out, so two enrolments in one turn cannot draw the same sheet.
// `*fresh` answers whether THIS call put them on the roster — the
// enrolment INSERT itself landed a row — which is what the turn
// announces the deal on (featreq #131). It is never true for somebody
// already standing there, so a class is announced once per round.
//
// The caller must hold atk_turn_lock: it is the only thing serialising
// the read of the pool against the write that grows it.
static bool
atk_enrol(int64_t round_id, uint32_t ns_id, const char *username,
    const char *nickname, int32_t hp, const char *bot, atk_dealt_t *dealt,
    atk_player_t *out, bool *fresh)
{
  char class[ATK_CLASS_NAME_SZ];

  *fresh = false;

  // Already fighting — and their stem is already in `dealt`, off the very
  // roster the caller read the pool from.
  if(atk_db_player_get(round_id, username, out))
    return(true);

  // A bot is dealt a sheet on this line like everybody else. The sheet
  // it draws decides its mechanics and, for a bot, nothing else: its
  // words come from its own persona (ATK-BOT-3).
  atk_class_deal(dealt, class, sizeof(class));
  *fresh = atk_db_player_enrol(round_id, ns_id, username, nickname, class,
      hp, bot != NULL ? bot : "");

  return(atk_db_player_get(round_id, username, out));
}

// Both sides of one turn, and the whole life of the round's dealt-class
// set. That set is sized against the live registry, so it is heap — and
// scoping it here is what keeps that honest: a turn has half a dozen ways
// to leave atk_cmd_attack() and nothing past enrolment has any use for
// the set, so it is born, read, grown by two deals and gone, on one path,
// with one free.
//
// The caller must hold atk_turn_lock: it is the only thing serialising
// the read of the pool against the writes that grow it.
static bool
atk_enrol_pair(int64_t round_id, uint32_t ns_id, int32_t hp,
    const char *src_user, const char *src_nick, const char *src_bot,
    atk_player_t *src, bool *src_fresh,
    const char *tgt_user, const char *tgt_nick, const char *tgt_bot,
    atk_player_t *tgt, bool *tgt_fresh)
{
  atk_dealt_t dealt;
  bool        ok;

  *tgt_fresh = false;

  atk_db_classes_dealt(round_id, &dealt);

  ok = atk_enrol(round_id, ns_id, src_user, src_nick, hp, src_bot,
            &dealt, src, src_fresh) &&
       atk_enrol(round_id, ns_id, tgt_user, tgt_nick, hp, tgt_bot,
            &dealt, tgt, tgt_fresh);

  atk_dealt_free(&dealt);

  return(ok);
}

// ------------------------------------------------------------------ //
// attack <nick>                                                       //
// ------------------------------------------------------------------ //

// Is this combatant's own turn told in its own voice? True only for a
// bot whose operator switched the knob on, and never for a fatal blow:
// the mind answers asynchronously and the plugin's one law is that
// every death line goes out before the first eject.
static bool
atk_voice_turn(const char *src_bot, bool fatal)
{
  return(src_bot[0] != '\0' && !fatal &&
      kv_get_bot_uint(src_bot, ATK_BKV_IN_VOICE) != 0);
}

// What the ROOM hears, handed to the pit's own record of the fight so a
// combatant can be asked about it later in the round (board #90). On a
// voiced turn the tally is split off for the mind's benefit (board #85)
// and rejoins the line on the wire, so it must rejoin it here too --
// otherwise the pit's account is the one line missing the number every
// other line carries.
static void
atk_chatter_turn(int64_t round_id, const char *line, const char *tally)
{
  char whole[ATK_LINE_SZ + ATK_TALLY_SZ];

  if(tally == NULL || tally[0] == '\0')
  {
    atk_chatter_note(round_id, line);
    return;
  }

  snprintf(whole, sizeof(whole), "%s %s", line, tally);
  atk_chatter_note(round_id, whole);
}

// The line, once the turn lock is gone. A false return from the mind
// means nothing was said and the line is ours again; a true one means
// it speaks, on every path including its own failure, and we must not.
static void
atk_speak_turn(const cmd_ctx_t *ctx, bool voiced, const char *line,
    const char *tally, const char *src_nick, const char *tgt_nick)
{
  char instruction[ATK_VOICE_SZ];

  if(!voiced)
    return;

  // Composed per call, which the callee's contract allows: it copies
  // what it is given, so a stack buffer is the whole lifetime needed
  // (plugins/misc/dice is the precedent).
  snprintf(instruction, sizeof(instruction),
      "You are %s, a combatant in a channel duelling game, and this is "
      "your own turn against %s. %s",
      src_nick, tgt_nick, ATK_VOICE_FRAMING);

  // The tally goes as the seam's `tail`, not inside the line: it is a
  // number this code already knows and must never make a round trip
  // through a model to reach the room. Board #85 — hedgehogg dropped
  // the remaining-hitpoints block about one line in four, and no
  // amount of instruction fixes that, because it is the wrong split.
  if(bot_persona_reply(ctx, instruction, line, tally))
    return;

  // The mind declined and owes nothing, so the line is ours — and it is
  // ours WHOLE: the tally was split off for the model's benefit, not the
  // room's, and a fallback that forgot it would reproduce the very bug
  // the split exists to close.
  if(tally[0] != '\0')
  {
    char whole[ATK_LINE_SZ + ATK_TALLY_SZ];

    snprintf(whole, sizeof(whole), "%s %s", line, tally);
    cmd_reply(ctx, whole);
  }

  else
    cmd_reply(ctx, line);
}

// A bot is standing in a pit if either of these names one, and a
// combatant that cannot ask for its turn needs something to take it. A
// quick round needs the same task for everybody in it: its turn clock is
// enforced there (featreq #120).
// Call it with the turn lock RELEASED: waking takes a lock of its own,
// and this file nests neither inside the other.
static void
atk_bot_wake_if(const char *src_bot, const char *tgt_bot, bool quick)
{
  if(quick || src_bot[0] != '\0' || tgt_bot[0] != '\0')
    atk_bot_wake();
}

static void atk_cmd_attack(const cmd_ctx_t *ctx);

// A turn taken by something that is not a command. attack_bot.c builds a
// cmd_ctx_t of its own and comes in here, which is the whole of what
// makes a bot a combatant rather than a second implementation of one:
// there is no bot branch anywhere below this line.
void
atk_turn_take(const cmd_ctx_t *ctx)
{
  atk_cmd_attack(ctx);
}

static void
atk_cmd_attack(const cmd_ctx_t *ctx)
{
  atk_tunables_t  t;
  atk_round_t     round = { 0 };
  atk_player_t    src;
  atk_player_t    tgt;
  atk_blow_t      blow;
  atk_move_t      move;
  atk_flavour_t   tier;
  // Everyone a sweep would land on, and how many of them there were. The
  // array is the turn's own so the fallen survive the unlock — the ejects
  // run after the lock is released and after every death line has gone.
  atk_victim_t    victim[ATK_MAX_PLAYERS];
  uint32_t        n_victim = 0;
  namespace_t    *ns;
  const char     *nick;
  const char     *method;
  const char     *channel;
  const char     *src_nick;
  char            tgt_user[ATK_USER_SZ];
  // Empty unless the combatant is a bot, in which case it names the
  // instance. Both are needed at enrolment and neither is rendered.
  char            src_bot[ATK_BOT_SZ];
  char            tgt_bot[ATK_BOT_SZ];
  char            src_class[ATK_CLASS_NAME_SZ];
  char            line[ATK_LINE_SZ];
  // The blow line held back for the mind to retell. `line` is reused by
  // the death branch below, and this must survive the unlock.
  char            voice_line[ATK_LINE_SZ];
  // The remaining-health block, held apart from the prose so a mind
  // never gets the chance to lose it (board #85).
  char            tally[ATK_TALLY_SZ];
  bool            voiced = false;
  char            roster[ATK_ROSTER_SZ];
  int32_t         dmg;
  int32_t         new_hp;
  uint32_t        bonus;              // deferral bonus this turn spends
  bool            spoken;             // the sheet answered; else neutral
  bool            dot   = false;      // this turn is an affliction
  bool            crit  = false;
  bool            fatal = false;
  bool            src_fresh = false;  // this turn enrolled the attacker
  bool            quick     = false;  // `--quick`: open a quick round
  bool            tgt_fresh = false;  // ... and/or the target

  ns = namespace_session_resolve(ctx);

  if(ns == NULL)          // the resolver already replied
    return;

  // NAMESPACE_GROUP_USER means dispatch has already rejected anonymous
  // callers; a NULL here would be a gate regression, not user input.
  if(ctx->username == NULL || ctx->username[0] == '\0')
  {
    clam(CLAM_WARN, ATK_CTX, "attack reached the pit unauthenticated");
    return;
  }

  nick = (ctx->parsed != NULL && ctx->parsed->argc > 0)
      ? ctx->parsed->argv[0] : NULL;

  // `--quick <nick>` opens a quick round (featreq #120). A flag rather
  // than a child command for the reason --end is one: a child named
  // `quick` would make a user nicknamed quick unattackable, and no IRC
  // nickname can begin with '-'. The nick moves to the second slot.
  if(nick != NULL && strcmp(nick, "--quick") == 0)
  {
    quick = true;
    nick  = (ctx->parsed->argc > 1) ? ctx->parsed->argv[1] : NULL;
  }

  else if(ctx->parsed != NULL && ctx->parsed->argc > 1)
    nick = NULL;

  if(nick == NULL || nick[0] == '\0')
  {
    cmd_reply(ctx, "usage: attack [--quick] <nick>|--end");
    return;
  }

  // Before target resolution, and never after: --end is an argument, not
  // a child command, precisely so that it cannot shadow a nickname.
  if(strcmp(nick, "--end") == 0)
  {
    if(quick)
    {
      cmd_reply(ctx, "usage: attack [--quick] <nick>|--end");
      return;
    }

    atk_cmd_end(ctx, ns);
    return;
  }

  atk_tunables_load(&t);

  method   = method_inst_name(ctx->msg->inst);
  channel  = ctx->msg->channel;
  src_nick = (ctx->msg->nickname[0] != '\0')
      ? ctx->msg->nickname : ctx->username;

  // Whoever is swinging may be a bot too — attack_bot.c's task enters
  // this same function through a synthetic context, so the answer is
  // read off the nick rather than threaded down from the caller.
  if(!atk_bot_resolve(ctx->msg->inst, src_nick, src_bot, sizeof(src_bot)))
    src_bot[0] = '\0';

  if(!atk_resolve_target(ctx, ns, nick, tgt_user, sizeof(tgt_user),
        tgt_bot, sizeof(tgt_bot)))
  {
    snprintf(line, sizeof(line),
        "⚔ " CLR_PURPLE "%s" CLR_RESET
        " is no one the pit has ever heard of.", nick);
    cmd_reply(ctx, line);
    return;
  }

  if(strcasecmp(tgt_user, ctx->username) == 0)
  {
    cmd_reply(ctx, "⚔ You cannot attack yourself. Find someone else.");
    return;
  }

  if(!atk_target_present(ctx, nick))
  {
    snprintf(line, sizeof(line),
        "⚔ " CLR_PURPLE "%s" CLR_RESET
        " is not in this room. The pit takes only the present.", nick);
    cmd_reply(ctx, line);
    return;
  }

  pthread_mutex_lock(&atk_turn_lock);

  // ---- 5. the round ------------------------------------------------ //

  // The clock measures silence: a round that has gone idle for
  // round_max_idle_secs is over, and this attack retires it and opens a
  // fresh one in the same step. Every !attack or !heal resets last_action,
  // so a pit that anyone is still fighting in never expires.
  // Retire it only if the retirement actually landed (atk_exec logs the
  // failure): announcing an end the database refused would open a second
  // round beside a first one still marked active.
  if(atk_db_round_find(ns->id, method, channel, &round) &&
     round.idle > (int64_t)t.round_max_idle_secs &&
     atk_db_round_abandon(round.id) == SUCCESS)
  {
    cmd_reply(ctx, "⚔ The old fight is over. A new one begins.");

    // Clear the whole snapshot, not just the id: the dead round's
    // top_crit would otherwise set the bar for the fresh one.
    memset(&round, 0, sizeof(round));
  }

  // --quick chooses how a fight is fought, so it can only be said by the
  // blow that starts one. Refused before anything is spent or enrolled.
  if(quick && round.id > 0)
  {
    pthread_mutex_unlock(&atk_turn_lock);
    cmd_reply(ctx, "⚔ A fight is already running here, and --quick only "
                   "starts one. Attack without it, or end this one first.");
    return;
  }

  if(round.id <= 0)
  {
    round.id    = atk_db_round_open(ns->id, method, channel, ctx->username,
        bot_inst_name(ctx->bot), quick);
    round.wave  = 1;
    round.quick = quick;

    if(round.id <= 0)
    {
      pthread_mutex_unlock(&atk_turn_lock);
      cmd_reply(ctx, "☠ The pit will not answer — no round could be opened.");
      return;
    }

    // The rules of a quick round are not the rules anyone is used to, so
    // the room is told them once, as the fight opens.
    if(quick)
    {
      snprintf(line, sizeof(line),
          "⚔ A quick fight: everyone enters on " CLR_BOLD "%" PRIu32
          CLR_RESET " health, and anyone who sits on a turn for "
          CLR_BOLD "%" PRIu32 "s" CLR_RESET " has it taken — the pit "
          "swings for them, or the gods strike them.",
          t.quick_start_hp, t.quick_turn_secs);
      atk_chatter_note(round.id, line);
      cmd_reply(ctx, line);
    }
  }

  // ---- 6. enrolment ------------------------------------------------ //
  //
  // Each combatant is dealt a class here and keeps it for the whole
  // brawl, and NO TWO COMBATANTS IN ONE ROUND SHARE ONE. The set of stems
  // already handed out is read off the roster once and grown by each
  // deal, so the second draw of this turn can see the first. The turn
  // lock is the whole of what makes that read-then-write safe; the column
  // carries no unique index, because uniqueness has to be able to yield
  // when the registry runs dry (attack_class.c, atk_class_deal()).

  if(!atk_enrol_pair(round.id, ns->id,
        (int32_t)(round.quick ? t.quick_start_hp : t.start_hp),
        ctx->username, src_nick, src_bot, &src, &src_fresh,
        tgt_user,      nick,     tgt_bot, &tgt, &tgt_fresh))
  {
    pthread_mutex_unlock(&atk_turn_lock);
    cmd_reply(ctx, "☠ The pit will not answer — the roster is unreadable.");
    return;
  }

  // ---- 6a. the deal, said out loud ---------------------------------- //
  //
  // Whoever this turn just put on the roster hears which sheet they were
  // dealt, before anything else is said about the turn (featreq #131) —
  // otherwise the room learns a combatant's class only by asking `show
  // attack`. It goes out here, ahead of the wave gate and the dead-target
  // refusal, because both of those can stop a turn that has already
  // enrolled somebody, and a deal made is a deal the room is owed. The
  // stem is read back off the roster row, so what is announced is what
  // was written. The pit's own line, never a persona's: a voiced turn
  // retells its blow, not the deal.
  if(src_fresh || tgt_fresh)
  {
    atk_render_enrol(line, sizeof(line),
        src_nick, src_fresh ? src.class : NULL,
        nick,     tgt_fresh ? tgt.class : NULL);

    if(line[0] != '\0')
    {
      atk_chatter_note(round.id, line);
      cmd_reply(ctx, line);
    }
  }

  // ---- 7. the wave gate -------------------------------------------- //

  if(src.last_wave >= round.wave)
  {
    if(atk_db_pending(round.id, round.wave, roster, sizeof(roster)) ==
           SUCCESS && roster[0] != '\0')
      snprintf(line, sizeof(line),
          "⚔ You have spent your blow this wave. Still standing idle: "
          CLR_CYAN "%s" CLR_RESET ".", roster);

    else
      snprintf(line, sizeof(line),
          "⚔ You have spent your blow this wave.");

    pthread_mutex_unlock(&atk_turn_lock);
    cmd_reply(ctx, line);

    // Enrolment is behind us, so a bot may have just walked into a pit
    // on a turn that was then refused — and it now owes a wave nothing
    // is going to take for it. Both refusals below need this for the
    // same reason. (Attack a person, then attack a bot in the same
    // wave: the second enrols the bot and stops at this gate.)
    atk_bot_wake_if(src_bot, tgt_bot, round.quick);
    return;
  }

  if(tgt.hp <= 0)
  {
    pthread_mutex_unlock(&atk_turn_lock);
    cmd_reply(ctx, "☠ That one is already cooling. Find a living quarrel.");
    atk_bot_wake_if(src_bot, tgt_bot, round.quick);
    return;
  }

  // ---- 8. the roll, and only then the words ------------------------- //
  //
  // THE LAW, in the order it must run (attack_class.c's charter):
  //
  //   1. the ENGINE rolls the number — uniform over 1..dmg_max, and
  //      identical for everybody standing in the pit;
  //   2. the ENGINE derives the tier from that number;
  //   3. only THEN does the class matter, and only to choose which of
  //      its sentences of that size gets spoken.
  //
  // Reordering these reintroduces exactly the unfairness the charter
  // exists to prevent: a class would then decide how hard it hits rather
  // than only how it sounds. A sheet with forty critical lines and a
  // sheet with one hit precisely as hard as each other.
  dmg  = atk_roll(&t);
  tier = atk_severity(&t, dmg);
  crit = (tier == ATK_FLAV_CRITICAL);

  // A deferral bonus is spent HERE — after the tier, never before it. It
  // scales the NUMBER and never the sentence: bonusing the roll first
  // would push a deferred combatant into `critical` words more often than
  // everybody else, which is exactly the fairness leak the charter exists
  // to close. The badge on the line is what explains the gap between the
  // words and the number.
  bonus = (uint32_t)((src.bonus_pct > 0) ? src.bonus_pct : 0);

  if(bonus > 0)
  {
    dmg = (int32_t)(((int64_t)dmg * (100 + bonus)) / 100);

    if(dmg < 1)
      dmg = 1;
  }

  // The stem stored at enrolment, unless the sheet has left the registry
  // since — a reload between one turn and the next must never cost
  // somebody their swing.
  atk_class_for(src.class, src_class, sizeof(src_class));

  // Whether the turn is an affliction is the ENGINE's roll too. A class
  // with forty affliction moves inflicts no more often than one with
  // three; it merely repeats itself less. No health check is needed here
  // and none belongs here: a DOT turn lands no instant damage, so it can
  // never be the blow that closes the round, and the kill it may
  // eventually land arrives through the decay task with the round still
  // open around it.
  dot = (t.dot_chance_pct > 0 &&
         atk_class_has(src_class, ATK_SEC_DOT) &&
         util_rand(100) < (int)t.dot_chance_pct);

  spoken = (atk_class_move(src_class, dot ? ATK_SEC_DOT : ATK_SEC_DAMAGE,
        tier, 0, &move) == SUCCESS);

  if(!spoken)
  {
    // Unreachable by the loader's coverage gate, and handled anyway: the
    // engine's neutral line stands in rather than the pit falling silent
    // mid-turn.
    memset(&move, 0, sizeof(move));
    clam(CLAM_WARN, ATK_CTX, "class '%s' had no move for tier %d",
        src_class, (int)tier);
  }

  // ---- 8a. the affliction turn -------------------------------------- //
  //
  // A DOT turn deals no instant damage. It spends the SAME roll, paid out
  // one tick at a time, so an affliction and an instant blow of the same
  // number cost the victim exactly the same in the end — which is what
  // makes owning affliction moves a difference in rhythm and never in
  // strength.

  if(dot)
  {
    const uint32_t ticks =
        ((uint32_t)dmg < t.dot_max_ticks) ? (uint32_t)dmg : t.dot_max_ticks;

    atk_dot_new_t wound = {
      .round_id    = round.id,
      .ns_id       = ns->id,
      .method      = method,
      .channel     = channel,
      .victim      = tgt_user,
      .victim_nick = nick,
      .source      = ctx->username,
      .source_nick = src_nick,
      .noun        = (move.noun[0] != '\0')
                         ? move.noun : atk_fallback_noun(move.kind),
      .kind        = move.kind,
      .dmg_plan    = dmg,
      .max_ticks   = ticks,
      .tick_secs   = t.dot_tick_secs,
      .stack_max   = t.dot_stack_max,
    };

    atk_inflict_t landed;

    if(atk_db_turn_spend(round.id, ns->id, ctx->username, src_nick,
          round.wave) != SUCCESS)
    {
      pthread_mutex_unlock(&atk_turn_lock);
      cmd_reply(ctx, "☠ The turn landed nowhere — the pit's ledger "
                     "refused it.");
      return;
    }

    // At the stack cap the insert lands no row. The turn is still spent:
    // a wasted affliction against an already-afflicted victim costs the
    // same as any other wasted turn, and refunding it would hand
    // affliction classes a free retry. What it must not cost is the
    // sentence — a turn and a wave that disappear without a line read as
    // a broken pit, not as a mechanic, so all three answers speak. The
    // cap is a rule of the game and says so in the pit's own words; a
    // ledger that never took the row is a fault and wears the same
    // sentence every other failed write here does.
    landed = atk_db_dot_inflict(&wound);

    if(landed == ATK_INFLICT_LANDED)
    {
      atk_render_dot_inflict(line, sizeof(line), src_nick, nick,
          wound.kind, wound.noun, spoken ? &move : NULL, bonus);
      atk_chatter_note(round.id, line);

      // An affliction is a turn like any other and a bot's is told the
      // same way — otherwise its voice would come and go with a die
      // roll, which reads as a fault rather than a mechanic. Only the
      // INFLICT line: the ticks belong to the decay task, which has no
      // context and no bot to ask. A refusal is never voiced; the pit's
      // own words are the honest ones for a fault.
      voiced   = atk_voice_turn(src_bot, false);
      tally[0] = '\0';   // an affliction moves no health this turn

      if(voiced)
        color_translate(voice_line, sizeof voice_line, line, NULL);

      else
        cmd_reply(ctx, line);
    }

    else if(landed == ATK_INFLICT_CAPPED)
    {
      snprintf(line, sizeof(line),
          "⚔ " CLR_PURPLE "%s" CLR_RESET " is already carrying all the "
          "pit allows. Your %s%s" CLR_RESET " finds no purchase.",
          nick, atk_dot_color_of(wound.kind), wound.noun);
      cmd_reply(ctx, line);
    }

    else
      cmd_reply(ctx, "☠ The affliction landed nowhere — the pit's "
                     "ledger refused it.");

    pthread_mutex_unlock(&atk_turn_lock);

    atk_speak_turn(ctx, voiced, voice_line, tally, src_nick, nick);

    // Last, and with no lock held: the task system is deliberately kept
    // off the turn path entirely.
    if(landed == ATK_INFLICT_LANDED)
      atk_dot_wake();

    atk_bot_wake_if(src_bot, tgt_bot, round.quick);
    return;
  }

  // ---- 9. the sweep, or the single blow ----------------------------- //
  //
  // Whether a blow goes wide is the ENGINE's roll, class-blind like every
  // other number in this file: `aoe_chance_pct` is one KV, no sheet may
  // carry a probability, and the chance is the same for a warrior and a
  // necromancer. It fires only on the instant-damage branch — an
  // affliction turn has already returned above — and atk_sweep_turn()
  // answers FAIL when it declines, in which case the ordinary blow lands
  // below with nothing spent in between.

  if(t.aoe_pct > 0 && util_rand(100) < (int)t.aoe_pct &&
     atk_sweep_turn(ctx, &round, ns->id, src_nick, src_class, tgt_user,
         nick, tier, spoken ? &move : NULL, dmg, bonus, victim,
         &n_victim) == SUCCESS)
  {
    uint32_t ejected = 0;
    uint32_t fell    = 0;
    uint32_t i;

    pthread_mutex_unlock(&atk_turn_lock);

    // The door, for everyone it took, and strictly after every death line
    // has already gone out.
    for(i = 0; i < n_victim; i++)
      if(victim[i].fell)
      {
        fell++;

        if(atk_eject(ctx, &t, src_nick, victim[i].nick) != METHOD_EJECT_NONE)
          ejected++;

        // The roster row carries the bot mark; the victim struct is the
        // turn's own and does not.
        {
          atk_player_t fell_row;

          if(atk_db_player_get(round.id, victim[i].user, &fell_row))
            atk_bot_remember_death(method_inst_kind(ctx->msg->inst),
                ctx->msg->channel, bot_inst_name(ctx->bot), src_bot, src_nick,
                fell_row.bot, victim[i].nick);
        }
      }

    if(fell > 0)
      clam(CLAM_INFO, ATK_CTX, "round %" PRId64 ": %" PRIu32 " of %" PRIu32
          " fallen ejected after the sweep", round.id, ejected, fell);

    // A sweep is not voiced: it speaks one line per victim, and a mind
    // asked to retell several at once either drops some or invents an
    // order the ledger did not write. The sheet's words are the honest
    // rendering of a turn that landed on more than one person.
    atk_bot_wake_if(src_bot, tgt_bot, round.quick);
    return;
  }

  new_hp = (tgt.hp > dmg) ? tgt.hp - dmg : 0;
  fatal  = (new_hp == 0);

  blow = (atk_blow_t){
    .round_id = round.id,
    .ns_id    = ns->id,
    .src_user = ctx->username,
    .src_nick = src_nick,
    .tgt_user = tgt_user,
    .tgt_nick = nick,
    .dmg      = dmg,
    .dealt    = tgt.hp - new_hp,
    .wave     = round.wave,
    .crit     = crit,
    .new_top  = (crit && dmg > round.top_crit),
    .fatal    = fatal,
  };

  if(atk_db_blow_apply(&blow) != SUCCESS)
  {
    pthread_mutex_unlock(&atk_turn_lock);
    cmd_reply(ctx, "☠ The blow landed nowhere — the pit's ledger refused it.");
    atk_bot_wake_if(src_bot, tgt_bot, round.quick);
    return;
  }

  // ---- 10. announce, still under the lock so two turns cannot ------- //
  //          interleave their narration                               //

  // A critical that kills gets the trout instead of the tier line — it is
  // the line that carries the number, and the sheet's own words stand
  // aside for the one joke no class may override. It carries no deferral
  // badge for the same reason it carries no health tally: the fight is
  // over, and nothing about the blow needs explaining any more.
  // Decided before the render, because a voiced turn is rendered
  // differently: its tally comes out into `tally` rather than onto the
  // end of the line.
  voiced   = atk_voice_turn(src_bot, fatal);
  tally[0] = '\0';

  if(crit && fatal)
    atk_render_trout(line, sizeof(line), src_nick, nick, dmg);

  else
    atk_render_blow(line, sizeof(line), src_nick, nick, tier,
        spoken ? &move : NULL, dmg, bonus, new_hp, tgt.hp_max,
        voiced ? tally : NULL, sizeof(tally));

  atk_chatter_turn(round.id, line, tally);

  // A bot's own turn is retold by its persona rather than by the sheet
  // the pit dealt it: the sheet decides what it can DO, and the
  // personality file decides how it sounds (operator ruling, FR#83).
  //
  // ⛔ Not cmd_reply_voiced(): that is gated on the per-COMMAND knob
  // `cmd.attack.in_voice`, which cannot say "this combatant and not
  // that one" — every human's line would go through a model too. The
  // per-bot knob is the only one that can express the condition, so
  // this reaches the same seam underneath it.
  //
  // ⚠ Never on a fatal blow. The mind answers asynchronously, and the
  // plugin's one law is that every death line goes out before the first
  // eject — a voiced blow would land after both, out of order and
  // possibly after the fallen had already been removed from the room.
  // The trout keeps its own words for the same reason it always has.
  // Strip the colour markers before the mind ever sees them. A marker is
  // \x01 plus a code letter, and a model handed one reproduces the
  // letter without the byte: the first live gate came back with
  // "Pclaude_test", the purple marker's P welded onto the nickname. The
  // room loses nothing — persona_reply's answer is re-marked up on the
  // way out, from the typeable markup a model can actually produce.
  if(voiced)
    color_translate(voice_line, sizeof voice_line, line, NULL);

  else
    cmd_reply(ctx, line);

  // The killing blow speaks in the slayer's own voice where their sheet
  // has one, and in the engine's plain words where it does not.
  if(fatal)
  {
    atk_move_t last;
    const bool own = (atk_class_move(src_class, ATK_SEC_DEATH, 0, 0, &last)
        == SUCCESS);

    atk_render_death(line, sizeof(line), src_nick, nick, own ? &last : NULL);
    atk_chatter_note(round.id, line);
    cmd_reply(ctx, line);
  }

  pthread_mutex_unlock(&atk_turn_lock);

  // ---- the door ----------------------------------------------------- //
  // Strictly after the death line: on IRC the strongest ejection is a
  // KILL, and nothing sent afterwards would ever reach the fallen.

  if(fatal)
  {
    const method_eject_t force = atk_eject(ctx, &t, src_nick, nick);

    clam(CLAM_INFO, ATK_CTX, "round %" PRId64 ": %s slew %s (eject=%d)",
        round.id, ctx->username, tgt_user, (int)force);

    // After the door, not before: a bot that just KILLed itself off the
    // network is reconnecting, and the memory is written here rather
    // than in the room, so neither waits on the other.
    atk_bot_remember_death(method_inst_kind(ctx->msg->inst),
        ctx->msg->channel, bot_inst_name(ctx->bot), src_bot, src_nick,
        tgt_bot, nick);
  }

  // Outside the lock, and it has to be: the mind is reached through an
  // async submit that logs on its way out, and this tree does not hold a
  // lock across a clam(). A false return means nothing was said — no
  // persona, no chat model, the conversational half switched off — and
  // the line is ours again.
  atk_speak_turn(ctx, voiced, voice_line, tally, src_nick, nick);

  atk_bot_wake_if(src_bot, tgt_bot, round.quick);
}

// ------------------------------------------------------------------ //
// heal [nick]                                                         //
// ------------------------------------------------------------------ //

// "a warrior" / "an oracle". A class stem is validated alnum by the
// loader, so the first byte is all this needs to look at.
static const char *
atk_article(const char *word)
{
  const char c = (word != NULL) ? (char)tolower((unsigned char)word[0]) : '\0';

  return((c == 'a' || c == 'e' || c == 'i' || c == 'o' || c == 'u')
      ? "An" : "A");
}

// Mending instead of striking. It is the one place classes are more than
// cosmetic, and that is the operator's own brief: a cleric may spend a
// turn restoring hit points and a wizard may not. It costs a whole turn,
// which is what keeps it a trade rather than a gift — see the fairness
// charter in AGENTS.md, which names this as the ONLY such asymmetry.
static void
atk_cmd_heal(const cmd_ctx_t *ctx)
{
  atk_tunables_t t;
  atk_round_t    round;
  atk_player_t   src;
  atk_player_t   tgt;
  atk_heal_t     heal;
  atk_move_t     move;
  namespace_t   *ns;
  const char    *nick;
  const char    *src_nick;
  char           tgt_user[ATK_USER_SZ];
  char           tgt_bot[ATK_BOT_SZ];
  char           src_class[ATK_CLASS_NAME_SZ];
  char           line[ATK_LINE_SZ];
  char           roster[ATK_ROSTER_SZ];
  int32_t        amt;
  int32_t        delta;
  uint32_t       bonus;
  bool           major;
  bool           spoken;

  ns = namespace_session_resolve(ctx);

  if(ns == NULL)          // the resolver already replied
    return;

  if(ctx->username == NULL || ctx->username[0] == '\0')
  {
    clam(CLAM_WARN, ATK_CTX, "heal reached the pit unauthenticated");
    return;
  }

  atk_tunables_load(&t);

  src_nick = (ctx->msg->nickname[0] != '\0')
      ? ctx->msg->nickname : ctx->username;

  // ---- resolution, outside the lock: it mutates nothing, and the ----- //
  //      presence probe must not run under a lock the method drivers    //
  //      know nothing about                                             //

  nick = (ctx->parsed != NULL && ctx->parsed->argc > 0)
      ? ctx->parsed->argv[0] : NULL;

  // Healing yourself is allowed, and it is the default. There is no
  // self-refusal here; that rule belongs to the blade.
  if(nick == NULL || nick[0] == '\0')
  {
    nick = src_nick;
    snprintf(tgt_user, sizeof(tgt_user), "%s", ctx->username);
  }

  else
  {
    // Mending never enrols anybody — a target has to be in the fight
    // already — so the bot mark this writes is read by nobody.
    if(!atk_resolve_target(ctx, ns, nick, tgt_user, sizeof(tgt_user),
          tgt_bot, sizeof(tgt_bot)))
    {
      snprintf(line, sizeof(line),
          "✚ " CLR_GREEN "%s" CLR_RESET
          " is no one the pit has ever heard of.", nick);
      cmd_reply(ctx, line);
      return;
    }

    if(!atk_target_present(ctx, nick))
    {
      snprintf(line, sizeof(line),
          "✚ " CLR_GREEN "%s" CLR_RESET
          " is not in this room. You cannot mend what is not here.", nick);
      cmd_reply(ctx, line);
      return;
    }
  }

  pthread_mutex_lock(&atk_turn_lock);

  // ---- the round: heal CONTINUES one, and may never BEGIN one -------- //
  //
  // Both verbs read the same clock. A brawl that has gone idle for
  // round_max_idle_secs is over, so a round past it reads to mending
  // exactly as no round at all: you cannot continue something that has
  // finished. The blade answers that case by abandoning and reopening in
  // one step — which is precisely the power `!heal` does not have, so it
  // refuses and touches nothing. The stale row is left for the next
  // `!attack`.

  if(!atk_db_round_find(ns->id, method_inst_name(ctx->msg->inst),
        ctx->msg->channel, &round) ||
     round.idle > (int64_t)t.round_max_idle_secs)
  {
    pthread_mutex_unlock(&atk_turn_lock);
    cmd_reply(ctx, "✚ Nothing is happening here. Start something with "
                   "attack <nick>.");
    return;
  }

  // Both must already be in the fight. `!heal` must never be a free,
  // damage-less way into one.
  if(!atk_db_player_get(round.id, ctx->username, &src))
  {
    pthread_mutex_unlock(&atk_turn_lock);
    cmd_reply(ctx, "✚ You are not in this fight. Join it the usual way.");
    return;
  }

  if(!atk_db_player_get(round.id, tgt_user, &tgt))
  {
    pthread_mutex_unlock(&atk_turn_lock);
    snprintf(line, sizeof(line),
        "✚ " CLR_GREEN "%s" CLR_RESET " is not in this fight.", nick);
    cmd_reply(ctx, line);
    return;
  }

  // The stem stored at enrolment, unless the sheet has left the registry
  // since — the same courtesy the blade extends.
  atk_class_for(src.class, src_class, sizeof(src_class));

  if(!atk_class_has(src_class, ATK_SEC_HEAL))
  {
    pthread_mutex_unlock(&atk_turn_lock);
    snprintf(line, sizeof(line),
        "✚ %s %s knows nothing of mending. Pick up a blade.",
        atk_article(src_class), src_class);
    cmd_reply(ctx, line);
    return;
  }

  // The wave gate, identical to a blow's: mending costs a turn, and a
  // turn is a turn.
  if(src.last_wave >= round.wave)
  {
    if(atk_db_pending(round.id, round.wave, roster, sizeof(roster)) ==
           SUCCESS && roster[0] != '\0')
      snprintf(line, sizeof(line),
          "✚ You have spent your turn this wave. Still standing idle: "
          CLR_CYAN "%s" CLR_RESET ".", roster);

    else
      snprintf(line, sizeof(line), "✚ You have spent your turn this wave.");

    pthread_mutex_unlock(&atk_turn_lock);
    cmd_reply(ctx, line);
    return;
  }

  // Neither of these spends the wave: a turn thrown away on a full
  // combatant, or on a corpse, is a misfire and not a move.
  if(tgt.hp <= 0)
  {
    pthread_mutex_unlock(&atk_turn_lock);
    cmd_reply(ctx, "☠ That one is past mending. The pit does not give "
                   "anyone back.");
    return;
  }

  if(tgt.hp >= tgt.hp_max)
  {
    pthread_mutex_unlock(&atk_turn_lock);
    snprintf(line, sizeof(line),
        "✚ " CLR_GREEN "%s" CLR_RESET " is whole. Save it.", nick);
    cmd_reply(ctx, line);
    return;
  }

  // ---- the roll: engine first, class second, exactly as a blow ------- //
  //
  // Which band a heal lands in is the ENGINE's roll and not the healer's,
  // so a sheet with thirty major lines mends no harder than one with a
  // single line — it merely repeats itself less. atk_tunables_load() has
  // already lifted each ceiling to at least its floor, so the width can
  // never be computed from an inverted band.

  major = (util_rand(100) < (int)t.heal_major_pct);
  amt   = (int32_t)(major ? t.heal_major_min : t.heal_minor_min)
      + (int32_t)util_rand((int)((major ? t.heal_major_max - t.heal_major_min
                                        : t.heal_minor_max - t.heal_minor_min)
                                 + 1));

  // A deferral pays a healer exactly as it pays a striker, and for the
  // same reason it lands after the band and not before it: the band chose
  // the words, and a bonus may never reach them. It is applied to the
  // ROLL, so the overheal clamp below still has the last word.
  bonus = (uint32_t)((src.bonus_pct > 0) ? src.bonus_pct : 0);

  if(bonus > 0)
  {
    amt = (int32_t)(((int64_t)amt * (100 + bonus)) / 100);

    if(amt < 1)
      amt = 1;
  }

  // What the health bar will actually move. The roll is what SQL adds
  // before its own clamp; THIS is what the tallies take and what the room
  // is told, because a line saying 18 over a bar that moved 4 is a lie
  // the round card contradicts on the very next `show attack`.
  delta = (amt < tgt.hp_max - tgt.hp) ? amt : tgt.hp_max - tgt.hp;

  spoken = (atk_class_move(src_class, ATK_SEC_HEAL,
        major ? ATK_FLAV_MAJOR : ATK_FLAV_MINOR, 0, &move) == SUCCESS);

  if(!spoken)
  {
    // Unreachable by the loader's all-or-nothing `[heal]` gate, and
    // handled anyway: a neutral sentence beats a silent turn.
    memset(&move, 0, sizeof(move));
    clam(CLAM_WARN, ATK_CTX, "class '%s' had no %s heal move", src_class,
        major ? "major" : "minor");
  }

  heal = (atk_heal_t){
    .round_id = round.id,
    .ns_id    = ns->id,
    .src_user = ctx->username,
    .src_nick = src_nick,
    .tgt_user = tgt_user,
    .tgt_nick = nick,
    .amt      = amt,
    .delta    = delta,
    .wave     = round.wave,
  };

  if(atk_db_heal_apply(&heal) != SUCCESS)
  {
    pthread_mutex_unlock(&atk_turn_lock);
    cmd_reply(ctx, "☠ The mending held nowhere — the pit's ledger "
                   "refused it.");
    return;
  }

  // Announced under the lock, so two turns cannot interleave their
  // narration.
  atk_render_heal(line, sizeof(line), src_nick, nick,
      spoken ? &move : NULL, delta, bonus, tgt.hp + delta, tgt.hp_max);
  atk_chatter_note(round.id, line);
  cmd_reply(ctx, line);

  pthread_mutex_unlock(&atk_turn_lock);

  clam(CLAM_INFO, ATK_CTX, "round %" PRId64 ": %s mended %s for %d",
      round.id, ctx->username, tgt_user, delta);
}

// ------------------------------------------------------------------ //
// defer                                                               //
// ------------------------------------------------------------------ //

// Trading a turn for a heavier one. It costs the wave exactly as a blow
// and a mend do, which is what keeps it a gamble rather than a gift: the
// pit may end while the bonus is still waiting on a swing that never
// comes, and a deferred combatant has dealt nothing at all in the
// meantime.
//
// The bonus is ADDITIVE and hard-capped. It was multiplicative once, and
// the operator ruled that out as abusable: three multiplied steps reach a
// one-shot, three added ones reach at most double damage.
static void
atk_cmd_defer(const cmd_ctx_t *ctx)
{
  atk_tunables_t t;
  atk_round_t    round;
  atk_player_t   src;
  namespace_t   *ns;
  const char    *src_nick;
  char           line  [ATK_LINE_SZ];
  char           roster[ATK_ROSTER_SZ];
  uint32_t       step;
  uint32_t       next;

  ns = namespace_session_resolve(ctx);

  if(ns == NULL)          // the resolver already replied
    return;

  if(ctx->username == NULL || ctx->username[0] == '\0')
  {
    clam(CLAM_WARN, ATK_CTX, "defer reached the pit unauthenticated");
    return;
  }

  atk_tunables_load(&t);

  src_nick = (ctx->msg->nickname[0] != '\0')
      ? ctx->msg->nickname : ctx->username;

  pthread_mutex_lock(&atk_turn_lock);

  // A deferral CONTINUES a fight and may never begin one, exactly as
  // mending may not: there is no turn to surrender before there is a
  // round to surrender it in, and a round gone idle past round_max_idle_secs
  // reads as no round at all. The stale row is left for the next `!attack`,
  // which is the only verb allowed to retire and reopen in one step.
  if(!atk_db_round_find(ns->id, method_inst_name(ctx->msg->inst),
        ctx->msg->channel, &round) ||
     round.idle > (int64_t)t.round_max_idle_secs)
  {
    pthread_mutex_unlock(&atk_turn_lock);
    cmd_reply(ctx, "⏳ Nothing is happening here. Start something with "
                   "attack <nick>.");
    return;
  }

  if(!atk_db_player_get(round.id, ctx->username, &src))
  {
    pthread_mutex_unlock(&atk_turn_lock);
    cmd_reply(ctx, "⏳ You are not in this fight. Join it the usual way.");
    return;
  }

  if(src.hp <= 0)
  {
    pthread_mutex_unlock(&atk_turn_lock);
    cmd_reply(ctx, "☠ You are past hesitating. You are past everything.");
    return;
  }

  // The wave gate, identical to a blow's and a mend's: a deferral is a
  // turn, and a turn is a turn.
  if(src.last_wave >= round.wave)
  {
    if(atk_db_pending(round.id, round.wave, roster, sizeof(roster)) ==
           SUCCESS && roster[0] != '\0')
      snprintf(line, sizeof(line),
          "⏳ You have spent your turn this wave. Still standing idle: "
          CLR_CYAN "%s" CLR_RESET ".", roster);

    else
      snprintf(line, sizeof(line), "⏳ You have spent your turn this wave.");

    pthread_mutex_unlock(&atk_turn_lock);
    cmd_reply(ctx, line);
    return;
  }

  // Nothing is spent by a refusal. `defer.max` at 0 is the off switch and
  // says so in the same breath, because a silent refusal reads as a bug.
  if(t.defer_max == 0)
  {
    pthread_mutex_unlock(&atk_turn_lock);
    cmd_reply(ctx, "⏳ There is no hesitating in this pit. Swing.");
    return;
  }

  if((uint32_t)src.defers >= t.defer_max)
  {
    pthread_mutex_unlock(&atk_turn_lock);
    cmd_reply(ctx, "⏳ You have hesitated enough. Swing.");
    return;
  }

  // atk_tunables_load() has already lifted the ceiling to at least the
  // floor, so the width can never be computed from an inverted band.
  step = t.defer_step_lo +
      (uint32_t)util_rand((int)(t.defer_step_hi - t.defer_step_lo) + 1);

  next = (uint32_t)src.bonus_pct + step;

  if(next > t.defer_cap_pct)
    next = t.defer_cap_pct;

  if(atk_db_defer_apply(round.id, ctx->username, src_nick, round.wave,
        next) != SUCCESS)
  {
    pthread_mutex_unlock(&atk_turn_lock);
    cmd_reply(ctx, "☠ The turn went nowhere — the pit's ledger refused it.");
    return;
  }

  // Announced under the lock, so two turns cannot interleave their
  // narration.
  atk_render_defer(line, sizeof(line), src_nick, next);
  atk_chatter_note(round.id, line);
  cmd_reply(ctx, line);

  pthread_mutex_unlock(&atk_turn_lock);

  clam(CLAM_INFO, ATK_CTX, "round %" PRId64 ": %s deferred (%" PRIu32
      "%% pending)", round.id, ctx->username, next);
}

// ------------------------------------------------------------------ //
// Registration                                                        //
// ------------------------------------------------------------------ //

// Re-read every character sheet without a restart. A rejected sheet is
// named rather than counted: a sheet that failed to load is a class
// nobody can be dealt, and the author deserves to hear which one.
static void
atk_cmd_reload(const cmd_ctx_t *ctx)
{
  atk_tunables_t    t;
  atk_load_report_t rep;
  char              line[ATK_LINE_SZ];
  uint32_t          i;

  atk_tunables_load(&t);
  atk_class_load(&rep);

  snprintf(line, sizeof(line),
      "🎭 %" PRIu32 " class%s loaded, %" PRIu32 " rejected (%s)",
      rep.accepted, (rep.accepted == 1) ? "" : "es", rep.rejected,
      t.classes_path);
  cmd_reply(ctx, line);

  for(i = 0; i < rep.n_bad; i++)
  {
    snprintf(line, sizeof(line),
        "  rejected: %s — see the log for the line and the reason",
        rep.bad[i]);
    cmd_reply(ctx, line);
  }

  atk_report_free(&rep);
}

// CMD_ARG_NONE, not CMD_ARG_ALNUM: an IRC nickname legally contains
// [ ] \ ` _ ^ { | } and '-'.
// The second slot exists for `attack --quick <nick>` alone; any other
// two-word attack is refused as a usage error.
static const cmd_arg_desc_t atk_attack_args[] = {
  { "nick", CMD_ARG_NONE, CMD_ARG_REQUIRED, ATK_NICK_SZ - 1, NULL },
  { "target", CMD_ARG_NONE, CMD_ARG_OPTIONAL, ATK_NICK_SZ - 1, NULL },
};

// Optional, and CMD_ARG_NONE for the same reason as the blade's: with no
// argument at all you mend yourself, which is the common case.
static const cmd_arg_desc_t atk_heal_args[] = {
  { "nick", CMD_ARG_NONE, CMD_ARG_OPTIONAL, ATK_NICK_SZ - 1, NULL },
};

static const cmd_decl_t attack_decl = {
  .module      = "attack",
  .name        = "attack",
  .usage       = "attack [--quick] <nick>|--end",
  .description = "Attack another combatant in the pit",
  .help_long   =
      "A brawl game for group chat. Attacking someone pulls you both into\n"
      "this room's fight, starting one if none is running. Everyone\n"
      "enters at full health, each is dealt a character class that\n"
      "changes only the words, and the damage roll is the same for all.\n"
      "\n"
      "  attack <nick>    strike another combatant\n"
      "  attack --quick <nick>\n"
      "                   start a quick fight: everyone has less health,\n"
      "                   and a turn not taken in time is taken for you —\n"
      "                   the pit swings for you, or the gods strike you\n"
      "  attack --end     stop this room's fight early; anyone who can\n"
      "                   attack may, and nobody wins it\n"
      "  heal [nick]      mend instead of striking (some classes only)\n"
      "  defer            skip your turn for a heavier next one\n"
      "\n"
      "You get one turn per wave; once every living combatant has taken\n"
      "one, the wave turns. The target must be a registered user (or an\n"
      "opted-in bot) who is in the room, and not you. A blow sometimes\n"
      "goes wide and hits everyone else in the fight, and a blow can\n"
      "leave a wound that keeps hurting for a while. The first to reach\n"
      "0 health dies and the round ends; on IRC, where the bot has the\n"
      "power, the fallen is removed from the channel or the network too.\n"
      "A fight nobody touches for a while is over, and the next attack\n"
      "starts a new one. Only identified users can play. show attack\n"
      "rules has the live numbers.\n"
      "\n"
      "Examples:\n"
      "  attack pops\n"
      "  attack --quick pops\n"
      "  attack --end",
  .group       = NAMESPACE_GROUP_USER,
  .scope       = CMD_SCOPE_PUBLIC,
  .methods     = METHOD_T_ANY,
  .cb          = atk_cmd_attack,
  .arg_desc    = atk_attack_args,
  .arg_count   = (uint8_t)(sizeof(atk_attack_args)
                 / sizeof(atk_attack_args[0])),
};

static const cmd_decl_t attack_reload_decl = {
  .module      = "attack",
  .name        = "reload",
  .usage       = "attack reload",
  .description = "Re-read the character sheets from disk",
  .help_long   =
      "Re-scans the folder named by plugin.attack.classes_path, re-reads\n"
      "every character sheet in it and swaps the whole set at once. A\n"
      "sheet that fails its checks is left out and named in the reply;\n"
      "the log carries the line and the reason. Admin only, no\n"
      "arguments. Because of this subcommand, a player nicknamed reload\n"
      "cannot be attacked.",
  .group       = NAMESPACE_GROUP_ADMIN,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = atk_cmd_reload,
  .parent_path = "attack",
};

static const cmd_decl_t heal_decl = {
  .module      = "attack",
  .name        = "heal",
  .usage       = "heal [nick]",
  .description = "Mend a combatant instead of striking one",
  .help_long   =
      "Restore health to yourself or another combatant in this room's\n"
      "fight. Only some character classes can heal; show attack classes\n"
      "says which. Healing uses your turn for the wave just as an attack\n"
      "does. With no nick you mend yourself.\n"
      "\n"
      "The pit rolls a minor or a major mend, the same for every class,\n"
      "and nobody is healed past the health they started with. You\n"
      "cannot heal the dead, someone already whole, or someone not in\n"
      "the fight, and those refusals cost no turn. Healing never starts\n"
      "a fight; only attack does. show attack rules has the amounts.\n"
      "\n"
      "Examples:\n"
      "  heal\n"
      "  heal pops",
  .group       = NAMESPACE_GROUP_USER,
  .scope       = CMD_SCOPE_PUBLIC,
  .methods     = METHOD_T_ANY,
  .cb          = atk_cmd_heal,
  .arg_desc    = atk_heal_args,
  .arg_count   = (uint8_t)(sizeof(atk_heal_args) / sizeof(atk_heal_args[0])),
};

static const cmd_decl_t defer_decl = {
  .module      = "attack",
  .name        = "defer",
  .usage       = "defer",
  .description = "Give up your turn for a heavier next one",
  .help_long   =
      "Skip your turn this wave to bank a bonus on your next attack or\n"
      "heal. The bonus is rolled; deferring again adds to it, up to a\n"
      "ceiling, and you may defer only a few times per round. It uses\n"
      "your turn for the wave just as swinging does, and an unspent\n"
      "bonus is lost when the round ends. The bonus raises the number\n"
      "only, and the line that spends it carries a lightning badge.\n"
      "You must already be in a fight; deferring never starts one. Takes\n"
      "no arguments. show attack rules has the live percentages.\n"
      "\n"
      "Example:\n"
      "  defer",
  .group       = NAMESPACE_GROUP_USER,
  .scope       = CMD_SCOPE_PUBLIC,
  .methods     = METHOD_T_ANY,
  .cb          = atk_cmd_defer,
};

bool
atk_commands_register(void)
{
  if(cmd_register(&attack_decl) != SUCCESS)
    return(FAIL);

  // A child, not an argument — and the trade is deliberate. Children
  // resolve before the root's argument (core/cmd.c resolve_subcmd_locked),
  // so a user nicknamed `reload` cannot be attacked. Accepted: `reload`
  // is admin-only and rare, while `!heal` and `!defer` are frequent and
  // player-facing and therefore earn roots of their own. `--end` has no
  // such problem: an IRC nickname can never begin with '-'.
  if(cmd_register(&attack_reload_decl) != SUCCESS)
    return(FAIL);

  // A ROOT, not a child of `attack` — the opposite trade to `reload`
  // above, and for the opposite reason. Children resolve before the
  // root's argument, so `attack heal` as a child would make a combatant
  // nicknamed `heal` unattackable; the verb is frequent and
  // player-facing, so it earns a name of its own instead.
  if(cmd_register(&heal_decl) != SUCCESS)
    return(FAIL);

  // A ROOT for the same reason `heal` is one: frequent, player-facing,
  // and it must never make a combatant nicknamed `defer` unattackable.
  if(cmd_register(&defer_decl) != SUCCESS)
    return(FAIL);

  // The read-only views hang off the core `show` parent, not off this
  // command; attack_show.c owns them.
  if(atk_show_register() != SUCCESS)
    return(FAIL);

  return(SUCCESS);
}

// Four paths cover every definition this plugin owns: the `attack` root
// with its `reload` child, the `heal` and `defer` roots, and the
// `show attack` card with its two children. Each unregisters
// depth-first, so no parent is
// left holding a freed child. Core would reclaim these anyway — saying so
// ourselves is what keeps the unload audit reading `deinit() complete`
// instead of naming us as the plugin that had to be tidied up after.
//
// A definition added anywhere in this plugin must fall under one of these
// paths or earn a call of its own here.
void
atk_commands_unregister(void)
{
  cmd_unregister_path("attack");
  cmd_unregister_path("heal");
  cmd_unregister_path("defer");
  cmd_unregister_path("show/attack");
}
