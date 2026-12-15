// botmanager — MIT
// userquote command surface: `quote` (recall) with `add` / `del`
// subcommands. Registered globally so it works from any bot on any
// method. Recall is open to everyone; `add` requires a registered user;
// `del` requires a registered user at level >= 100 — all enforced by the
// command system's per-leaf group/level gate.

#define USERQUOTE_INTERNAL
#include "userquote.h"

#include "bot.h"
#include "colors.h"
#include "kv.h"
#include "namespace.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ------------------------------------------------------------------ //
// Helpers                                                             //
// ------------------------------------------------------------------ //

// Who is issuing the command: the authenticated username if identified,
// otherwise the protocol nickname (or raw sender as last resort).
static const char *
uq_caller(const cmd_ctx_t *ctx)
{
  if(ctx->username != NULL && ctx->username[0] != '\0')
    return(ctx->username);

  if(ctx->msg != NULL && ctx->msg->nickname[0] != '\0')
    return(ctx->msg->nickname);

  return((ctx->msg != NULL) ? ctx->msg->sender : "");
}

// Byte-truncate a string in place to at most `max` characters. Cosmetic
// bound only — multi-byte sequences are not split-aware, which is fine
// for a length cap that exists to stop pathological input.
static void
uq_truncate(char *s, uint32_t max)
{
  if(max > 0 && strlen(s) > max)
    s[max] = '\0';
}

// ------------------------------------------------------------------ //
// quote — recall                                                      //
// ------------------------------------------------------------------ //

static void
uq_cmd_recall(const cmd_ctx_t *ctx)
{
  namespace_t *ns = namespace_session_resolve(ctx);
  uq_quote_t   q;
  int64_t      id      = 0;
  bool         verbose = false;
  char         sayer[UQ_SAYER_SZ] = {0};
  char         line[UQ_QUOTE_SZ + 256];
  const char *p;

  if(ns == NULL)   // resolver already replied with "no namespace set"
    return;

  // Tokenise ctx->args: -v (verbose), -i[=| ]<id>, else first bare token
  // is the search key (sayer).
  p = (ctx->args != NULL) ? ctx->args : "";

  while(*p != '\0')
  {
    char tok[UQ_SAYER_SZ];
    size_t n = 0;

    while(*p == ' ' || *p == '\t') p++;

    while(*p != '\0' && *p != ' ' && *p != '\t' && n < sizeof(tok) - 1)
      tok[n++] = *p++;

    tok[n] = '\0';

    while(*p != '\0' && *p != ' ' && *p != '\t') p++;  // drop overflow

    if(tok[0] == '\0')
      continue;

    if(tok[0] == '-')
    {
      switch(tolower((unsigned char)tok[1]))
      {
        case 'v':
          verbose = true;
          break;

        case 'i':
          // -i=<id>, -i<id>, or -i <id>
          if(tok[2] == '=' || (tok[2] >= '0' && tok[2] <= '9'))
            id = (int64_t)strtoll(tok + (tok[2] == '=' ? 3 : 2), NULL, 10);
          else
          {
            while(*p == ' ' || *p == '\t') p++;
            id = (int64_t)strtoll(p, NULL, 10);
            while(*p != '\0' && *p != ' ' && *p != '\t') p++;
          }
          break;

        // No 'h': core answers a help flag before this handler runs
        // (CMD.md, "A handler never parses a help flag").
        default:
          break;
      }
    }

    else if(sayer[0] == '\0')
      snprintf(sayer, sizeof(sayer), "%s", tok);
  }

  if(!uq_db_get(ns->id, id, sayer, &q))
  {
    cmd_reply(ctx, "No matching quote. :~(");
    return;
  }

  if(verbose)
    snprintf(line, sizeof(line),
        CLR_GRAY "[#%" PRId64 "]" CLR_RESET " " CLR_CYAN "%s" CLR_RESET
        " quoted " CLR_CYAN "%s" CLR_RESET " on %s (last seen %s): %s",
        q.id, q.quoter[0] ? q.quoter : "someone",
        q.sayer[0] ? q.sayer : "someone",
        q.created, q.lastview, q.quote);

  else
    snprintf(line, sizeof(line),
        CLR_GRAY "[#%" PRId64 "]" CLR_RESET " %s", q.id, q.quote);

  cmd_reply(ctx, line);
}

// ------------------------------------------------------------------ //
// quote add                                                           //
// ------------------------------------------------------------------ //

static void
uq_cmd_add(const cmd_ctx_t *ctx)
{
  namespace_t *ns = namespace_session_resolve(ctx);
  const char  *method;
  const char  *channel;
  const char  *args;
  char         sayer[UQ_SAYER_SZ] = {0};
  char         quote[UQ_QUOTE_SZ] = {0};
  char         line[256];
  int64_t      id;

  if(ns == NULL)
    return;

  method  = (ctx->msg != NULL) ? method_inst_name(ctx->msg->inst) : NULL;
  channel = (ctx->msg != NULL) ? ctx->msg->channel : "";

  args = (ctx->args != NULL) ? ctx->args : "";
  while(*args == ' ' || *args == '\t') args++;

  if(*args == '\0')
  {
    // No arguments: immortalise the last line this bot witnessed here.
    bot_public_line_t ll;
    const char       *user;

    if(channel == NULL || channel[0] == '\0')
    {
      cmd_result_set(ctx, CMD_RESULT_REFUSED);
      cmd_reply(ctx, "usage: quote add <sayer> <text>  "
          "(the no-arg form only works in a channel)");
      return;
    }

    if(!bot_last_public_line(ctx->bot, ctx->msg->inst, channel, &ll))
    {
      cmd_reply(ctx, "I haven't seen anything quotable here yet. :~(");
      return;
    }

    // Resolve the speaker's nick to a username where possible.
    {
      char ubuf[NAMESPACE_USER_SZ];

      user = bot_identity_resolve(ctx->bot, ctx->msg->inst,
          ll.sender, NULL, ubuf, sizeof(ubuf)) ? ubuf : NULL;
      snprintf(sayer, sizeof(sayer), "%s",
          (user != NULL && user[0] != '\0') ? user : ll.nickname);
    }

    // Bound the witnessed text (up to METHOD_TEXT_SZ) so it always fits
    // alongside the "<nick> " prefix; a length cap is applied below too.
    {
      int room = (int)sizeof(quote) - (int)strlen(ll.nickname) - 8;

      if(room < 0)
        room = 0;

      if(ll.is_action)
        snprintf(quote, sizeof(quote), "* %s %.*s",
            ll.nickname, room, ll.text);
      else
        snprintf(quote, sizeof(quote), "<%s> %.*s",
            ll.nickname, room, ll.text);
    }
  }

  else
  {
    // Explicit: first whitespace-delimited token is the search key, the
    // remainder is the quote body (stored verbatim, as the user typed it).
    const char *sp = args;
    size_t      klen;

    while(*sp != '\0' && *sp != ' ' && *sp != '\t') sp++;
    klen = (size_t)(sp - args);

    if(klen == 0 || klen >= sizeof(sayer))
    {
      cmd_result_set(ctx, CMD_RESULT_REFUSED);
      cmd_reply(ctx, "usage: quote add <sayer> <text>");
      return;
    }

    memcpy(sayer, args, klen);
    sayer[klen] = '\0';

    while(*sp == ' ' || *sp == '\t') sp++;

    if(*sp == '\0')
    {
      cmd_result_set(ctx, CMD_RESULT_REFUSED);
      cmd_reply(ctx, "usage: quote add <sayer> <text>");
      return;
    }

    snprintf(quote, sizeof(quote), "%s", sp);
  }

  uq_truncate(sayer, (uint32_t)kv_get_uint(UQ_KV_MAX_SAYER));
  uq_truncate(quote, (uint32_t)kv_get_uint(UQ_KV_MAX_QUOTE));

  id = uq_db_add(ns->id, method != NULL ? method : "",
      channel != NULL ? channel : "", sayer, uq_caller(ctx), quote);

  if(id < 0)
  {
    cmd_result_set(ctx, CMD_RESULT_REFUSED);
    cmd_reply(ctx, "Failed to save the quote. :~(");
    return;
  }

  snprintf(line, sizeof(line),
      CLR_GREEN "Quote saved" CLR_RESET " as " CLR_GRAY "#%" PRId64
      CLR_RESET " (%s)", id, sayer);
  cmd_reply(ctx, line);
}

// ------------------------------------------------------------------ //
// quote del                                                           //
// ------------------------------------------------------------------ //

static void
uq_cmd_del(const cmd_ctx_t *ctx)
{
  namespace_t *ns = namespace_session_resolve(ctx);
  const char  *ids;
  char         line[128];
  int64_t      id;
  int          affected;

  if(ns == NULL)
    return;

  ids = (ctx->parsed != NULL && ctx->parsed->argc > 0)
      ? ctx->parsed->argv[0] : NULL;

  if(ids == NULL)
  {
    cmd_result_set(ctx, CMD_RESULT_REFUSED);
    cmd_reply(ctx, "usage: quote del <id>");
    return;
  }

  id       = (int64_t)strtoll(ids, NULL, 10);
  affected = uq_db_del(ns->id, id);

  if(affected < 0)
  {
    cmd_result_set(ctx, CMD_RESULT_REFUSED);
    cmd_reply(ctx, "Failed to delete the quote. :~(");
  }

  else if(affected == 0)
  {
    snprintf(line, sizeof(line), "No quote #%" PRId64 " here.", id);
    cmd_reply(ctx, line);
  }

  else
  {
    snprintf(line, sizeof(line),
        CLR_GREEN "Deleted" CLR_RESET " quote #%" PRId64 ".", id);
    cmd_reply(ctx, line);
  }
}

// ------------------------------------------------------------------ //
// quote merge                                                         //
// ------------------------------------------------------------------ //

static void
uq_cmd_merge(const cmd_ctx_t *ctx)
{
  namespace_t *ns = namespace_session_resolve(ctx);
  char         from[UQ_SAYER_SZ];
  char         to[UQ_SAYER_SZ];
  char         line[64 + 2 * UQ_SAYER_SZ];
  int64_t      moved;

  if(ns == NULL)
    return;

  if(ctx->parsed == NULL || ctx->parsed->argc < 2)
  {
    cmd_result_set(ctx, CMD_RESULT_REFUSED);
    cmd_reply(ctx, "usage: quote merge <from> <to>");
    return;
  }

  // uq_merge_args bounds both to UQ_SAYER_SZ - 1, so neither copy cuts.
  strlcpy(from, ctx->parsed->argv[0], sizeof(from));
  strlcpy(to, ctx->parsed->argv[1], sizeof(to));

  // The new name is stored, so it meets the same bound `add` applies.
  uq_truncate(to, (uint32_t)kv_get_uint(UQ_KV_MAX_SAYER));

  if(strcmp(from, to) == 0)
  {
    cmd_result_set(ctx, CMD_RESULT_REFUSED);
    cmd_reply(ctx, "Those are the same name.");
    return;
  }

  moved = uq_db_merge(ns->id, from, to);

  if(moved < 0)
  {
    cmd_result_set(ctx, CMD_RESULT_REFUSED);
    cmd_reply(ctx, "Failed to merge the quotes. :~(");
  }

  else if(moved == 0)
  {
    snprintf(line, sizeof(line), "No quotes saved under %s here.", from);
    cmd_reply(ctx, line);
  }

  else
  {
    snprintf(line, sizeof(line),
        CLR_GREEN "Merged" CLR_RESET " %" PRId64 " quote%s from "
        CLR_CYAN "%s" CLR_RESET " into " CLR_CYAN "%s" CLR_RESET ".",
        moved, moved == 1 ? "" : "s", from, to);
    cmd_reply(ctx, line);
  }
}

// ------------------------------------------------------------------ //
// Registration                                                        //
// ------------------------------------------------------------------ //

// NL hint: let the chat bridge route "what did X say" to a recall.
static const cmd_nl_slot_t uq_recall_slots[] = {
  { .name = "sayer", .type = CMD_NL_ARG_NICK, .flags = CMD_NL_SLOT_OPTIONAL },
};

static const cmd_nl_example_t uq_recall_examples[] = {
  { .utterance = "quote doc", .invocation = "/quote doc" },
  { .utterance = "what did hawken say?", .invocation = "/quote hawken" },
};

static const cmd_nl_t uq_recall_nl = {
  .when          = "User wants to recall a saved quote, optionally by who said it.",
  .syntax        = "/quote [sayer]",
  .slots         = uq_recall_slots,
  .slot_count    = (uint8_t)(sizeof(uq_recall_slots) / sizeof(uq_recall_slots[0])),
  .examples      = uq_recall_examples,
  .example_count = (uint8_t)(sizeof(uq_recall_examples) / sizeof(uq_recall_examples[0])),
};

static const cmd_arg_desc_t uq_del_args[] = {
  { "id", CMD_ARG_DIGITS, CMD_ARG_REQUIRED, 18, NULL },
};

static const cmd_decl_t quote_decl = {
  .module      = "userquote",
  .name        = "quote",
  .usage       = "quote [-v] [-i <id>] [sayer]",
  .description = "Recall a saved quote (least-recently-seen first)",
  .help_long   = "Show a quote from this namespace's quote book. Each recall\n"
                 "picks the quote shown least recently, so repeating it cycles\n"
                 "through the book.\n"
                 "\n"
                 "  quote               the next quote from the whole book\n"
                 "  quote <sayer>       the next quote saved under that name\n"
                 "                      (exact name, any case)\n"
                 "  quote -i <id>       that one quote, by its number\n"
                 "  quote -v ...        also say who saved it, when, and when\n"
                 "                      it was last shown\n"
                 "  quote add ...       save a quote (see help quote add)\n"
                 "  quote del <id>      delete one\n"
                 "  quote merge <a> <b> re-file a's quotes under b\n"
                 "  \" ...               short form of quote\n"
                 "\n"
                 "Examples:\n"
                 "  quote\n"
                 "  quote hawken\n"
                 "  quote -v -i 1234",
  .group       = NAMESPACE_GROUP_EVERYONE,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = uq_cmd_recall,
  .abbrev      = "\"",
  .nl          = &uq_recall_nl,
};

static const cmd_decl_t quote_add_decl = {
  .module      = "userquote",
  .name        = "add",
  .usage       = "quote add [<sayer> <text>]",
  .description = "Save a quote, or the last thing said in the channel",
  .help_long   =
      "Save a quote to this namespace's quote book.\n"
      "\n"
      "  quote add <sayer> <text>   save the text under the name <sayer>,\n"
      "                             which is what quote <sayer> looks up\n"
      "  quote add                  save the last line said in this channel,\n"
      "                             under whoever said it\n"
      "\n"
      "The bare form works only in a channel the bot has heard someone\n"
      "speak in. You must be identified. The reply gives the new quote's\n"
      "number. Very long quotes are cut short.\n"
      "\n"
      "Examples:\n"
      "  quote add hawken I never said that\n"
      "  quote add",
  .group       = NAMESPACE_GROUP_USER,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = uq_cmd_add,
  .parent_path = "quote",
};

static const cmd_decl_t quote_del_decl = {
  .module      = "userquote",
  .name        = "del",
  .usage       = "quote del <id>",
  .description = "Delete a quote by id",
  .help_long   = "Delete one quote from this namespace's book by its number\n"
                 "(quote -v shows it). Needs an identified user at level 100\n"
                 "or higher.\n"
                 "\n"
                 "Example:\n"
                 "  quote del 1234",
  .group       = NAMESPACE_GROUP_USER,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = uq_cmd_del,
  .parent_path = "quote",
  .arg_desc    = uq_del_args,
  .arg_count   = 1,
};

static const cmd_arg_desc_t uq_merge_args[] = {
  { "from", CMD_ARG_NONE, CMD_ARG_REQUIRED, UQ_SAYER_SZ - 1, NULL },
  { "to",   CMD_ARG_NONE, CMD_ARG_REQUIRED, UQ_SAYER_SZ - 1, NULL },
};

static const cmd_decl_t quote_merge_decl = {
  .module      = "userquote",
  .name        = "merge",
  .usage       = "quote merge <from> <to>",
  .description = "Re-file every quote under one name to another",
  .help_long   = "Rename a sayer in this namespace's quote book: every quote\n"
                 "saved under <from> (exact name, any case) is saved under\n"
                 "<to> instead. If <to> already has quotes, the two sets\n"
                 "become one. Needs an identified user at level 100 or higher.\n"
                 "\n"
                 "Examples:\n"
                 "  quote merge hawken_ hawken\n"
                 "  quote merge Doc doc",
  .group       = NAMESPACE_GROUP_USER,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = uq_cmd_merge,
  .parent_path = "quote",
  .arg_desc    = uq_merge_args,
  .arg_count   = 2,
};

bool
uq_commands_register(void)
{
  // Root: recall. Alias `"` mirrors the old quotebot muscle memory.
  if(cmd_register(&quote_decl) != SUCCESS)
    return(FAIL);

  // quote add — registered users, any level.
  if(cmd_register(&quote_add_decl) != SUCCESS)
    return(FAIL);

  // quote del — registered users at level >= 100.
  if(cmd_register(&quote_del_decl) != SUCCESS)
    return(FAIL);

  // quote merge — rewrites many rows at once, so the same bar as del.
  if(cmd_register(&quote_merge_decl) != SUCCESS)
    return(FAIL);

  // `show quotes` hangs off the observability root, not off `quote`.
  if(uq_show_register() != SUCCESS)
    return(FAIL);

  return(SUCCESS);
}

// One path takes the whole book: `quote` and its `add` / `del` leaves,
// freed depth-first. The bare names that used to make this ambiguous are
// no longer what we address the tree by.
void
uq_commands_unregister(void)
{
  cmd_unregister_path("quote");
  uq_show_unregister();
}
