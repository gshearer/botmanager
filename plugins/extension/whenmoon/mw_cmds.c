// botmanager — MIT
// /whenmoon mw + /show whenmoon mw operator verbs (MW-2).
//
// Wires the mw_* runtime ops into the unified command tree. Reply
// pattern follows the existing wm_show_orders_done shape:
// method_send (thread-safe, callable from the dispatch task thread)
// for multi-line output; cmd_reply for short single-line replies that
// always emit on the dispatch task.

#define WHENMOON_INTERNAL
#include "whenmoon.h"
#include "mw.h"
#include "dl_commands.h"
#include "exchange_api.h"
#include "namespace.h"
#include "method.h"
#include "cmd.h"
#include "common.h"

#include <stdio.h>
#include <string.h>

#define MW_CMD_TARGET_SZ  128

static const char *
mw_cmd_target(const cmd_ctx_t *ctx)
{
  if(ctx == NULL || ctx->msg == NULL)
    return(NULL);

  return(ctx->msg->channel[0] != '\0'
      ? ctx->msg->channel
      : ctx->msg->sender);
}

// ------------------------------------------------------------------ //
// /whenmoon mw                                                        //
// ------------------------------------------------------------------ //

static void
wm_cmd_whenmoon_mw_parent(const cmd_ctx_t *ctx)
{
  cmd_reply(ctx,
      "usage: whenmoon mw <enable|disable|global> <exchange|on|off>");
}

static void
wm_cmd_whenmoon_mw_enable(const cmd_ctx_t *ctx)
{
  const char *p;
  char        exch_tok[EXCHANGE_NAME_SZ] = {0};
  char        line[160];

  p = ctx->args != NULL ? ctx->args : "";

  if(!wm_dl_next_token(&p, exch_tok, sizeof(exch_tok)))
  {
    cmd_reply(ctx, "usage: whenmoon mw enable <exchange>");
    return;
  }

  if(mw_enable_exch(exch_tok) != SUCCESS)
  {
    snprintf(line, sizeof(line),
        "exchange '%s' not registered", exch_tok);
    cmd_reply(ctx, line);
    return;
  }

  snprintf(line, sizeof(line),
      "marketwatch enabled for %s", exch_tok);
  cmd_reply(ctx, line);
}

static void
wm_cmd_whenmoon_mw_disable(const cmd_ctx_t *ctx)
{
  const char *p;
  char        exch_tok[EXCHANGE_NAME_SZ] = {0};
  char        line[160];

  p = ctx->args != NULL ? ctx->args : "";

  if(!wm_dl_next_token(&p, exch_tok, sizeof(exch_tok)))
  {
    cmd_reply(ctx, "usage: whenmoon mw disable <exchange>");
    return;
  }

  if(mw_disable_exch(exch_tok) != SUCCESS)
  {
    snprintf(line, sizeof(line),
        "exchange '%s' not registered", exch_tok);
    cmd_reply(ctx, line);
    return;
  }

  snprintf(line, sizeof(line),
      "marketwatch disabled for %s", exch_tok);
  cmd_reply(ctx, line);
}

static void
wm_cmd_whenmoon_mw_global(const cmd_ctx_t *ctx)
{
  const char *p;
  char        arg_tok[16] = {0};
  bool        on;

  p = ctx->args != NULL ? ctx->args : "";

  if(!wm_dl_next_token(&p, arg_tok, sizeof(arg_tok)))
  {
    cmd_reply(ctx, "usage: whenmoon mw global <on|off>");
    return;
  }

  if(strcmp(arg_tok, "on") == 0 || strcmp(arg_tok, "enable") == 0
      || strcmp(arg_tok, "1") == 0)
    on = true;
  else if(strcmp(arg_tok, "off") == 0 || strcmp(arg_tok, "disable") == 0
      || strcmp(arg_tok, "0") == 0)
    on = false;
  else
  {
    cmd_reply(ctx, "expected 'on' or 'off'");
    return;
  }

  (void)mw_set_global_enabled(on);
  cmd_reply(ctx, on
      ? "marketwatch globally enabled"
      : "marketwatch globally disabled");
}

// ------------------------------------------------------------------ //
// /show whenmoon mw                                                   //
// ------------------------------------------------------------------ //

static void
wm_cmd_show_mw(const cmd_ctx_t *ctx)
{
  const char *p;
  const char *target;
  char        exch_tok[EXCHANGE_NAME_SZ] = {0};
  char        line[160];

  target = mw_cmd_target(ctx);

  if(target == NULL || target[0] == '\0' || ctx->msg->inst == NULL)
  {
    cmd_reply(ctx, "no reply target");
    return;
  }

  p = ctx->args != NULL ? ctx->args : "";

  if(wm_dl_next_token(&p, exch_tok, sizeof(exch_tok)))
  {
    if(mw_render_status_exch(ctx->msg->inst, target, exch_tok) != SUCCESS)
    {
      snprintf(line, sizeof(line),
          "exchange '%s' not registered", exch_tok);
      cmd_reply(ctx, line);
    }
    return;
  }

  mw_render_status(ctx->msg->inst, target);
}

// ------------------------------------------------------------------ //
// Registration                                                        //
// ------------------------------------------------------------------ //

static const cmd_decl_t whenmoon_mw_decl = {
  .module      = "whenmoon",
  .name        = "mw",
  .usage       = "whenmoon mw <enable|disable|global> ...",
  .description = "Marketwatch: poll exchanges for big price movers",
  .help_long   =
      "Marketwatch polls every pair an enabled exchange lists, at a set\n"
      "cadence, and emits an alert event when a pair turns hot (a large\n"
      "24-hour move, a fast short-term move, or unusual volume) and\n"
      "another when it cools. An exchange is polled only while both the\n"
      "global switch and its own switch are on; both are saved.\n"
      "\n"
      "  enable <exchange>    start polling one exchange\n"
      "  disable <exchange>   stop polling one exchange\n"
      "  global on|off        master switch; per-exchange switches kept\n"
      "\n"
      "Cadence and thresholds are operator settings under\n"
      "plugin.whenmoon.mw.<exchange>.* (poll_sec, 60 seconds by default).\n"
      "\n"
      "Examples:\n"
      "  whenmoon mw enable coinbase\n"
      "  whenmoon mw global off",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = wm_cmd_whenmoon_mw_parent,
  .parent_path = "whenmoon",
};

static const cmd_decl_t whenmoon_mw_enable_decl = {
  .module      = "whenmoon",
  .name        = "enable",
  .usage       = "whenmoon mw enable <exchange>",
  .description = "Start marketwatch polling one exchange",
  .help_long   =
      "Turns the exchange's marketwatch switch on and saves it. Polling\n"
      "starts now if the global switch is on, otherwise when it is turned\n"
      "on. Re-reads the exchange's poll_sec and alert thresholds, so run\n"
      "it again after changing them. Harmless if already enabled.\n"
      "\n"
      "Example:\n"
      "  whenmoon mw enable coinbase",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = wm_cmd_whenmoon_mw_enable,
  .parent_path = "whenmoon/mw",
};

static const cmd_decl_t whenmoon_mw_disable_decl = {
  .module      = "whenmoon",
  .name        = "disable",
  .usage       = "whenmoon mw disable <exchange>",
  .description = "Stop marketwatch polling one exchange",
  .help_long   =
      "Stops polling the exchange, forgets the pairs it was watching, and\n"
      "saves the switch as off. Harmless if already disabled.\n"
      "\n"
      "Example:\n"
      "  whenmoon mw disable coinbase",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = wm_cmd_whenmoon_mw_disable,
  .parent_path = "whenmoon/mw",
};

static const cmd_decl_t whenmoon_mw_global_decl = {
  .module      = "whenmoon",
  .name        = "global",
  .usage       = "whenmoon mw global <on|off>",
  .description = "Marketwatch master switch for every exchange",
  .help_long   =
      "off stops polling on every exchange; on resumes it on each exchange\n"
      "whose own switch is enabled. Per-exchange switches are left as they\n"
      "are, so on brings back the same set. Saved across restarts. on and\n"
      "off may also be written enable/disable or 1/0.\n"
      "\n"
      "Examples:\n"
      "  whenmoon mw global on\n"
      "  whenmoon mw global off",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = wm_cmd_whenmoon_mw_global,
  .parent_path = "whenmoon/mw",
};

static const cmd_decl_t show_whenmoon_mw_decl = {
  .module      = "whenmoon",
  .name        = "mw",
  .usage       = "show whenmoon mw [<exchange>]",
  .description = "Marketwatch status, or one exchange's top movers",
  .help_long   =
      "With no exchange: one summary row per exchange (switches, pairs\n"
      "watched, last poll). With an exchange: its settings and alert\n"
      "counts, then its top 10 pairs by 24-hour percent move and top 10\n"
      "by 24-hour trading volume.\n"
      "\n"
      "Examples:\n"
      "  show whenmoon mw\n"
      "  show whenmoon mw coinbase",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = wm_cmd_show_mw,
  .parent_path = "show/whenmoon",
};

bool
mw_cmds_register(void)
{
  // /whenmoon mw — state-changing parent.
  if(cmd_register(&whenmoon_mw_decl) != SUCCESS)
    return(FAIL);

  if(cmd_register(&whenmoon_mw_enable_decl) != SUCCESS)
    return(FAIL);

  if(cmd_register(&whenmoon_mw_disable_decl) != SUCCESS)
    return(FAIL);

  if(cmd_register(&whenmoon_mw_global_decl) != SUCCESS)
    return(FAIL);

  // /show whenmoon mw [<exch>] — observability.
  if(cmd_register(&show_whenmoon_mw_decl) != SUCCESS)
    return(FAIL);

  return(SUCCESS);
}
