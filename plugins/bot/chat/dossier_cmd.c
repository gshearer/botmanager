// botmanager — MIT
// Chat-plugin admin commands for dossiers: /bot <name> dossiersweep + /dossier.

#define CHATBOT_INTERNAL
#include "chatbot.h"

#include "memory.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// /bot <name> dossiersweep — synchronous fact-extraction sweep

// Synchronous fact-extraction sweep. Registered as a kind-filtered
// child of "bot" so invocation is:
//   /bot <name> dossiersweep            (or abbreviated "dsweep")
// The kind_filter restricts dispatch to chat-kind bots; other kinds
// get "unknown verb" from the unified dispatcher.
static void
llm_verb_dossiersweep(const cmd_ctx_t *ctx)
{
  bot_inst_t *bot = ctx->bot;

  namespace_t *ns = bot_get_namespace(bot);
  long ms;
  char buf[160];
  size_t n;
  struct timespec t0, t1;
  extract_outcome_t why;
  const char *skip = NULL;

  if(ns == NULL) { cmd_reply(ctx, "bot has no namespace bound"); return; }

  clock_gettime(CLOCK_MONOTONIC, &t0);
  n = extract_run_once(bot_inst_name(bot), ns->id, &why);
  clock_gettime(CLOCK_MONOTONIC, &t1);

  switch(why)
  {
    case EXTRACT_RAN:          break;
    case EXTRACT_NOT_READY:    skip = "the extractor is not running"; break;
    case EXTRACT_DISABLED:
      skip = "behavior.fact_extract.enabled is off for this bot"; break;
    case EXTRACT_RATE_LIMITED:
      skip = "behavior.fact_extract.max_per_hour is reached"; break;
    case EXTRACT_NOTHING_NEW:  skip = "nothing new has been said"; break;
    case EXTRACT_NO_MODEL:     skip = "the bot has no chat model"; break;
  }

  if(skip != NULL)
  {
    snprintf(buf, sizeof(buf), "no sweep: %s", skip);
    cmd_reply(ctx, buf);
    return;
  }

  ms = (t1.tv_sec - t0.tv_sec) * 1000
          + (t1.tv_nsec - t0.tv_nsec) / 1000000;

  snprintf(buf, sizeof(buf),
      "extracted %zu fact%s (elapsed %ldms)",
      n, n == 1 ? "" : "s", ms);
  cmd_reply(ctx, buf);
}

static const cmd_decl_t bot_dossiersweep_decl = {
  .module      = "llm",
  .name        = "dossiersweep",
  .usage       = "bot <name> dossiersweep",
  .description = "Fire one LLM fact-extraction sweep for this bot now",
  .help_long   =
      "Reads the conversation this bot has logged since its last sweep\n"
      "and asks its chat model what the people in it said about\n"
      "themselves, now rather than on the schedule. Waits for the model\n"
      "and reports how many facts it wrote and how long it took. When\n"
      "there is no sweep to run it says why: extraction off for the bot\n"
      "(behavior.fact_extract.enabled), the hourly limit reached\n"
      "(behavior.fact_extract.max_per_hour), or nothing new said.\n"
      "\n"
      "Example:\n"
      "  bot mybot dossiersweep",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = llm_verb_dossiersweep,
  .parent_path = "bot",
  .abbrev      = "dsweep",
};

// Kind-agnostic (kind_filter NULL): a kind_filter names method kinds,
// and a fact sweep is the mind's work, not any one method's.
bool
chatbot_dossiersweep_cmd_register(void)
{
  if(cmd_register(&bot_dossiersweep_decl) != SUCCESS)
    return(FAIL);

  return(SUCCESS);
}

// /dossier admin mutators (merge, split, fact set, fact del)

static const cmd_arg_desc_t ad_dossier_merge[] =
{
  { "bot",      CMD_ARG_ALNUM, CMD_ARG_REQUIRED,                BOT_NAME_SZ - 1,       NULL },
  { "username", CMD_ARG_ALNUM, CMD_ARG_REQUIRED,                NAMESPACE_USER_SZ - 1, NULL },
  { "ids",      CMD_ARG_NONE,  CMD_ARG_REQUIRED | CMD_ARG_REST, 0,                     NULL },
};

static const cmd_arg_desc_t ad_dossier_split[] =
{
  { "signature_id", CMD_ARG_DIGITS, CMD_ARG_REQUIRED, 20, NULL },
};

static const cmd_arg_desc_t ad_dossier_fact_set[] =
{
  { "dossier_id", CMD_ARG_DIGITS, CMD_ARG_REQUIRED, 20,                  NULL },
  { "kind",       CMD_ARG_ALNUM,  CMD_ARG_REQUIRED, 32,                  NULL },
  { "key",        CMD_ARG_NONE,   CMD_ARG_REQUIRED, MEM_FACT_KEY_SZ - 1, NULL },
  { "value",      CMD_ARG_NONE,   CMD_ARG_REQUIRED, 0,                   NULL },
  { "conf",       CMD_ARG_NONE,   CMD_ARG_OPTIONAL, 16,                  NULL },
};

static const cmd_arg_desc_t ad_dossier_fact_del[] =
{
  { "fact_id", CMD_ARG_DIGITS, CMD_ARG_REQUIRED, 20, NULL },
};

// /dossier (root) — subcommand listing

static void
cmd_dossier_root(const cmd_ctx_t *ctx)
{
  cmd_reply(ctx, "dossier: merge | split | fact | channel");
}

// /dossier merge <bot> <username> <id> [<id>...]

static size_t
parse_ids(const char *s, dossier_id_t *out, size_t max)
{
  size_t n = 0;

  while(*s != '\0' && n < max)
  {
    char *endp;
    long long v;

    while(*s == ' ' || *s == '\t') s++;
    if(*s == '\0') break;

    endp = NULL;
    v = strtoll(s, &endp, 10);

    if(endp == s || v <= 0) return(0);

    out[n++] = (dossier_id_t)v;
    s = endp;
  }

  // More ids than `out` holds is a refusal, never a quiet cut: a merge
  // that dropped the tail would report success for work it never did.
  while(*s == ' ' || *s == '\t') s++;

  if(*s != '\0')
    return(0);

  return(n);
}

static void
cmd_dossier_merge(const cmd_ctx_t *ctx)
{
  const char *arg_bot  = ctx->parsed->argv[0];
  const char *username = ctx->parsed->argv[1];

  bot_inst_t *bot = bot_find(arg_bot);
  char buf[128];
  dossier_id_t survivor;
  dossier_id_t ids[32];
  size_t n;
  uint32_t user_id;
  namespace_t *ns;

  if(bot == NULL)
  {
    char buf[BOT_NAME_SZ + 32];

    snprintf(buf, sizeof(buf), "bot not found: %s", arg_bot);
    cmd_reply(ctx, buf);
    return;
  }

  ns = bot_get_namespace(bot);

  if(ns == NULL) { cmd_reply(ctx, "bot has no namespace bound"); return; }

  user_id = namespace_user_id(ns, username);

  if(user_id == 0) { cmd_reply(ctx, "user not found"); return; }

  n = parse_ids(ctx->parsed->argv[2], ids,
      sizeof(ids) / sizeof(ids[0]));

  if(n < 1)
  {
    cmd_result_set(ctx, CMD_RESULT_REFUSED);
    cmd_reply(ctx,
        "usage: dossier merge <bot> <username> <id> [<id>...]"
        " (at most 32 ids)");
    return;
  }

  survivor = ids[0];

  // The user comes from <bot>'s namespace, so the survivor must live
  // there too — dossier_merge holds the absorbed ids to the survivor's
  // namespace, but nothing else held the survivor to <bot>'s, and a
  // foreign survivor would be handed this namespace's user.
  {
    dossier_info_t info;

    if(dossier_get(survivor, &info) != SUCCESS || info.ns_id != ns->id)
    {
      cmd_result_set(ctx, CMD_RESULT_REFUSED);
      snprintf(buf, sizeof(buf),
          "dossier %" PRId64 " is not in %s's namespace",
          (int64_t)survivor, arg_bot);
      cmd_reply(ctx, buf);
      return;
    }
  }

  if(n > 1)
  {
    if(dossier_merge(survivor, &ids[1], n - 1) != SUCCESS)
    {
      cmd_reply(ctx, "merge failed (see logs)");
      return;
    }
  }

  if(dossier_set_user(survivor, (int)user_id) != SUCCESS)
  {
    cmd_reply(ctx,
        "merged, but failed to attach user_id (see logs)");
    return;
  }

  snprintf(buf, sizeof(buf),
      "merged %zu dossier%s into %" PRId64 " and attached to %s (user_id=%u)",
      n - 1, (n - 1) == 1 ? "" : "s", (int64_t)survivor, username, user_id);
  cmd_reply(ctx, buf);
}

// /dossier split <signature_id>

static void
cmd_dossier_split(const cmd_ctx_t *ctx)
{
  int64_t sig_id = strtoll(ctx->parsed->argv[0], NULL, 10);
  dossier_id_t new_id = 0;
  char buf[128];

  if(dossier_split_signature(sig_id, &new_id) != SUCCESS)
  {
    cmd_reply(ctx,
        "split failed: signature not found, or source would be left empty");
    return;
  }

  snprintf(buf, sizeof(buf),
      "signature %" PRId64 " detached into new dossier %" PRId64
      " (facts not migrated)",
      sig_id, (int64_t)new_id);
  cmd_reply(ctx, buf);
}

// /dossier fact — container + set + del
//
// Admin-seed facts directly onto a dossier, bypassing the LLM extractor.
// Mirrors /user fact set but keyed on dossier_id, with source stamped
// "admin_seed" and merge policy REPLACE so an explicit admin write
// overrides whatever the extractor produced.

static void
cmd_dossier_fact_root(const cmd_ctx_t *ctx)
{
  cmd_reply(ctx, "dossier fact: set | del");
}

static void
cmd_dossier_fact_set(const cmd_ctx_t *ctx)
{
  dossier_id_t did =
      (dossier_id_t)strtoll(ctx->parsed->argv[0], NULL, 10);
  char ack[128];
  mem_dossier_fact_t f;
  float conf;
  mem_fact_kind_t k;
  dossier_info_t info;

  if(did <= 0)
  {
    cmd_reply(ctx, "error: dossier_id must be a positive integer");
    return;
  }

  if(dossier_get(did, &info) != SUCCESS)
  {
    cmd_reply(ctx, "error: dossier not found");
    return;
  }

  if(memory_kind_from_name(ctx->parsed->argv[1], &k) != SUCCESS)
  {
    cmd_reply(ctx,
        "error: kind must be"
        " preference|attribute|relation|event|opinion|freeform");
    return;
  }

  conf = 1.0f;

  // A confidence that does not parse, or falls outside (0, 1], is
  // refused rather than read as 1.0: "0.9x" or "high" must not be
  // stored as full confidence under the admin's name.
  if(ctx->parsed->argc >= 5)
  {
    char  *endp = NULL;
    double v    = strtod(ctx->parsed->argv[4], &endp);

    if(endp == ctx->parsed->argv[4] || *endp != '\0'
        || !(v > 0.0 && v <= 1.0))
    {
      cmd_result_set(ctx, CMD_RESULT_REFUSED);
      cmd_reply(ctx, "error: conf must be a number above 0 and at most 1");
      return;
    }

    conf = (float)v;
  }

  memset(&f, 0, sizeof(f));
  f.dossier_id = did;
  f.kind       = k;
  snprintf(f.fact_key,   sizeof(f.fact_key),   "%s", ctx->parsed->argv[2]);
  snprintf(f.fact_value, sizeof(f.fact_value), "%s", ctx->parsed->argv[3]);
  snprintf(f.source,     sizeof(f.source),     "admin_seed");
  f.confidence = conf;

  if(memory_upsert_dossier_fact(&f, MEM_MERGE_REPLACE) != SUCCESS)
  {
    cmd_reply(ctx, "error: upsert failed (see logs)");
    return;
  }

  snprintf(ack, sizeof(ack),
      "ok: fact set on dossier %" PRId64 " (conf=%.2f)",
      (int64_t)did, conf);
  cmd_reply(ctx, ack);
}

static void
cmd_dossier_fact_del(const cmd_ctx_t *ctx)
{
  int64_t fid = strtoll(ctx->parsed->argv[0], NULL, 10);

  if(fid <= 0)
  {
    cmd_reply(ctx, "error: fact_id must be a positive integer");
    return;
  }

  if(memory_forget_dossier_fact(fid) != SUCCESS)
  {
    cmd_reply(ctx,
        "error: delete failed (fact not found or db error)");
    return;
  }

  cmd_reply(ctx, "ok: fact deleted");
}

// Registration

static const cmd_decl_t dossier_decl = {
  .module      = "dossier",
  .name        = "dossier",
  .usage       = "dossier <merge|split|fact|channel> ...",
  .description = "Correct what the bots know about people and channels",
  .help_long   = "A dossier is everything the bots have gathered about one\n"
                 "person in a namespace: the nick/user/host signatures\n"
                 "they were seen under, and facts about them. These\n"
                 "commands correct it by hand:\n"
                 "\n"
                 "  merge    fold several dossiers into one, owned by a user\n"
                 "  split    move one signature out into a new dossier\n"
                 "  fact     set or delete a single fact\n"
                 "  channel  correct a channel's dossier\n"
                 "\n"
                 "'show dossier' lists and details them.",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_dossier_root,
};

static const cmd_decl_t dossier_merge_decl = {
  .module      = "dossier",
  .name        = "merge",
  .usage       = "dossier merge <bot> <username> <id> [<id>...]",
  .description = "Merge dossiers into the first id and attach to user",
  .help_long   =
      "The first id survives: the rest are folded into it, and it is\n"
      "then attached to <username>, the account in <bot>'s namespace.\n"
      "With one id it only attaches. The ids being merged must share\n"
      "the survivor's namespace, which should be <bot>'s; at most 32\n"
      "ids. 'show dossiers candidates' suggests which to merge.\n"
      "\n"
      "Example:\n"
      "  dossier merge mybot alice 42 57 103",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_dossier_merge,
  .parent_path = "dossier",
  .abbrev      = "m",
  .arg_desc    = ad_dossier_merge,
  .arg_count   = (uint8_t)(sizeof(ad_dossier_merge)
                 / sizeof(ad_dossier_merge[0])),
};

static const cmd_decl_t dossier_split_decl = {
  .module      = "dossier",
  .name        = "split",
  .usage       = "dossier split <signature_id>",
  .description = "Detach a signature into a new dossier (facts not migrated)",
  .help_long   =
      "Moves one signature (a nick/user/host the bots saw) out of its\n"
      "dossier into a brand-new one in the same namespace, with the\n"
      "same label. Facts stay on the original, since nothing records\n"
      "which signature they came from. The original must keep at least\n"
      "one signature.\n"
      "\n"
      "Example:\n"
      "  dossier split 318",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_dossier_split,
  .parent_path = "dossier",
  .arg_desc    = ad_dossier_split,
  .arg_count   = (uint8_t)(sizeof(ad_dossier_split)
                 / sizeof(ad_dossier_split[0])),
};

static const cmd_decl_t dossier_fact_decl = {
  .module      = "dossier",
  .name        = "fact",
  .usage       = "dossier fact <set|del> ...",
  .description = "Set or delete one fact on a dossier",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_dossier_fact_root,
  .parent_path = "dossier",
};

static const cmd_decl_t dossier_fact_set_decl = {
  .module      = "dossier",
  .name        = "set",
  .usage       = "dossier fact set <dossier_id> <kind> <key> <value> [conf]",
  .description = "Admin-seed a fact on a dossier (source=admin_seed)",
  .help_long   =
      "Writes one fact onto a dossier by hand. It overwrites whatever\n"
      "is stored under the same dossier, kind and key, and it outranks\n"
      "anything the bots learn or the person states with 'remember',\n"
      "whatever its confidence; it never decays. Bots use it the next\n"
      "time the person comes up. Chores that act only on what a person\n"
      "said themselves (birthday wishes, follow-ups) ignore it.\n"
      "\n"
      "  dossier_id  from 'show dossier' or 'show dossiers candidates'\n"
      "  kind        preference | attribute | relation | event |\n"
      "              opinion | freeform\n"
      "  key         short stable name (pronouns, hometown, employer)\n"
      "  value       one word, or quoted if it has spaces\n"
      "  conf        confidence 0.0-1.0, default 1.0 (out of range\n"
      "              is read as 1.0)\n"
      "\n"
      "Examples:\n"
      "  dossier fact set 42 attribute pronouns she/her\n"
      "  dossier fact set 42 preference favorite_editor neovim 0.9\n"
      "  dossier fact set 17 relation employer \"ACME Corp\"",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_dossier_fact_set,
  .parent_path = "dossier/fact",
  .abbrev      = "s",
  .arg_desc    = ad_dossier_fact_set,
  .arg_count   = (uint8_t)(sizeof(ad_dossier_fact_set)
                 / sizeof(ad_dossier_fact_set[0])),
};

static const cmd_decl_t dossier_fact_del_decl = {
  .module      = "dossier",
  .name        = "del",
  .usage       = "dossier fact del <fact_id>",
  .description = "Delete a dossier-fact by id",
  .help_long   =
      "Deletes one fact by its own id — not the dossier's id. The\n"
      "fact ids are the #numbers 'show dossier <id>' prints beside\n"
      "each fact.\n"
      "\n"
      "Example:\n"
      "  dossier fact del 312",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_dossier_fact_del,
  .parent_path = "dossier/fact",
  .abbrev      = "d",
  .arg_desc    = ad_dossier_fact_del,
  .arg_count   = (uint8_t)(sizeof(ad_dossier_fact_del)
                 / sizeof(ad_dossier_fact_del[0])),
};

void
dossier_register_commands(void)
{
  // /dossier (container)
  cmd_register(&dossier_decl);
  cmd_register(&dossier_merge_decl);
  cmd_register(&dossier_split_decl);

  // /dossier fact (container)
  cmd_register(&dossier_fact_decl);
  cmd_register(&dossier_fact_set_decl);
  cmd_register(&dossier_fact_del_decl);

  // /show dossiers + /show dossiers candidates (implemented in
  // dossier_show.c — delegated so candidates rendering stays next to
  // the rest of the dossier read paths).
  dossier_show_register_candidates();
}
