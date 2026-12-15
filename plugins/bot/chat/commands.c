// botmanager — MIT
// /bot <name> hush <duration>: kind-filtered chat-bot mute verb.

#define CHATBOT_INTERNAL
#include "chatbot.h"
#include "when.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

// D9 (CHAT-MUTE-1) — the shared mute gate. The writer (/hush below)
// and this reader live in the same TU so the mute domain has one home.
// The lazy clear keeps an idle bot from needing a scheduled task just
// to re-open; /show bot renders the KV directly (observation only,
// no clearing side effect on a /show).
bool
chatbot_mute_active(const char *botname)
{
  uint64_t until;

  until = kv_get_bot_uint(botname, "behavior.mute_until");

  if(until == 0)
    return(false);

  if((time_t)until > time(NULL))
    return(true);

  // OBS-59: the lazy clear used to hand kv_set_uint an UNINITIALISED
  // `key` buffer — so it read stack garbage as a key string and the
  // clear documented above never happened. The per-bot setter builds
  // the key the same way the reader two lines up does, which is the
  // whole reason there is no buffer here any more.
  (void)kv_set_bot_uint(botname, "behavior.mute_until", 0);
  return(false);
}

// /bot <name> hush <duration>
//
// <name> is resolved by the core dispatcher; this handler sees
// ctx->bot = the resolved bot and ctx->parsed->argv[0] = duration.
// Chat-kind filter on the registration keeps the dispatcher from
// routing non-chat bots here.
static const cmd_arg_desc_t ad_bot_hush[] = {
  { "duration", CMD_ARG_NONE, CMD_ARG_REQUIRED, 32, NULL },
};

static void
cmd_bot_hush(const cmd_ctx_t *ctx)
{
  uint64_t secs = when_parse_duration(ctx->parsed->argv[0]);
  char buf[128];
  uint64_t until;
  const char *botname;

  if(secs == 0)
  {
    cmd_result_set(ctx, CMD_RESULT_REFUSED);
    cmd_reply(ctx, "bad duration (use e.g. 30s, 5m, 2h, 1d)");
    return;
  }

  botname = bot_inst_name(ctx->bot);

  until = (uint64_t)time(NULL) + secs;

  if(kv_set_bot_uint(botname, "behavior.mute_until", until) != SUCCESS)
  {
    cmd_result_set(ctx, CMD_RESULT_REFUSED);
    cmd_reply(ctx, "failed to set mute");
    return;
  }

  snprintf(buf, sizeof(buf),
      "muted '%s' for %llu seconds (%s)", botname,
      (unsigned long long)secs, ctx->parsed->argv[0]);
  cmd_reply(ctx, buf);
}

// /bot <name> refresh_prompts
//
// Forces the bot's cached personality / interests state to re-sync with
// the current KV and on-disk personality file. The personality body and
// output contract are already re-read from disk on every reply, so edits
// to those files take effect without this command. What this command
// refreshes is the state that only updates lazily:
//   - bot.<name>.behavior.personality    -> st->active_name
//   - bot.<name>.behavior.contract       -> reported (no cache)
//   - st->topics[] / st->registered_persona so the reactive-topic cache
//     is re-parsed from the personality's `interests:` frontmatter --
//     useful after editing that block without renaming the persona.
//
// The interests half is the half that goes wrong, and it goes wrong
// quietly: a trailing comma in the JSON block yields zero topics, one
// WARN in a log nobody has open, and an otherwise cheerful reply. So the
// re-sync reports what it parsed on a line of its own.
static void
cmd_bot_refresh_prompts(const cmd_ctx_t *ctx)
{
  chatbot_state_t *st = bot_get_handle(ctx->bot);
  chatbot_interests_rc_t rc;
  char buf[256];
  size_t n_topics = 0;
  const char *contract;
  const char *persona;
  const char *botname;

  if(st == NULL)
  {
    cmd_result_set(ctx, CMD_RESULT_REFUSED);
    cmd_reply(ctx, "bot has no chatbot state");
    return;
  }

  botname = bot_inst_name(ctx->bot);

  persona = kv_get_bot_str(botname, "behavior.personality");

  if(persona == NULL || persona[0] == '\0')
    persona = kv_get_str("plugin.chat.default_personality");
  if(persona == NULL)
    persona = "";

  contract = kv_get_bot_str(botname, "behavior.contract");

  if(contract == NULL || contract[0] == '\0')
    contract = kv_get_str("plugin.chat.default_contract");
  if(contract == NULL)
    contract = "";

  // Unconditional clear so chatbot_ensure_interests re-parses even when
  // the persona name is unchanged (the author likely edited the
  // `interests:` block in place).
  pthread_rwlock_wrlock(&st->lock);
  snprintf(st->active_name, sizeof(st->active_name), "%s", persona);
  st->registered_persona[0] = '\0';
  pthread_rwlock_unlock(&st->lock);

  rc = chatbot_ensure_interests(st);

  snprintf(buf, sizeof(buf),
      "refreshed '%s': personality='%s' contract='%s'",
      botname,
      persona[0]  ? persona  : "(none)",
      contract[0] ? contract : "(none)");
  cmd_reply(ctx, buf);

  switch(rc)
  {
    case CHATBOT_INTERESTS_REGISTERED:
      pthread_rwlock_rdlock(&st->lock);
      n_topics = st->n_topics;
      pthread_rwlock_unlock(&st->lock);

      snprintf(buf, sizeof(buf), "  interests: %zu topic%s registered",
          n_topics, n_topics == 1 ? "" : "s");
      break;

    case CHATBOT_INTERESTS_UNPARSED:
      strlcpy(buf, "  interests: DECLARED BUT NONE PARSED"
          " — check the JSON block", sizeof(buf));
      break;

    case CHATBOT_INTERESTS_NO_CORPUS:
      strlcpy(buf, "  interests: bot has no acquired_corpus"
          " — nothing registered", sizeof(buf));
      break;

    case CHATBOT_INTERESTS_FAILED:
      strlcpy(buf, "  interests: registration FAILED — see log",
          sizeof(buf));
      break;

    case CHATBOT_INTERESTS_NONE:
      strlcpy(buf, "  interests: none declared", sizeof(buf));
      break;
  }

  cmd_reply(ctx, buf);
}

// NL hint for /hush. The verb is registered under bot/<name> and the
// bridge dispatches it through dispatch_text, which pins <name> to the
// bot hearing the line — so it can only ever hush ITSELF, and the model
// is taught exactly the one argument the handler reads. A <nick> slot
// here once put "self" in the duration position and every NL hush
// answered "bad duration".
static const cmd_nl_slot_t chat_hush_slots[] = {
  { .name  = "duration",
    .type  = CMD_NL_ARG_DURATION,
    .flags = CMD_NL_SLOT_REQUIRED },
};

static const cmd_nl_example_t chat_hush_examples[] = {
  { .utterance  = "hush yourself for 5 minutes",
    .invocation = "/hush 5m" },
  { .utterance  = "be quiet for an hour",
    .invocation = "/hush 1h" },
};

static const cmd_nl_t chat_hush_nl = {
  .when          = "Someone asks you to be silent for a duration.",
  .syntax        = "/hush <duration>",
  .slots         = chat_hush_slots,
  .slot_count    = (uint8_t)(sizeof(chat_hush_slots)
                             / sizeof(chat_hush_slots[0])),
  .examples      = chat_hush_examples,
  .example_count = (uint8_t)(sizeof(chat_hush_examples)
                             / sizeof(chat_hush_examples[0])),
  .dispatch_text = "bot $bot hush",
};

static const cmd_decl_t bot_hush_decl = {
  .module      = "chat",
  .name        = "hush",
  .usage       = "bot <name> hush <duration>",
  .description = "Mute a chat bot's replies for a duration",
  .help_long   =
      "Silences the named bot's conversation for the given duration:\n"
      "replies (even when addressed directly), unprompted remarks and\n"
      "scheduled deliveries. Reminders and other due work are not lost;\n"
      "they arrive once the mute lapses. Typed commands still answer.\n"
      "A new hush replaces the old deadline rather than adding to it.\n"
      "\n"
      "<duration> is 30s, 5m, 2h, 1h30m, 1d, 1w, or bare seconds. The\n"
      "mute clears itself at the deadline; to lift it early,\n"
      "set kv bot.<name>.behavior.mute_until 0.\n"
      "\n"
      "Examples:\n"
      "  bot mybot hush 30m\n"
      "  bot mybot hush 2h",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_bot_hush,
  .parent_path = "bot",
  .arg_desc    = ad_bot_hush,
  .arg_count   = (uint8_t)(sizeof(ad_bot_hush) / sizeof(ad_bot_hush[0])),
  .nl          = &chat_hush_nl,
};

static const cmd_decl_t bot_refresh_prompts_decl = {
  .module      = "chat",
  .name        = "refresh_prompts",
  .usage       = "bot <name> refresh_prompts",
  .description = "Re-sync a chat bot's cached personality + interests",
  .help_long   =
      "Personality body and output contract are read fresh from disk on\n"
      "every reply, so edits to those files already take effect without\n"
      "this command. Use this after editing the personality file's\n"
      "'interests:' block, or to force bot.<name>.behavior.personality\n"
      "and bot.<name>.behavior.contract to be re-read. Re-parses the\n"
      "interests block and re-registers its topics for news gathering,\n"
      "then reports how many topics parsed — 'declared but none\n"
      "parsed' means the block has a syntax error.\n"
      "\n"
      "Example:\n"
      "  bot mybot refresh_prompts",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_bot_refresh_prompts,
  .parent_path = "bot",
};

bool
chatbot_cmds_register(void)
{
  if(cmd_register(&bot_hush_decl) != SUCCESS)
    return(FAIL);

  if(chatbot_dossiersweep_cmd_register() != SUCCESS)
    goto fail_dossiersweep;

  if(chatbot_show_verbs_register() != SUCCESS)
    goto fail_show_verbs;

  if(cmd_register(&bot_refresh_prompts_decl) != SUCCESS)
    goto fail_refresh_prompts;

  if(chatbot_deferred_register() != SUCCESS)
    goto fail_deferred;

  if(chatbot_pricewatch_register() != SUCCESS)
    goto fail_pricewatch;

  if(chatbot_reception_register() != SUCCESS)
    goto fail_reception;

  if(chatbot_channel_dossier_register() != SUCCESS)
    goto fail_channel_dossier;

  if(chatbot_remember_register() != SUCCESS)
    goto fail_remember;

  if(chatbot_optout_register() != SUCCESS)
    goto fail_optout;

  if(chatbot_look_register() != SUCCESS)
    goto fail_look;

  return(SUCCESS);

  // A registration failure here is CLAM_FATAL to the load, and the
  // daemon does not come up with a half-registered chat surface — so
  // these labels unwind what they can name and leave the rest to the
  // reclamation that runs before any mapping is dropped.
fail_look:
fail_optout:
fail_remember:
fail_channel_dossier:
fail_reception:
fail_pricewatch:
fail_deferred:
fail_refresh_prompts:
fail_show_verbs:
fail_dossiersweep:
  cmd_unregister_path("bot/hush");
  return(FAIL);
}

void
chatbot_cmds_unregister(void)
{
  // Deliberately empty. This plugin's command surface is Class A —
  // core reclaims every entry that names this mapping between deinit()
  // and dlclose. What actually blocks a chat unload is chatbot_driver
  // with bots bound to it, and that is PLIFE-8's to solve.
}
