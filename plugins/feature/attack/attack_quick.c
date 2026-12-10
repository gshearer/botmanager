// botmanager — MIT
// attack: the quick round's turn clock (featreq #120).
//
// `attack --quick <nick>` opens a fight in which everybody enters on
// quick.start_hp, and nobody may sit on a turn: once a combatant has owed
// one for quick.turn_secs, the turn task (attack_bot.c) hands their row
// here and a coin decides how the pit answers.
//
//   heads — the pit swings for them, at a random opponent still in the
//           room, through the ordinary turn path and in their own class's
//           words. It is a real turn: the same roll, the same ledger.
//   tails — the gods strike them instead: the engine's own roll, landed
//           on the idler with nobody credited for it.
//
// Both are class-blind, both are rolled by the engine, and neither gives
// a sheet a number — the fairness charter is untouched. The one lever a
// player has over either is to take their turn.

#define ATTACK_INTERNAL
#include "attack.h"

#include "util.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

// The gods' strike. Resolved and written under the turn lock — a smite
// decrements the same health a blow does — and spoken after it is
// released, exactly as a decay tick is: the room is resolved before
// anything is charged, and the death line goes out before the door.
static void
atk_quick_smite(const atk_bot_due_t *d, const atk_tunables_t *t)
{
  method_inst_t *inst;
  atk_round_t    round;
  atk_player_t   vic;
  atk_smite_t    s;
  atk_flavour_t  tier;
  method_eject_t force = METHOD_EJECT_NONE;
  char           line [ATK_LINE_SZ];
  char           death[ATK_LINE_SZ];
  char           reason[128];
  int32_t        dmg;

  inst = method_find(d->method);

  if(inst == NULL)
  {
    clam(CLAM_DEBUG, ATK_CTX, "round %" PRId64 ": method '%s' is gone",
        d->round_id, d->method);
    return;
  }

  pthread_mutex_lock(&atk_turn_lock);

  // Is this still the lapse the task saw? A blow, a death or an --end may
  // have landed between the query and here. Same round, same wave, and
  // the victim alive and still owing it — otherwise there is nothing to
  // answer.
  if(!atk_db_round_find(d->ns_id, d->method, d->channel, &round)
      || round.id != d->round_id || round.wave != d->wave
      || !atk_db_player_get(d->round_id, d->user, &vic)
      || vic.hp <= 0 || vic.last_wave >= d->wave)
  {
    pthread_mutex_unlock(&atk_turn_lock);
    method_release(inst);
    return;
  }

  // The engine's roll and the engine's tier, as on every damage turn; the
  // tier only colours the number.
  dmg  = atk_roll(t);
  tier = atk_severity(t, dmg);

  memset(&s, 0, sizeof(s));
  s.round_id = d->round_id;
  s.ns_id    = d->ns_id;
  s.wave     = d->wave;
  s.user     = d->user;
  s.nick     = d->nick;
  s.dmg      = dmg;
  s.dealt    = (dmg < vic.hp) ? dmg : vic.hp;
  s.fatal    = (vic.hp - dmg <= 0);

  if(atk_db_smite_apply(&s) != SUCCESS)
  {
    // The lapse still has to end, or the task returns to it every tick
    // and the round stalls behind a write that keeps failing.
    atk_db_turn_pass(d->round_id, d->user, d->wave);
    pthread_mutex_unlock(&atk_turn_lock);

    clam(CLAM_WARN, ATK_CTX,
        "round %" PRId64 ": the gods' strike on %s was not recorded — "
        "passing", d->round_id, d->user);
    method_release(inst);
    return;
  }

  atk_render_smite(line, sizeof(line), d->nick, tier, dmg,
      s.fatal ? 0 : vic.hp - dmg, vic.hp_max);
  atk_chatter_note(d->round_id, line);

  death[0] = '\0';

  if(s.fatal)
  {
    atk_render_smite_death(death, sizeof(death), d->nick);
    atk_chatter_note(d->round_id, death);
  }

  pthread_mutex_unlock(&atk_turn_lock);

  method_send(inst, d->channel, line);

  if(!s.fatal)
  {
    clam(CLAM_INFO, ATK_CTX, "round %" PRId64 ": the gods struck %s for %d",
        d->round_id, d->user, dmg);
    method_release(inst);
    return;
  }

  // The death line before the door, always.
  method_send(inst, d->channel, death);

  if(t->eject_on_death)
  {
    force = method_eject_probe(inst, d->channel, d->nick);

    if(force != METHOD_EJECT_NONE)
    {
      snprintf(reason, sizeof(reason), "struck down by the gods in the pit");
      method_eject(inst, d->channel, d->nick, force, reason);
    }
  }

  clam(CLAM_INFO, ATK_CTX,
      "round %" PRId64 ": the gods slew %s for keeping the pit waiting "
      "(eject=%d)", d->round_id, d->user, (int)force);

  atk_bot_remember_death(method_inst_kind(inst), d->channel, d->host,
      "", "the gods", vic.bot, d->nick);

  method_release(inst);
}

void
atk_quick_lapse(const atk_bot_due_t *d, const atk_tunables_t *t)
{
  if(d == NULL || t == NULL)
    return;

  clam(CLAM_DEBUG, ATK_CTX,
      "round %" PRId64 " wave %d: %s sat on a turn for %" PRId64 "s",
      d->round_id, d->wave, d->nick, d->idle);

  // Heads, the pit swings for them. A swing that could not even be
  // attempted — nobody left in the room to aim at — falls to the gods,
  // who need no target, so a quick round always moves.
  if(util_rand(2) == 0 && atk_bot_take_turn(d, true))
    return;

  atk_quick_smite(d, t);
}
