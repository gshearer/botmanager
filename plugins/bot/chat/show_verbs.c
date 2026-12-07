// botmanager — MIT
// /show bot <name> <verb> handlers for chat-kind bots (summary, personas, …).

#define CHATBOT_INTERNAL
#include "chatbot.h"
#include "colors.h"
#include "db.h"
#include "dispatch.h"
#include "inference.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

// ---- /show bot <name> (kind summary) -----------------------------------
//
// One summary for the whole bot. PTREE-6 fused the chat and command
// drivers into a single `text` kind, so there is exactly one :default
// sentinel for it — two would collide in the registry. The command-half
// rows come from dispatch.c; the conversational rows are below, led by
// the toggle that says whether they mean anything.

static void
verb_text_summary(const cmd_ctx_t *ctx, bot_inst_t *bot, const char *rest)
{
  const char *nl;
  const char *nl_state = "disabled";
  const char *aka;
  const char *model;
  uint64_t mute_until;
  time_t now;
  uint32_t in_flight;
  const char *pname;
  bool converses;
  char line[512];
  const char *name;

  (void)rest;

  name = bot_inst_name(bot);

  // This verb is the `:default` under show/bot, so it is what `/show bot
  // <name>` renders — it has to name the bot it is describing. The kind
  // is parenthetical: every bot has this same mind.
  snprintf(line, sizeof(line),
      CLR_BOLD "%s" CLR_RESET " " CLR_GRAY "(chat bot)" CLR_RESET, name);
  cmd_reply(ctx, line);

  // Command half: dispatch counters, activity, bound namespace.
  text_dispatch_summary(ctx, bot);

  // Bound methods: the kinds, which is what the bot can actually do.
  {
    char kinds[BOT_METHOD_KINDS_SZ];

    if(bot_method_kinds(bot, kinds, sizeof(kinds)) == 0)
      snprintf(kinds, sizeof(kinds), CLR_GRAY "(none)" CLR_RESET);

    snprintf(line, sizeof(line), "  methods:     %u  %s",
        bot_method_count(bot), kinds);
    cmd_reply(ctx, line);
  }

  // Other names it answers to. Only rendered when set — a bot that
  // answers to its nick alone has nothing to say here.
  aka = kv_get_bot_str(name, "aka");

  if(aka != NULL && aka[0] != '\0')
  {
    snprintf(line, sizeof(line), "  aka:         %s", aka);
    cmd_reply(ctx, line);
  }

  // Conversational half. Everything below this row is inert when the
  // toggle is off, so say so plainly rather than printing a persona and
  // a model the bot will never use.
  converses = (kv_get_bot_uint(name, "behavior.chat.enabled") != 0);

  snprintf(line, sizeof(line), "  converse:    %s",
      converses ? CLR_GREEN "enabled" CLR_RESET
                : CLR_GRAY "disabled (command-only)" CLR_RESET);
  cmd_reply(ctx, line);

  // Active persona.
  pname = kv_get_bot_str(name, "behavior.personality");
  if(pname != NULL && pname[0] != '\0')
  {
    chatbot_personality_t p = {0};
    if(chatbot_personality_read(pname, &p) == SUCCESS)
    {
      snprintf(line, sizeof(line),
          "  persona:     " CLR_BOLD "%s" CLR_RESET " v%d  %s",
          p.name, p.version, p.description);
      cmd_reply(ctx, line);
      chatbot_personality_free(&p);
    }

    else
    {
      snprintf(line, sizeof(line),
          "  persona:     " CLR_BOLD "%s" CLR_RESET
          " " CLR_YELLOW "(not loaded)" CLR_RESET, pname);
      cmd_reply(ctx, line);
    }
  }

  else
    cmd_reply(ctx, "  persona:     " CLR_GRAY "(none)" CLR_RESET);

  // In-flight replies.
  in_flight = chatbot_inflight_get((chatbot_state_t *)bot_get_handle(bot));
  snprintf(line, sizeof(line), "  in_flight:   %u", in_flight);
  cmd_reply(ctx, line);

  // Mute state.
  mute_until = kv_get_bot_uint(name, "behavior.mute_until");
  now = time(NULL);
  if(mute_until > (uint64_t)now)
  {
    long secs = (long)(mute_until - (uint64_t)now);
    snprintf(line, sizeof(line),
        "  mute:        " CLR_YELLOW "muted" CLR_RESET " (%lds remaining)",
        secs);
  }

  else
    snprintf(line, sizeof(line),
        "  mute:        " CLR_GREEN "open" CLR_RESET);
  cmd_reply(ctx, line);

  // Interject probability.
  snprintf(line, sizeof(line), "  verbosity:   %lu  (interject_prob)",
      (unsigned long)kv_get_bot_uint(name, "behavior.speak.interject_prob"));
  cmd_reply(ctx, line);

  // Chat model.
  model = kv_get_bot_str(name, "chat_model");
  snprintf(line, sizeof(line), "  chat_model:  %s",
      (model && model[0]) ? model : "(default)");
  cmd_reply(ctx, line);

  // NL bridge.
  nl = kv_get_bot_str(name, "behavior.nl_bridge_cmds");

  if(nl == NULL || nl[0] == '\0')
    ; // nl_state stays "disabled"
  else if(strcmp(nl, "*") == 0)
    nl_state = "enabled (all NL-capable)";
  else
    nl_state = nl;

  snprintf(line, sizeof(line), "  nl_bridge:   %s", nl_state);
  cmd_reply(ctx, line);
}

// ---- /show bot <name> model -------------------------------------------
//
// Single-line report of the LLM bound to this bot: bot.<name>.chat_model
// when set, otherwise llm.default_chat_model. Everyone-gated so the NL
// bridge can route "what LLM are you?" here and the bot can speak a
// factual answer rather than confabulating. The full `llm` summary
// already shows this alongside other state; this verb exists so the
// NL bridge has a narrow, non-admin entry point.

static void
verb_model(const cmd_ctx_t *ctx, bot_inst_t *bot, const char *rest)
{
  const char *model;
  const char *name;
  char        line[256];

  (void)rest;

  name = bot_inst_name(bot);

  model = kv_get_bot_str(name, "chat_model");

  if(model == NULL || model[0] == '\0')
    model = kv_get_str("llm.default_chat_model");

  if(model == NULL || model[0] == '\0')
  {
    cmd_reply(ctx, "no model configured");
    return;
  }

  snprintf(line, sizeof(line), "%s", model);
  cmd_reply(ctx, line);
}

// ---- /show bot <name> llm personas -------------------------------------

static void
verb_llm_personas(const cmd_ctx_t *ctx, bot_inst_t *bot, const char *rest)
{
  const char *active;
  const char *name;

  (void)rest;

  name = bot_inst_name(bot);
  active = kv_get_bot_str(name, "behavior.personality");

  if(active == NULL || active[0] == '\0')
    cmd_reply(ctx, "  " CLR_GRAY "(no active persona)" CLR_RESET);

  else
  {
    chatbot_personality_t p = {0};
    char line[512];
    if(chatbot_personality_read(active, &p) == SUCCESS)
    {
      snprintf(line, sizeof(line),
          "  " CLR_BOLD "%s" CLR_RESET " v%d  %s  " CLR_GREEN "(active)" CLR_RESET,
          p.name, p.version, p.description);
      cmd_reply(ctx, line);
      chatbot_personality_free(&p);
    }

    else
    {
      snprintf(line, sizeof(line),
          "  " CLR_BOLD "%s" CLR_RESET
          " " CLR_YELLOW "(not loaded)" CLR_RESET " " CLR_GREEN "(active)" CLR_RESET,
          active);
      cmd_reply(ctx, line);
    }
  }

  cmd_reply(ctx,
      CLR_GRAY "(see show personalities for the full catalog)" CLR_RESET);
}

// ---- /show bot <name> llm memories [<query>] --------------------------

// Both async verbs in this file — `llm memories` and `llm knowledge` —
// hand their query to a worker pool and are fired back from that thread
// long after `cmd_ctx_t` has died. The type and why it holds what it
// holds are chatbot.h's; persona_reply.c answers from a curl worker for
// the same reason and shares both.
void
verb_reply_to_snapshot(verb_reply_to_t *to, const cmd_ctx_t *ctx)
{
  strlcpy(to->inst_name, ctx->msg->inst_name, sizeof to->inst_name);
  strlcpy(to->route, ctx->msg->reply_route, sizeof to->route);
  strlcpy(to->target,
      ctx->msg->channel[0] != '\0' ? ctx->msg->channel : ctx->msg->sender,
      sizeof to->target);
}

const char *
verb_reply_to_addr(const verb_reply_to_t *to)
{
  return(to->route[0] != '\0' ? to->route : to->target);
}

// Owns `user`: frees it on every path. memory_retrieve_ns guarantees
// exactly one delivery, including on its own failure returns.
static void
mem_rag_cb(const mem_fact_t *facts, size_t n_facts,
    const mem_msg_t *msgs, size_t n_msgs, void *user)
{
  verb_reply_to_t *st = user;
  method_inst_t *inst = method_find(st->inst_name);
  const char *to = verb_reply_to_addr(st);
  char line[1400];

  // The instance the query was asked on may have been reloaded away
  // while the embed was in flight; there is then nowhere to answer.
  if(inst == NULL)
  {
    mem_free(st);
    return;
  }

  // Namespace-wide retrieval is message-only — facts are dossier-keyed
  // and reached through /show dossier <name> facts.
  (void)facts;
  (void)n_facts;

  // Best match first, with the cosine that earned it. Without the score
  // a thin corpus looks identical to a good one: top-K is taken with no
  // relevance floor, so a 0.05 hit prints exactly like a 0.9 hit.
  for(size_t i = 0; i < n_msgs; i++)
  {
    char ts[32];
    struct tm tm;
    time_t when = msgs[i].ts;

    if(when > 0 && localtime_r(&when, &tm) != NULL)
      strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M", &tm);
    else
      snprintf(ts, sizeof(ts), "%s", "(no ts)");

    snprintf(line, sizeof(line),
        "[%.3f] %s [%s] %s",
        (double)msgs[i].score, ts,
        msgs[i].channel[0] ? msgs[i].channel : "dm",
        msgs[i].text);
    method_send(inst, to, line);
  }

  if(n_msgs == 0)
    method_send(inst, to, "(no hits)");

  method_release(inst);
  mem_free(st);
}

static void
verb_llm_memories(const cmd_ctx_t *ctx, bot_inst_t *bot, const char *rest)
{
  userns_t *ns = bot_get_userns(bot);
  verb_reply_to_t *st;

  if(ns == NULL)
  {
    cmd_result_set(ctx, CMD_RESULT_REFUSED);
    cmd_reply(ctx, "bot has no userns bound");
    return;
  }

  while(*rest == ' ' || *rest == '\t') rest++;

  if(*rest == '\0')
  {
    // Recent conversation_log for this bot's namespace.
    db_result_t *r = db_result_alloc();
    char sql[512];
    snprintf(sql, sizeof(sql),
        "SELECT EXTRACT(EPOCH FROM ts)::bigint, kind, channel, text"
        " FROM conversation_log"
        " WHERE ns_id = %u AND bot_name = '%s'"
        " ORDER BY ts DESC LIMIT 20",
        ns->id, bot_inst_name(bot));

    if(db_query(sql, r) != SUCCESS || !r->ok)
    {
      cmd_result_set(ctx, CMD_RESULT_REFUSED);
      cmd_reply(ctx, "conversation_log query failed (see logs)");
      db_result_free(r);
      return;
    }

    if(r->rows == 0)
    {
      cmd_reply(ctx, "(no log entries)");
      db_result_free(r);
      return;
    }

    for(uint32_t i = 0; i < r->rows; i++)
    {
      const char *ts   = db_result_get(r, i, 0);
      const char *kind = db_result_get(r, i, 1);
      const char *chan = db_result_get(r, i, 2);
      const char *text = db_result_get(r, i, 3);

      char line[1400];
      snprintf(line, sizeof(line),
          "[%s] k=%s chan=%s  %s",
          ts ? ts : "?",
          kind ? kind : "?",
          (chan && chan[0]) ? chan : "(dm)",
          text ? text : "");
      cmd_reply(ctx, line);
    }
    db_result_free(r);
    return;
  }

  // Query path: semantic search over this namespace's conversation log.
  // The callback fires on the llm worker thread after the query embed
  // completes, so `ctx` is gone by then — snapshot the reply target into
  // heap state the cb frees.
  if(ctx->msg == NULL || ctx->msg->inst_name[0] == '\0')
  {
    cmd_result_set(ctx, CMD_RESULT_REFUSED);
    cmd_reply(ctx, "internal error: no method context for async reply");
    return;
  }

  st = mem_alloc("chatbot", "mem_rag_state", sizeof(*st));

  verb_reply_to_snapshot(st, ctx);

  // No mem_free(st) on FAIL: memory_retrieve_ns delivers the callback on
  // its failure paths too, and the callback already freed it.
  if(memory_retrieve_ns((int)ns->id, rest, 10, mem_rag_cb, st) != SUCCESS)
    clam(CLAM_WARN, "chatbot", "memories: retrieve failed for ns=%u", ns->id);
}

// ---- /show bot <name> stats --------------------------------------------

static void
verb_stats(const cmd_ctx_t *ctx, bot_inst_t *bot, const char *rest)
{
  uint32_t in_flight;
  char line[256];
  const char *name;
  userns_t *ns;

  (void)rest;

  // Mimick-local per-instance counters: in-flight LLM requests + last
  // reply timestamps per channel are internal; we expose the aggregate
  // as in-flight only. Extend with coalesce/cooldown detail when a use
  // case lands.

  name = bot_inst_name(bot);
  ns = bot_get_userns(bot);

  cmd_reply(ctx, CLR_BOLD "chat bot stats" CLR_RESET);
  snprintf(line, sizeof(line),
      "  name=%s  namespace=%s",
      name,
      (ns && ns->name[0]) ? ns->name : "-");
  cmd_reply(ctx, line);

  // in-flight is tracked in chatbot_state_t (opaque to this TU via the
  // accessor). No direct accessor exposed to core yet -- use the stats
  // block attached to the bot for now.
  in_flight = chatbot_inflight_get((chatbot_state_t *)bot_get_handle(bot));
  snprintf(line, sizeof(line), "  in_flight_replies=%u", in_flight);
  cmd_reply(ctx, line);

  // Dossier / memory counters keyed by this bot's userns.
  if(ns != NULL)
  {
    db_result_t *r = db_result_alloc();
    char sql[256];
    snprintf(sql, sizeof(sql),
        "SELECT COUNT(*) FROM dossier WHERE ns_id = %u", ns->id);
    if(db_query(sql, r) == SUCCESS && r->ok && r->rows > 0)
    {
      snprintf(line, sizeof(line), "  dossiers=%s",
          db_result_get(r, 0, 0));
      cmd_reply(ctx, line);
    }
    db_result_free(r);

    r = db_result_alloc();
    snprintf(sql, sizeof(sql),
        "SELECT COUNT(*) FROM dossier_facts pf"
        " JOIN dossier p ON pf.dossier_id = p.id"
        " WHERE p.ns_id = %u", ns->id);
    if(db_query(sql, r) == SUCCESS && r->ok && r->rows > 0)
    {
      snprintf(line, sizeof(line), "  dossier_facts=%s",
          db_result_get(r, 0, 0));
      cmd_reply(ctx, line);
    }
    db_result_free(r);
  }
}

// ---- /show bot <name> llm knowledge [<query>] -------------------------
// Preview the corpus the active persona is bound to. Without a query,
// shows the bound corpus name and the three most-recently-ingested
// chunks. With a query, runs a real knowledge_retrieve and prints the
// top hits with cosine scores. Mirrors `llm memories` but over the
// corpus-scoped embedding table rather than per-user facts.

static void
kw_rag_cb(const knowledge_chunk_t *chunks, size_t n, void *user)
{
  verb_reply_to_t *st = user;
  method_inst_t *inst = method_find(st->inst_name);
  const char *to = verb_reply_to_addr(st);
  char line[1400];

  if(inst == NULL)
  {
    mem_free(st);
    return;
  }

  for(size_t i = 0; i < n; i++)
  {
    snprintf(line, sizeof(line),
        "[%.3f] %s%s%s — %.*s",
        (double)chunks[i].score,
        chunks[i].section_heading[0] ? "[" : "",
        chunks[i].section_heading,
        chunks[i].section_heading[0] ? "] " : "",
        256, chunks[i].text);
    method_send(inst, to, line);
  }

  if(n == 0)
    method_send(inst, to, "(no hits)");

  method_release(inst);
  mem_free(st);
}

static void
verb_llm_knowledge(const cmd_ctx_t *ctx, bot_inst_t *bot, const char *rest)
{
  const char *name = bot_inst_name(bot);
  verb_reply_to_t *st;
  char line[512];
  const char *cl;
  char corpus_list[CHATBOT_CORPUS_LIST_SZ];

  // Read the bot's corpus list from KV (semicolon-separated).
  cl = kv_get_bot_str(name, "corpus");
  snprintf(corpus_list, sizeof(corpus_list), "%s", cl ? cl : "");

  if(corpus_list[0] == '\0')
  {
    cmd_reply(ctx,
        "no corpus bound -- set bot.<name>.corpus"
        " (semicolon-separated corpus list)");
    return;
  }

  snprintf(line, sizeof(line),
      "corpus list: " CLR_BOLD "%s" CLR_RESET, corpus_list);
  cmd_reply(ctx, line);

  while(*rest == ' ' || *rest == '\t') rest++;

  if(*rest == '\0')
  {
    db_result_t *r;
    char sql[1400];
    char *saveptr;
    bool first;

    // Preview: most-recently-ingested chunks across all named corpora.
    // Walk the list ourselves so the SQL stays simple (one IN clause).
    char corpora_sql[1024] = "(";
    size_t pos = 1;
    char list_copy[CHATBOT_CORPUS_LIST_SZ];
    snprintf(list_copy, sizeof(list_copy), "%s", corpus_list);

    saveptr = NULL;
    first = true;
    for(char *tok = strtok_r(list_copy, ";", &saveptr);
        tok != NULL;
        tok = strtok_r(NULL, ";", &saveptr))
    {
      char *e;
      size_t tlen;

      while(*tok == ' ' || *tok == '\t') tok++;
      tlen = strlen(tok);
      while(tlen > 0 && (tok[tlen-1] == ' ' || tok[tlen-1] == '\t'))
        tok[--tlen] = '\0';
      if(tok[0] == '\0') continue;

      e = db_escape(tok);
      if(e == NULL) continue;
      pos += (size_t)snprintf(corpora_sql + pos, sizeof(corpora_sql) - pos,
          "%s'%s'", first ? "" : ",", e);
      mem_free(e);
      first = false;
    }
    snprintf(corpora_sql + pos, sizeof(corpora_sql) - pos, ")");

    if(first)
    {
      cmd_reply(ctx, "  (corpus list is empty after parse)");
      return;
    }

    snprintf(sql, sizeof(sql),
        "SELECT corpus, COALESCE(section_heading, ''),"
        " SUBSTRING(text FROM 1 FOR 160)"
        " FROM knowledge_chunks WHERE corpus IN %s"
        " ORDER BY id DESC LIMIT 10", corpora_sql);

    r = db_result_alloc();

    if(db_query(sql, r) != SUCCESS || !r->ok)
    {
      cmd_result_set(ctx, CMD_RESULT_REFUSED);
      cmd_reply(ctx, "knowledge_chunks query failed (see logs)");
    }

    else if(r->rows > 0)
    {
      for(uint32_t i = 0; i < r->rows; i++)
      {
        const char *cn   = db_result_get(r, i, 0);
        const char *sec  = db_result_get(r, i, 1);
        const char *prev = db_result_get(r, i, 2);

        snprintf(line, sizeof(line),
            "  [%s]%s%s%s %s",
            cn ? cn : "?",
            (sec && sec[0]) ? " [" : "",
            sec ? sec : "",
            (sec && sec[0]) ? "]" : "",
            prev ? prev : "");
        cmd_reply(ctx, line);
      }
    }

    else
      cmd_reply(ctx, "  (no chunks — run knowledge ingest first)");

    db_result_free(r);
    return;
  }

  // Query path: real RAG across every corpus in the list. The callback
  // fires asynchronously on the curl worker thread, so we can't rely on
  // `ctx` (stack-lifetime) or a stack-resident accumulator — snapshot
  // the reply target into heap state that the cb frees when done.
  if(ctx->msg == NULL || ctx->msg->inst_name[0] == '\0')
  {
    cmd_result_set(ctx, CMD_RESULT_REFUSED);
    cmd_reply(ctx, "internal error: no method context for async reply");
    return;
  }

  st = mem_alloc("chatbot", "kw_rag_state", sizeof(*st));

  verb_reply_to_snapshot(st, ctx);

  // Bot-agnostic: this verb answers about a corpus, not as a bot, so it
  // has no per-bot widths to apply and defers to the plugin's.
  if(knowledge_retrieve(corpus_list, rest, KNOWLEDGE_K_INHERIT,
        KNOWLEDGE_K_INHERIT, kw_rag_cb, st) != SUCCESS)
  {
    cmd_result_set(ctx, CMD_RESULT_REFUSED);
    cmd_reply(ctx, "knowledge_retrieve failed");
    mem_free(st);
    return;
  }
}

// ---- /show bot <name> llm interests -----------------------------------
// List the bot's registered acquisition topics with per-topic runtime
// stats from acquire_topic_stats. Snapshot comes from the acquire
// engine (no direct registry access); stats come from a single JOIN-
// shaped SELECT keyed on bot_name.

// Stack-resident row of acquire_topic_stats columns collected for the
// bot. `found` distinguishes "row exists in DB" from "no stats row yet"
// so we can render "-" where the topic has never fired.
typedef struct
{
  char      topic_name[ACQUIRE_TOPIC_NAME_SZ];
  bool      found;
  char      last_proactive[16];   // "MM-DD HH:MMZ" or "-"
  char      last_reactive [16];
  uint64_t  total_queries;
  uint64_t  total_ingested;
} verb_interests_stats_t;

static void
verb_interests_load_stats(const char *bot_name,
    verb_interests_stats_t *out, size_t n_out)
{
  db_result_t *r;
  char sql[512];
  char *bot_esc;

  if(n_out == 0)
    return;

  bot_esc = db_escape(bot_name);

  if(bot_esc == NULL)
    return;

  snprintf(sql, sizeof(sql),
      "SELECT topic_name,"
      " COALESCE(to_char(last_proactive AT TIME ZONE 'UTC',"
      "   'MM-DD HH24:MI\"Z\"'), '-'),"
      " COALESCE(to_char(last_reactive  AT TIME ZONE 'UTC',"
      "   'MM-DD HH24:MI\"Z\"'), '-'),"
      " total_queries, total_ingested"
      " FROM acquire_topic_stats WHERE bot_name = '%s'",
      bot_esc);

  mem_free(bot_esc);

  r = db_result_alloc();

  if(db_query(sql, r) != SUCCESS || !r->ok)
  {
    db_result_free(r);
    return;
  }

  for(uint32_t i = 0; i < r->rows; i++)
  {
    const char *tn = db_result_get(r, i, 0);

    if(tn == NULL)
      continue;

    // Linear scan: n_out is tiny (personality-capped handful).
    for(size_t j = 0; j < n_out; j++)
    {
      const char *lp;
      const char *lr;
      const char *tq;
      const char *tin;

      if(strcmp(out[j].topic_name, tn) != 0)
        continue;

      lp = db_result_get(r, i, 1);
      lr = db_result_get(r, i, 2);
      tq = db_result_get(r, i, 3);
      tin = db_result_get(r, i, 4);

      snprintf(out[j].last_proactive, sizeof(out[j].last_proactive),
          "%s", lp != NULL ? lp : "-");
      snprintf(out[j].last_reactive,  sizeof(out[j].last_reactive),
          "%s", lr != NULL ? lr : "-");
      out[j].total_queries  = (tq  != NULL) ? strtoull(tq,  NULL, 10) : 0;
      out[j].total_ingested = (tin != NULL) ? strtoull(tin, NULL, 10) : 0;
      out[j].found          = true;
      break;
    }
  }

  db_result_free(r);
}

static void
verb_llm_interests(const cmd_ctx_t *ctx, bot_inst_t *bot, const char *rest)
{
  enum { VERB_INTERESTS_CAP = 32 };

  char line[512];
  char header[256];
  verb_interests_stats_t stats[VERB_INTERESTS_CAP];
  const char *name;
  acquire_topic_t *topics;
  size_t n;

  (void)rest;

  name = bot_inst_name(bot);

  // A generous but bounded snapshot buffer; acquire topics are
  // personality-capped to a handful per bot. It lives on the heap
  // because one acquire_topic_t is ~11 KB and a command runs on a
  // pool worker, whose stack is nothing like a main thread's.
  topics = mem_alloc("chatbot", "interests_snapshot",
      sizeof(*topics) * VERB_INTERESTS_CAP);

  n = acquire_get_topic_snapshot(name, topics, VERB_INTERESTS_CAP);

  if(n == 0)
  {
    mem_free(topics);
    cmd_reply(ctx, "no acquisition topics registered");
    return;
  }

  memset(stats, 0, sizeof(stats));

  for(size_t i = 0; i < n; i++)
  {
    // The snapshot crosses a plugin boundary; bound the read to the field
    // it came from rather than trusting it to be terminated.
    snprintf(stats[i].topic_name, sizeof(stats[i].topic_name),
        "%.*s", (int)sizeof(topics[i].name) - 1, topics[i].name);
    snprintf(stats[i].last_proactive, sizeof(stats[i].last_proactive),
        "%s", "-");
    snprintf(stats[i].last_reactive,  sizeof(stats[i].last_reactive),
        "%s", "-");
  }

  verb_interests_load_stats(name, stats, n);

  snprintf(header, sizeof(header),
      CLR_BOLD "interests" CLR_RESET " (%zu topic%s)",
      n, (n == 1) ? "" : "s");
  cmd_reply(ctx, header);

  for(size_t i = 0; i < n; i++)
  {
    char care[ACQUIRE_INTERESTED_MAX * (ACQUIRE_NICK_SZ + 1) + 8] = {0};

    // `for=` only appears on a topic that declares one — most do not,
    // and an empty column on every row would cost width the two
    // timestamps already spent.
    if(topics[i].n_interested > 0)
    {
      size_t w = (size_t)snprintf(care, sizeof(care), "  for=");

      for(size_t k = 0; k < topics[i].n_interested && w < sizeof(care); k++)
        w += (size_t)snprintf(care + w, sizeof(care) - w, "%s%.*s",
            k > 0 ? "," : "",
            (int)sizeof(topics[i].interested[k]) - 1,
            topics[i].interested[k]);
    }

    snprintf(line, sizeof(line),
        "  %-26.*s attention=%-3u names=%-2zu"
        "  q=%-4" PRIu64 " ing=%-4" PRIu64
        "  proactive=%-12s reactive=%s%s",
        (int)sizeof(topics[i].name) - 1, topics[i].name,
        topics[i].proactive_weight,
        topics[i].n_keywords,
        stats[i].total_queries,
        stats[i].total_ingested,
        stats[i].last_proactive,
        stats[i].last_reactive,
        care);
    cmd_reply(ctx, line);
  }

  mem_free(topics);
}

// ---- /show extract {root,stats} ---------------------------------------
// Ported from core/cmd_show.c in R2 when the extract subsystem moved
// into the chat plugin. Plain /show children (not bound to a bot
// instance, no kind_filter).

static void
chatbot_show_extract_stats_cmd(const cmd_ctx_t *ctx)
{
  extract_stats_t s;
  char line[256];

  extract_get_stats(&s);

  cmd_reply(ctx, CLR_BOLD "Fact-extraction subsystem" CLR_RESET);
  snprintf(line, sizeof(line),
      "  sweeps=%llu  rate_limited=%llu  llm_calls=%llu  llm_errors=%llu",
      (unsigned long long)s.sweeps_total,
      (unsigned long long)s.sweeps_skipped_rate_limited,
      (unsigned long long)s.llm_calls,
      (unsigned long long)s.llm_errors);
  cmd_reply(ctx, line);

  snprintf(line, sizeof(line),
      "  facts_written=%llu  facts_rejected=%llu",
      (unsigned long long)s.facts_written,
      (unsigned long long)s.facts_rejected_validation);
  cmd_reply(ctx, line);
}

// Parent handler so /show extract has a usage message when invoked
// with no subcommand. Mirrors the dossier_show.c / /show dossier pattern.
static void
chatbot_show_extract_cmd(const cmd_ctx_t *ctx)
{
  cmd_result_set(ctx, CMD_RESULT_REFUSED);
  cmd_reply(ctx, "usage: show extract stats");
}

// ---- cmd_register wrappers --------------------------------------------
//
// The underlying verb_* handlers take (ctx, bot, rest) so they can be
// called from the old per-kind registry or from new cmd_register paths.
// The dispatcher populates ctx->bot and ctx->args before invoking the
// child callback, so the wrappers simply forward.

static void
verb_text_summary_wrapper(const cmd_ctx_t *ctx)
{
  verb_text_summary(ctx, ctx->bot, ctx->args);
}

static void
verb_llm_personas_wrapper(const cmd_ctx_t *ctx)
{
  verb_llm_personas(ctx, ctx->bot, ctx->args);
}

static void
verb_llm_memories_wrapper(const cmd_ctx_t *ctx)
{
  verb_llm_memories(ctx, ctx->bot, ctx->args);
}

static void
verb_stats_wrapper(const cmd_ctx_t *ctx)
{
  verb_stats(ctx, ctx->bot, ctx->args);
}

static void
verb_llm_knowledge_wrapper(const cmd_ctx_t *ctx)
{
  verb_llm_knowledge(ctx, ctx->bot, ctx->args);
}

static void
verb_llm_interests_wrapper(const cmd_ctx_t *ctx)
{
  verb_llm_interests(ctx, ctx->bot, ctx->args);
}

static void
verb_model_wrapper(const cmd_ctx_t *ctx)
{
  verb_model(ctx, ctx->bot, ctx->args);
}

// NL hint for /show bot <name> model. Leaf name "model" is what the
// LLM must emit (`/model`); the NL bridge resolves the leaf by name
// and invokes it via cmd_dispatch_resolved, bypassing the admin-gated
// show/bot parent whose generic subcommand walker would otherwise
// never reach here. The chat kind filter confines the verb to chat
// bots so NL doesn't surface it for non-chat drivers.
static const cmd_nl_example_t show_bot_model_examples[] = {
  { .utterance  = "what LLM are you?",
    .invocation = "/model" },
  { .utterance  = "which model is powering you right now?",
    .invocation = "/model" },
};

static const cmd_nl_t show_bot_model_nl = {
  .when          = "Someone asks which LLM, model, or AI engine is"
                   " running you — not what kind of bot you are, but"
                   " the actual model identifier.",
  .syntax        = "/model",
  .slots         = NULL,
  .slot_count    = 0,
  .examples      = show_bot_model_examples,
  .example_count = (uint8_t)(sizeof(show_bot_model_examples)
                             / sizeof(show_bot_model_examples[0])),
  .dispatch_text = "show bot $bot model",
};

// ---- registration ------------------------------------------------------

static const cmd_decl_t show_bot_default_decl = {
  .module      = "chat",
  .name        = ":default",
  .usage       = "show bot <name>",
  .description = "Text bot summary (commands, converse toggle, persona,"
                 " model)",
  .help_long   =
      "One screen on a chat bot: commands handled and when it was last\n"
      "active, its namespace and methods, other names it answers to,\n"
      "whether it converses or only takes commands, its persona,\n"
      "replies in flight, whether it is hushed, how readily it joins in\n"
      "(interject_prob), its chat model ('(default)' when it uses\n"
      "llm.default_chat_model) and which commands it may run from\n"
      "conversation. Other verbs: 'help show bot'.\n"
      "\n"
      "Example:\n"
      "  show bot mybot",
  .group       = USERNS_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = verb_text_summary_wrapper,
  .parent_path = "show/bot",
};

static const cmd_decl_t show_bot_personas_decl = {
  .module      = "llm",
  .name        = "personas",
  .usage       = "show bot <name> personas",
  .description = "Show the bot's active persona",
  .help_long   =
      "The persona bot.<name>.behavior.personality names, with its\n"
      "version and description, or '(not loaded)' when the file cannot\n"
      "be read. 'show personalities' lists every persona available.\n"
      "\n"
      "Example:\n"
      "  show bot mybot personas",
  .group       = USERNS_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = verb_llm_personas_wrapper,
  .parent_path = "show/bot",
};

static const cmd_decl_t show_bot_memories_decl = {
  .module      = "llm",
  .name        = "memories",
  .usage       = "show bot <name> memories [<query>]",
  .description = "Recent conversation log, or search it by meaning",
  .help_long   =
      "Without a query: the 20 newest lines this bot logged, with\n"
      "time (seconds since 1970), kind and channel. With a query: the\n"
      "10 logged lines closest in meaning across the bot's whole\n"
      "namespace (every bot sharing it), best first, each with its\n"
      "similarity score. Facts about people are not searched; see\n"
      "'show dossier' for those. A search needs memory.embed_model.\n"
      "\n"
      "Examples:\n"
      "  show bot mybot memories\n"
      "  show bot mybot memories who has a new dog",
  .group       = USERNS_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = verb_llm_memories_wrapper,
  .parent_path = "show/bot",
};

static const cmd_decl_t show_bot_stats_decl = {
  .module      = "llm",
  .name        = "stats",
  .usage       = "show bot <name> stats",
  .description = "Bot-instance counters (in-flight requests, namespace"
                 " totals)",
  .help_long   =
      "The bot's namespace, how many replies it is generating right\n"
      "now, and how many dossiers and dossier facts its namespace\n"
      "holds.",
  .group       = USERNS_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = verb_stats_wrapper,
  .parent_path = "show/bot",
};

static const cmd_decl_t show_bot_knowledge_decl = {
  .module      = "llm",
  .name        = "knowledge",
  .usage       = "show bot <name> knowledge [<query>]",
  .description = "Preview the bound knowledge corpus or run a RAG query"
                 " against it",
  .help_long   =
      "The reference material bot.<name>.corpus binds to the bot (a\n"
      "semicolon-separated list of corpora). Without a query: the list\n"
      "and the 10 most recently added passages. With a query: the\n"
      "passages that best match it in meaning, each with its score.\n"
      "\n"
      "Examples:\n"
      "  show bot mybot knowledge\n"
      "  show bot mybot knowledge opening hours",
  .group       = USERNS_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = verb_llm_knowledge_wrapper,
  .parent_path = "show/bot",
};

static const cmd_decl_t show_bot_interests_decl = {
  .module      = "llm",
  .name        = "interests",
  .usage       = "show bot <name> interests",
  .description = "List registered acquisition topics with per-topic runtime"
                 " stats",
  .help_long   =
      "The news topics the bot's persona declares under 'interests:',\n"
      "one row each: how much attention it gets, how many search names\n"
      "it has, searches run (q) and items gathered (ing), when it last\n"
      "searched on its own and in reaction to chat (UTC), and who it is\n"
      "for when the topic names people. After editing the interests\n"
      "block, 'bot <name> refresh_prompts' re-reads it.",
  .group       = USERNS_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = verb_llm_interests_wrapper,
  .parent_path = "show/bot",
};

static const cmd_decl_t show_bot_model_decl = {
  .module      = "chat",
  .name        = "model",
  .usage       = "show bot <name> model",
  .description = "Report the LLM model currently bound to a chat bot",
  .help_long   =
      "Names the language model this bot talks with:\n"
      "bot.<name>.chat_model, else llm.default_chat_model. Anyone may\n"
      "ask, and a bot asked \"what model are you?\" looks it up here.\n"
      "\n"
      "Example:\n"
      "  show bot mybot model",
  .group       = USERNS_GROUP_EVERYONE,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = verb_model_wrapper,
  .parent_path = "show/bot",
  .nl          = &show_bot_model_nl,
};

static const cmd_decl_t show_extract_decl = {
  .module      = "extract",
  .name        = "extract",
  .usage       = "show extract <subcommand>",
  .description = "Fact extraction subsystem read-only inspection",
  .help_long   =
      "Fact extraction is the sweep that reads conversation and keeps\n"
      "what people say about themselves. 'show extract stats' has its\n"
      "counters; 'bot <name> dossiersweep' runs one sweep now.",
  .group       = USERNS_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = chatbot_show_extract_cmd,
  .parent_path = "show",
};

static const cmd_decl_t show_extract_stats_decl = {
  .module      = "extract",
  .name        = "stats",
  .usage       = "show extract stats",
  .description = "Process-wide fact-extraction counters",
  .help_long   =
      "Since the chat plugin last loaded: sweeps run, sweeps skipped by the\n"
      "per-hour limit, model calls and model errors, facts written,\n"
      "and facts the model offered that failed validation.",
  .group       = USERNS_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = chatbot_show_extract_stats_cmd,
  .parent_path = "show/extract",
};

// Every verb below registers kind-agnostic (kind_filter NULL). A
// kind_filter names *method* kinds, and these verbs belong to the mind
// that drives every bot -- there is no method to name.
//
// Called from chatbot plugin init (chatbot.c) once per plugin load.
bool
chatbot_show_verbs_register(void)
{
  // The sole :default sentinel under show/bot — it renders both halves
  // (see verb_text_summary). With no kind_filter to keep them apart, a
  // second one collides outright.
  if(cmd_register(&show_bot_default_decl) != SUCCESS)
    return(FAIL);

  if(cmd_register(&show_bot_personas_decl) != SUCCESS)
    return(FAIL);

  if(cmd_register(&show_bot_memories_decl) != SUCCESS)
    return(FAIL);

  if(cmd_register(&show_bot_stats_decl) != SUCCESS)
    return(FAIL);

  if(cmd_register(&show_bot_knowledge_decl) != SUCCESS)
    return(FAIL);

  if(cmd_register(&show_bot_interests_decl) != SUCCESS)
    return(FAIL);

  // Everyone-gated by design so the NL bridge can route "what LLM are
  // you?" here without tripping the admin check. Read-only and leaks
  // nothing beyond the model identifier (already semi-public: the bot
  // broadcasts its nature in channel constantly).
  if(cmd_register(&show_bot_model_decl) != SUCCESS)
    return(FAIL);

  // /show extract {root,stats} — plain /show children, no kind filter.
  // Registered from the chat plugin since the extract subsystem moved
  // here in R2.
  if(cmd_register(&show_extract_decl) != SUCCESS)
    return(FAIL);

  if(cmd_register(&show_extract_stats_decl) != SUCCESS)
    return(FAIL);

  return(SUCCESS);
}
