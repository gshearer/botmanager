// botmanager — MIT
// Reception: how the room took each thing a bot said, scored against the
// character it is meant to be. It measures and never speaks — no reply
// prompt reads a row this file writes.

#define RECEPTION_INTERNAL
#include "reception.h"

#include "alloc.h"
#include "clam.h"
#include "cmd.h"
#include "colors.h"
#include "common.h"
#include "display.h"
#include "kv.h"
#include "task.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <json-c/json.h>

static bool
reception_query(const char *what, const char *sql, const char *const *params,
    uint16_t n_params, db_result_t *res)
{
  if(db_query_params(sql, params, n_params, res) == SUCCESS && res->ok)
    return(SUCCESS);

  clam(CLAM_WARN, RECEPTION_CTX, "%s: %s", what, res->error);
  return(FAIL);
}

// One line of somebody's text as a transcript or a card can carry it:
// no control bytes (a color marker is one), no line breaks, bounded.
static void
reception_flatten(const char *src, int cols, char *dst, size_t cap)
{
  char *flat = mem_strdup("chat", "reception_line", src);

  for(unsigned char *p = (unsigned char *)flat; *p != '\0'; p++)
    if(*p < 0x20 || *p == 0x7f)
      *p = ' ';

  display_fit(flat, cols, dst, cap, "…");
  mem_free(flat);
}

// ---------- the turn ----------

// The oldest turn nobody has recorded yet. The table is its own ledger,
// so there is no high-water mark to lose. False when there is none, or
// when the room may still be reacting to it.
static bool
reception_turn_next(reception_sweep_t *sw)
{
  db_result_t *res = db_result_alloc();
  char         ns[16];
  char         lookback[16];
  char         secs[16];
  char         lines[16];
  const char  *params[] = { sw->bot_name, ns, lookback, secs, lines };
  bool         ready    = false;

  snprintf(ns,       sizeof(ns),       "%u", sw->ns_id);
  snprintf(lookback, sizeof(lookback), "%d", RECEPTION_LOOKBACK_SECS);
  snprintf(secs,     sizeof(secs),     "%d", RECEPTION_AFTER_SECS);
  snprintf(lines,    sizeof(lines),    "%d", RECEPTION_AFTER_LINES);

  // Channels only: every DM a bot has shares the one empty channel name,
  // so "what was said next" there can belong to somebody else entirely.
  if(reception_query("next turn",
      "SELECT c.id, (c.dossier_id IS NOT NULL)::int,"
      " (c.ts < NOW() - $4::int * INTERVAL '1 second'"
      "  OR (SELECT COUNT(*) FROM (SELECT 1 FROM conversation_log a"
      "   WHERE a.ns_id = c.ns_id AND a.bot_name = c.bot_name"
      "   AND a.method = c.method AND a.channel = c.channel"
      "   AND a.id > c.id LIMIT $5::int) f) >= $5::int)::int"
      " FROM conversation_log c"
      " WHERE c.bot_name = $1 AND c.ns_id = $2::int AND c.kind = 2"
      " AND c.channel <> ''"
      " AND c.ts > NOW() - $3::int * INTERVAL '1 second'"
      " AND NOT EXISTS (SELECT 1 FROM chat_reception r"
      "  WHERE r.anchor_id = c.id)"
      " ORDER BY c.id LIMIT 1", params, 5, res) == SUCCESS && res->rows > 0)
  {
    sw->turn.anchor_id = db_result_get_i64(res, 0, 0, 0);
    sw->turn.replying  = db_result_get_i64(res, 0, 1, 0) != 0;
    ready              = db_result_get_i64(res, 0, 2, 0) != 0;
  }

  db_result_free(res);
  return(ready);
}

// Count one room line as a reaction. `people` is the distinct speakers
// so far, as many as there can be lines.
static void
reception_count(reception_turn_t *turn, int64_t who, int64_t secs,
    bool to_bot, int64_t people[RECEPTION_AFTER_LINES])
{
  uint32_t i = 0;

  if(turn->react_lines++ == 0)
    turn->first_react_secs = secs;

  if(to_bot)
    turn->react_to_bot++;

  while(i < turn->react_people && people[i] != who)
    i++;

  if(i == turn->react_people)
    people[turn->react_people++] = who;
}

// Read the lines around the turn, render them for the judge and count
// the reaction.
static bool
reception_turn_load(reception_sweep_t *sw)
{
  reception_turn_t *turn = &sw->turn;
  db_result_t      *res  = db_result_alloc();
  int64_t           people[RECEPTION_AFTER_LINES];
  char              anchor[24];
  char              before_secs[16];
  char              before_lines[16];
  char              after_secs[16];
  char              after_lines[16];
  const char       *params[] = { anchor, before_secs, before_lines,
                                 after_secs, after_lines };
  bool              past = false;

  turn->react_lines      = 0;
  turn->react_people     = 0;
  turn->react_to_bot     = 0;
  turn->first_react_secs = -1;
  strlcpy(turn->transcript, "--- BEFORE ---\n", sizeof(turn->transcript));

  snprintf(anchor, sizeof(anchor), "%" PRId64, turn->anchor_id);
  snprintf(before_secs,  sizeof(before_secs),  "%d", RECEPTION_BEFORE_SECS);
  snprintf(before_lines, sizeof(before_lines), "%d", RECEPTION_BEFORE_LINES);
  snprintf(after_secs,   sizeof(after_secs),   "%d", RECEPTION_AFTER_SECS);
  snprintf(after_lines,  sizeof(after_lines),  "%d", RECEPTION_AFTER_LINES);

#define RECEPTION_WINDOW \
      "SELECT c.id, c.kind, COALESCE(c.dossier_id, 0) AS who," \
      " COALESCE(NULLIF(d.display_label, ''), 'someone') AS label," \
      " EXTRACT(EPOCH FROM c.ts - a.ts)::BIGINT AS secs, c.text" \
      " FROM conversation_log a JOIN conversation_log c" \
      " ON c.ns_id = a.ns_id AND c.bot_name = a.bot_name" \
      " AND c.method = a.method AND c.channel = a.channel" \
      " LEFT JOIN dossier d ON d.id = c.dossier_id" \
      " WHERE a.id = $1::bigint"

  if(reception_query("turn window",
      "SELECT * FROM ((" RECEPTION_WINDOW " AND c.id < a.id"
      " AND c.ts >= a.ts - $2::int * INTERVAL '1 second'"
      " ORDER BY c.id DESC LIMIT $3::int)"
      " UNION ALL (" RECEPTION_WINDOW " AND c.id >= a.id"
      " AND c.ts <= a.ts + $4::int * INTERVAL '1 second'"
      " ORDER BY c.id LIMIT $5::int + 1)) w ORDER BY id",
      params, 5, res) != SUCCESS)
  {
    db_result_free(res);
    return(FAIL);
  }

#undef RECEPTION_WINDOW

  for(uint32_t i = 0; i < res->rows; i++)
  {
    const char *cell   = db_result_get(res, i, 5);
    int64_t     kind   = db_result_get_i64(res, i, 1, 0);
    int64_t     who    = db_result_get_i64(res, i, 2, 0);
    bool        is_bot = (kind == MEM_MSG_EXCHANGE_OUT);
    // Nobody said it: bot_remember_event() filed what happened here, a
    // pit death say. The judge should read it and it is not a reaction.
    bool        event  = (kind == MEM_MSG_WITNESS && who == 0);
    bool        judged = db_result_get_i64(res, i, 0, 0) == turn->anchor_id;
    char        label[128];
    char        text[RECEPTION_LINE_SZ];
    char        line[RECEPTION_LINE_SZ + 256];

    // The reaction ends where the bot speaks again: past that the room
    // may be answering the later line, and the judge will credit it here.
    if(past && is_bot)
      break;

    // The dossier on a bot's own row is who it was talking to.
    if(is_bot)
      strlcpy(label, sw->bot_name, sizeof(label));

    else if(event)
      strlcpy(label, "(what happened in the room)", sizeof(label));

    else
      db_result_copy(label, sizeof(label), res, i, 3);

    reception_flatten(cell != NULL ? cell : "",
        judged ? RECEPTION_TURN_COLS : RECEPTION_LINE_COLS,
        text, sizeof(text));

    if(judged)
    {
      snprintf(line, sizeof(line),
          "\n--- THE TURN TO ASSESS (%s) ---\n%s: %s\n\n--- AFTER ---\n",
          turn->replying ? "answering someone" : "unprompted", label, text);
      past = true;
    }

    else
    {
      snprintf(line, sizeof(line), "%s: %s\n", label, text);

      if(past && !event)
        reception_count(turn, who, db_result_get_i64(res, i, 4, 0),
            kind == MEM_MSG_EXCHANGE_IN, people);
    }

    strlcat(turn->transcript, line, sizeof(turn->transcript));
  }

  if(turn->react_lines == 0)
    strlcat(turn->transcript, "(nobody reacted before the bot spoke again"
        " or the window closed)\n", sizeof(turn->transcript));

  db_result_free(res);
  return(SUCCESS);
}

// ---------- the verdict ----------

static int
reception_score(struct json_object *obj, const char *key)
{
  struct json_object *v;
  int                 score;

  if(!json_object_object_get_ex(obj, key, &v)
      || !json_object_is_type(v, json_type_int))
    return(-1);

  score = json_object_get_int(v);
  return(score >= 0 && score <= 10 ? score : -1);
}

static void
reception_text(struct json_object *obj, const char *key, char *dst,
    size_t cap)
{
  struct json_object *v;

  dst[0] = '\0';

  if(json_object_object_get_ex(obj, key, &v)
      && json_object_is_type(v, json_type_string))
    reception_flatten(json_object_get_string(v), RECEPTION_LINE_COLS,
        dst, cap);
}

// The boundary for what the judge model wrote. `reply` is cut in place
// to the object inside whatever fence or preamble came with it. FAIL
// when there is no usable landing score, which is the one field every
// reader of the table needs.
static bool
reception_verdict_parse(char *reply, const char *transcript,
    reception_verdict_t *out)
{
  static const char *const labels[] = {
    "engaged", "amused", "neutral", "ignored", "annoyed", "corrected",
    "confused",
  };
  struct json_object *obj;
  char               *open  = reply != NULL ? strchr(reply, '{') : NULL;
  char               *close = reply != NULL ? strrchr(reply, '}') : NULL;
  char                label[RECEPTION_LABEL_SZ];

  memset(out, 0, sizeof(*out));

  if(open == NULL || close == NULL || close < open)
    return(FAIL);

  close[1] = '\0';
  obj      = json_tokener_parse(open);

  if(!json_object_is_type(obj, json_type_object))
  {
    json_object_put(obj);
    return(FAIL);
  }

  out->in_character = reception_score(obj, "in_character");
  out->landed       = reception_score(obj, "landed");
  reception_text(obj, "reception", label,         sizeof(label));
  reception_text(obj, "evidence",  out->evidence, sizeof(out->evidence));
  reception_text(obj, "lesson",    out->lesson,   sizeof(out->lesson));
  json_object_put(obj);

  for(size_t i = 0; i < sizeof(labels) / sizeof(labels[0]); i++)
    if(strcmp(label, labels[i]) == 0)
      strlcpy(out->label, label, sizeof(out->label));

  // A quote nobody said is worse than none: it is what an operator
  // reads to decide whether to believe the score.
  if(out->evidence[0] != '\0' && strstr(transcript, out->evidence) == NULL)
    out->evidence[0] = '\0';

  return(out->landed >= 0 ? SUCCESS : FAIL);
}

// File the turn. `v` NULL records the counted reaction alone, with no
// judge named, so an average over a judge never includes it.
static bool
reception_record(const reception_sweep_t *sw, const reception_verdict_t *v)
{
  const reception_turn_t *turn = &sw->turn;
  db_result_t            *res;
  char                    anchor[24];
  char                    lines[16];
  char                    people[16];
  char                    to_bot[16];
  char                    first[24];
  char                    in_character[16];
  char                    landed[16];
  const char             *params[12] = { anchor, lines, people, to_bot };
  bool                    rc;

  snprintf(anchor, sizeof(anchor), "%" PRId64, turn->anchor_id);
  snprintf(lines,  sizeof(lines),  "%u", turn->react_lines);
  snprintf(people, sizeof(people), "%u", turn->react_people);
  snprintf(to_bot, sizeof(to_bot), "%u", turn->react_to_bot);

  if(turn->first_react_secs >= 0)
  {
    snprintf(first, sizeof(first), "%" PRId64, turn->first_react_secs);
    params[4] = first;
  }

  params[5] = sw->persona;

  if(v != NULL)
  {
    snprintf(landed, sizeof(landed), "%d", v->landed);
    params[6] = sw->model;
    params[7] = v->label[0] != '\0' ? v->label : NULL;
    params[9] = landed;

    if(v->in_character >= 0)
    {
      snprintf(in_character, sizeof(in_character), "%d", v->in_character);
      params[8] = in_character;
    }

    params[10] = v->evidence[0] != '\0' ? v->evidence : NULL;
    params[11] = v->lesson[0]   != '\0' ? v->lesson   : NULL;
  }

  res = db_result_alloc();
  rc  = reception_query("record",
      "INSERT INTO chat_reception (anchor_id, bot_name, anchor_ts, replying,"
      " react_lines, react_people, react_to_bot, first_react_secs, persona,"
      " judge_model, reception, in_character, landed, evidence, lesson)"
      " SELECT c.id, c.bot_name, c.ts, c.dossier_id IS NOT NULL,"
      " $2::smallint, $3::smallint, $4::smallint, $5::int, $6, $7, $8,"
      " $9::smallint, $10::smallint, $11, $12"
      " FROM conversation_log c WHERE c.id = $1::bigint"
      " ON CONFLICT (anchor_id) DO NOTHING", params, 12, res);

  db_result_free(res);
  return(rc);
}

// ---------- the sweep ----------

static void
reception_free(reception_sweep_t *sw)
{
  if(sw->persona_body != NULL)
    mem_free(sw->persona_body);

  if(sw->reply != NULL)
    mem_free(sw->reply);

  chatbot_hold_unlink(&sw->hold);
  mem_free(sw);
}

// End a sweep that left the tick. The latch goes first: a teardown
// waiting on the hold may free the schedule once it is unlinked. A
// disowned sweep comes this way too, or the bot would come back from a
// stop with its chore latched for good.
static void
reception_finish(reception_sweep_t *sw)
{
  soul_chore_done(sw->sched, sw->chore);
  reception_free(sw);
}

// The second half of a judged turn, on a task worker because it writes
// to the database.
static void
reception_judged_task(task_t *t)
{
  reception_sweep_t   *sw = t->data;
  reception_verdict_t  v;
  bool                 ok;

  t->state = TASK_ENDED;

  if(chatbot_hold_disowned(&sw->hold))
  {
    reception_finish(sw);
    return;
  }

  ok = (reception_verdict_parse(sw->reply, sw->turn.transcript, &v)
      == SUCCESS);

  // Filed unjudged rather than retried: the same prompt to the same
  // model is not a better question the second time.
  if(!ok)
    clam(CLAM_WARN, RECEPTION_CTX,
        "bot=%s turn=%" PRId64 " unusable verdict from '%s'",
        sw->bot_name, sw->turn.anchor_id, sw->model);

  else
    clam(CLAM_DEBUG, RECEPTION_CTX,
        "bot=%s turn=%" PRId64 " landed=%d in_character=%d reception=%s",
        sw->bot_name, sw->turn.anchor_id, v.landed, v.in_character, v.label);

  if(sw->reply != NULL)
  {
    mem_free(sw->reply);
    sw->reply = NULL;
  }

  if(reception_record(sw, ok ? &v : NULL) != SUCCESS
      || !reception_advance(sw))
    reception_finish(sw);
}

// Curl worker: copy and get out. A judge that could not be reached
// leaves the turn unrecorded, so the next sweep asks again.
static void
reception_done(const llm_chat_response_t *resp)
{
  reception_sweep_t *sw = resp->user_data;

  if(!chatbot_hold_disowned(&sw->hold))
  {
    if(!resp->ok)
      clam(CLAM_WARN, RECEPTION_CTX, "bot=%s judge '%s' failed (http %ld)%s%s",
          sw->bot_name, sw->model, resp->http_status,
          resp->error != NULL ? ": " : "",
          resp->error != NULL ? resp->error : "");

    else
    {
      if(resp->content != NULL)
        sw->reply = mem_strdup("chat", "reception_reply", resp->content);

      if(task_add(RECEPTION_CTX, TASK_THREAD, 200, reception_judged_task, sw)
          != NULL)
        return;
    }
  }

  reception_finish(sw);
}

// True when the judge has the turn, and with it the sweep.
static bool
reception_submit(reception_sweep_t *sw)
{
  llm_message_t      messages[2];
  llm_chat_params_t  params;
  size_t             user_sz = strlen(sw->persona_body)
                             + strlen(sw->turn.transcript) + 128;
  char              *user    = mem_alloc("chat", "reception_prompt", user_sz);
  bool               airborne;

  snprintf(user, user_sz,
      "<<<CHARACTER DEFINITION>>>\n%s\n\n<<<TRANSCRIPT>>>\n%s<<<END>>>\n",
      sw->persona_body, sw->turn.transcript);

  memset(messages, 0, sizeof(messages));
  messages[0].role    = LLM_ROLE_SYSTEM;
  messages[0].content = RECEPTION_SYSTEM;
  messages[1].role    = LLM_ROLE_USER;
  messages[1].content = user;

  memset(&params, 0, sizeof(params));
  params.temperature  = 0.2f;
  params.timeout_secs = RECEPTION_TIMEOUT_SECS;
  params.max_tokens   = (uint32_t)kv_get_bot_uint(sw->bot_name,
      "behavior.soul.reception.max_tokens");
  params.effort       = chatbot_bot_effort(sw->bot_name,
      "behavior.soul.reception.reasoning_effort");

  airborne = (llm_chat_submit(sw->model, &params, messages, 2,
      reception_done, NULL, sw) == SUCCESS);
  mem_free(user);

  // On success the callback may already have freed the sweep.
  if(!airborne)
    clam(CLAM_WARN, RECEPTION_CTX, "bot=%s could not ask judge '%s'",
        sw->bot_name, sw->model);

  return(airborne);
}

// Take turns until one is with the judge (true; the callback owns the
// sweep) or there is nothing more to do this run (false; the caller
// still does). One call in the air at a time, because the judge is
// likely a box somebody is also talking to.
static bool
reception_advance(reception_sweep_t *sw)
{
  while(sw->budget > 0 && reception_turn_next(sw))
  {
    sw->budget--;

    if(reception_turn_load(sw) != SUCCESS)
      return(false);

    if(sw->persona_body != NULL)
      return(reception_submit(sw));

    if(reception_record(sw, NULL) != SUCCESS)
      return(false);
  }

  return(false);
}

// The persona speaking now, then the configured one, then the plugin's
// default: the order the reply pipeline resolves it in.
static void
reception_persona_name(chatbot_state_t *st, const char *bot_name, char *dst,
    size_t cap)
{
  const char *name;

  pthread_rwlock_rdlock(&st->lock);
  strlcpy(dst, st->active_name, cap);
  pthread_rwlock_unlock(&st->lock);

  if(dst[0] != '\0')
    return;

  name = kv_get_bot_str(bot_name, "behavior.personality");

  if(name == NULL || name[0] == '\0')
    name = kv_get_str("plugin.chat.default_personality");

  if(name != NULL)
    strlcpy(dst, name, cap);
}

bool
chatbot_reception_run(soul_sched_t *sched, uint32_t chore,
    chatbot_state_t *st, const char *bot_name, uint32_t ns_id)
{
  chatbot_personality_t  p = {0};
  reception_sweep_t     *sw;
  const char            *model;

  if(kv_get_bot_uint(bot_name, "behavior.soul.reception.enabled") == 0)
    return(false);

  sw = mem_alloc("chat", "reception_sweep", sizeof(*sw));
  memset(sw, 0, sizeof(*sw));
  chatbot_hold_link(&sw->hold, st, sw);

  sw->sched  = sched;
  sw->chore  = chore;
  sw->ns_id  = ns_id;
  sw->budget = (uint32_t)kv_get_bot_uint(bot_name,
      "behavior.soul.reception.max_per_sweep");
  strlcpy(sw->bot_name, bot_name, sizeof(sw->bot_name));
  reception_persona_name(st, bot_name, sw->persona, sizeof(sw->persona));

  model = kv_get_bot_str(bot_name, "behavior.soul.reception.model");

  if(model != NULL && model[0] != '\0')
  {
    strlcpy(sw->model, model, sizeof(sw->model));

    // No yardstick, no verdict. Leave the turns for a sweep that has one.
    if(chatbot_personality_read(sw->persona, &p) != SUCCESS
        || p.body == NULL)
    {
      clam(CLAM_WARN, RECEPTION_CTX, "bot=%s personality '%s' failed to load",
          bot_name, sw->persona);
      chatbot_personality_free(&p);
      reception_free(sw);
      return(false);
    }

    sw->persona_body = mem_strdup("chat", "reception_persona", p.body);
    chatbot_personality_free(&p);
  }

  if(reception_advance(sw))
    return(true);

  reception_free(sw);
  return(false);
}

// ---------- /show bot <name> reception [days] ----------

static const char *
reception_cell(const db_result_t *res, uint32_t row, uint32_t col)
{
  const char *cell = db_result_get(res, row, col);

  return(cell != NULL && cell[0] != '\0' ? cell : "—");
}

// Scores are only ever averaged within one judge: the newest to have
// ruled on this bot. Two models do not share a scale.
static bool
reception_show_summary(const cmd_ctx_t *ctx, const char *const params[2],
    char *judge, size_t judge_sz)
{
  db_result_t *res = db_result_alloc();
  char         line[512];
  bool         any = false;

  if(reception_query("show summary",
      "WITH j AS (SELECT judge_model AS m FROM chat_reception"
      "  WHERE bot_name = $1 AND judge_model IS NOT NULL"
      "  ORDER BY anchor_id DESC LIMIT 1),"
      " r AS (SELECT c.*, (c.judge_model = (SELECT m FROM j)) AS mine,"
      "  (c.anchor_ts > NOW() - $2::int * INTERVAL '1 day') AS cur"
      "  FROM chat_reception c WHERE c.bot_name = $1"
      "  AND c.anchor_ts > NOW() - 2 * $2::int * INTERVAL '1 day')"
      " SELECT COUNT(*) FILTER (WHERE cur),"
      " COUNT(*) FILTER (WHERE cur AND replying),"
      " COUNT(*) FILTER (WHERE cur AND replying AND react_lines > 0),"
      " COUNT(*) FILTER (WHERE cur AND NOT replying),"
      " COUNT(*) FILTER (WHERE cur AND NOT replying AND react_lines > 0),"
      " (SELECT m FROM j),"
      " COUNT(*) FILTER (WHERE cur AND mine),"
      " ROUND(AVG(landed) FILTER (WHERE cur AND mine), 1),"
      " ROUND(AVG(landed) FILTER (WHERE NOT cur AND mine), 1),"
      " ROUND(AVG(in_character) FILTER (WHERE cur AND mine), 1),"
      " ROUND(AVG(in_character) FILTER (WHERE NOT cur AND mine), 1)"
      " FROM r", params, 2, res) != SUCCESS)
    cmd_reply(ctx, "query failed");

  else if(db_result_get_i64(res, 0, 0, 0) == 0)
  {
    snprintf(line, sizeof(line), "%s: no turns recorded in the last %s"
        " day(s) — bot.%s.behavior.soul.reception.enabled turns it on",
        params[0], params[1], params[0]);
    cmd_reply(ctx, line);
  }

  else
  {
    any = true;
    db_result_copy(judge, judge_sz, res, 0, 5);

    snprintf(line, sizeof(line),
        CLR_BOLD "%s" CLR_RESET "  ·  reception, last %s day(s)  ·  %s turns,"
        " %s judged by %s", params[0], params[1], reception_cell(res, 0, 0),
        reception_cell(res, 0, 6), judge[0] != '\0' ? judge : "nobody");
    cmd_reply(ctx, line);

    snprintf(line, sizeof(line),
        "  landed " CLR_BOLD "%s" CLR_RESET " (before: %s)  ·  in character "
        CLR_BOLD "%s" CLR_RESET " (before: %s)", reception_cell(res, 0, 7),
        reception_cell(res, 0, 8), reception_cell(res, 0, 9),
        reception_cell(res, 0, 10));
    cmd_reply(ctx, line);

    snprintf(line, sizeof(line),
        "  someone spoke after %s of %s replies, %s of %s volunteered lines",
        reception_cell(res, 0, 2), reception_cell(res, 0, 1),
        reception_cell(res, 0, 4), reception_cell(res, 0, 3));
    cmd_reply(ctx, line);
  }

  db_result_free(res);
  return(any);
}

static void
reception_show_days(const cmd_ctx_t *ctx, const char *const params[3])
{
  db_result_t *res = db_result_alloc();
  char         line[DISPLAY_RULE_SZ(DISPLAY_COLS)];

  if(reception_query("show days",
      "SELECT TO_CHAR(anchor_ts::date, 'MM-DD'), COUNT(*),"
      " ROUND(AVG(landed) FILTER (WHERE judge_model = $3), 1),"
      " ROUND(AVG(in_character) FILTER (WHERE judge_model = $3), 1),"
      " COUNT(*) FILTER (WHERE react_lines > 0)"
      " FROM chat_reception WHERE bot_name = $1"
      " AND anchor_ts > NOW() - $2::int * INTERVAL '1 day'"
      " GROUP BY anchor_ts::date ORDER BY anchor_ts::date DESC LIMIT 14",
      params, 3, res) == SUCCESS)
  {
    cmd_reply(ctx, "  day    turns  landed  in character  drew a line");
    strlcpy(line, "  ", sizeof(line));
    display_rule(line, sizeof(line), DISPLAY_COLS - 2);
    cmd_reply(ctx, line);

    for(uint32_t i = 0; i < res->rows; i++)
    {
      char landed[16];
      char fits[16];

      // "—" is three bytes and one column, which printf would miscount.
      strlcpy(landed, reception_cell(res, i, 2), sizeof(landed));
      strlcpy(fits,   reception_cell(res, i, 3), sizeof(fits));
      display_align_right(landed, sizeof(landed), 6);
      display_align_right(fits,   sizeof(fits),   12);

      snprintf(line, sizeof(line), "  %s  %5s  %s  %s  %11s",
          reception_cell(res, i, 0), reception_cell(res, i, 1), landed, fits,
          reception_cell(res, i, 4));
      cmd_reply(ctx, line);
    }
  }

  db_result_free(res);
}

// The turns behind the number, so a reader can disagree with it.
static void
reception_show_examples(const cmd_ctx_t *ctx, const char *const params[3],
    bool best)
{
  static const char *const captions[] = { "said", "room", "lesson" };
  db_result_t *res = db_result_alloc();
  char         sql[640];
  char         line[512];

  snprintf(sql, sizeof(sql),
      "SELECT TO_CHAR(r.anchor_ts, 'MM-DD HH24:MI'), c.channel, r.landed,"
      " r.reception, c.text, r.evidence, r.lesson"
      " FROM chat_reception r JOIN conversation_log c ON c.id = r.anchor_id"
      " WHERE r.bot_name = $1 AND r.judge_model = $3"
      " AND r.anchor_ts > NOW() - $2::int * INTERVAL '1 day'"
      " ORDER BY r.landed %s, r.anchor_id DESC LIMIT %d",
      best ? "DESC" : "ASC", RECEPTION_EXAMPLES);

  if(reception_query("show examples", sql, params, 3, res) == SUCCESS
      && res->rows > 0)
  {
    cmd_reply(ctx, best ? CLR_GREEN "  landed best" CLR_RESET
                        : CLR_RED "  landed worst" CLR_RESET);

    for(uint32_t i = 0; i < res->rows; i++)
    {
      snprintf(line, sizeof(line), "  %s  %s  " CLR_BOLD "%s/10" CLR_RESET
          "  %s", reception_cell(res, i, 0), reception_cell(res, i, 1),
          reception_cell(res, i, 2), reception_cell(res, i, 3));
      cmd_reply(ctx, line);

      for(uint32_t f = 0; f < 3; f++)
      {
        const char *cell = db_result_get(res, i, 4 + f);
        char        text[384];

        if(cell == NULL)
          continue;

        // 13 columns of indent and caption, one for the ellipsis.
        reception_flatten(cell, DISPLAY_COLS - 14, text, sizeof(text));
        snprintf(line, sizeof(line), "    " CLR_GRAY "%-7s" CLR_RESET "  %s",
            captions[f], text);
        cmd_reply(ctx, line);
      }
    }
  }

  db_result_free(res);
}

static void
cmd_show_bot_reception(const cmd_ctx_t *ctx)
{
  unsigned long  days = RECEPTION_DAYS_DEFAULT;
  char           days_s[16];
  char           judge[RECEPTION_MODEL_SZ] = "";
  const char    *params[3] = { bot_inst_name(ctx->bot), days_s, judge };

  if(ctx->parsed != NULL && ctx->parsed->argc > 0)
    days = strtoul(ctx->parsed->argv[0], NULL, 10);

  if(days == 0 || days > RECEPTION_DAYS_MAX)
  {
    cmd_reply(ctx, "days must be 1 to 365");
    return;
  }

  snprintf(days_s, sizeof(days_s), "%lu", days);

  if(!reception_show_summary(ctx, params, judge, sizeof(judge)))
    return;

  reception_show_days(ctx, params);
  reception_show_examples(ctx, params, false);
  reception_show_examples(ctx, params, true);
}

static const cmd_arg_desc_t ad_show_bot_reception[] = {
  { "days", CMD_ARG_DIGITS, CMD_ARG_OPTIONAL, 3, NULL },
};

// Admin-only: the examples quote one channel's lines wherever it is run.
static const cmd_decl_t show_bot_reception_decl = {
  .module      = "chat",
  .name        = "reception",
  .usage       = "show bot <name> reception [days]",
  .description = "How the room has been taking what a bot says",
  .help_long   =
      "Scores for each channel line the bot spoke, over the last 7 days\n"
      "or as many as you name, against the same stretch before it.\n"
      "'landed' is how far the room's reaction was the one this\n"
      "character would want; 'in character' is how well the line fits\n"
      "its personality file. Both are 0-10 from the model named by\n"
      "bot.<name>.behavior.soul.reception.model.\n"
      "\n"
      "The worst and best turns follow with the room's own words, so\n"
      "you can check the judge against your own reading. Nothing here\n"
      "is ever shown to the bot.",
  .group       = USERNS_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_show_bot_reception,
  .parent_path = "show/bot",
  .arg_desc    = ad_show_bot_reception,
  .arg_count   = (uint8_t)(sizeof(ad_show_bot_reception)
                 / sizeof(ad_show_bot_reception[0])),
};

bool
chatbot_reception_register(void)
{
  return(cmd_register(&show_bot_reception_decl));
}

void
chatbot_reception_ensure_schema(void)
{
  // One row per bot turn, and the row is also the record that the turn
  // was dealt with. It quotes the room, so it goes when the line does.
  // judge_model is NULL on a turn that was counted and not judged.
  (void)db_exec(
      "CREATE TABLE IF NOT EXISTS chat_reception ("
      " anchor_id        BIGINT       PRIMARY KEY"
      "  REFERENCES conversation_log(id) ON DELETE CASCADE,"
      " bot_name         VARCHAR(64)  NOT NULL,"
      " anchor_ts        TIMESTAMPTZ  NOT NULL,"
      " judged_at        TIMESTAMPTZ  NOT NULL DEFAULT NOW(),"
      " replying         BOOLEAN      NOT NULL,"
      " react_lines      SMALLINT     NOT NULL,"
      " react_people     SMALLINT     NOT NULL,"
      " react_to_bot     SMALLINT     NOT NULL,"
      " first_react_secs INTEGER,"
      " persona          VARCHAR(64)  NOT NULL,"
      " judge_model      VARCHAR(64),"
      " reception        VARCHAR(16),"
      " in_character     SMALLINT,"
      " landed           SMALLINT,"
      " evidence         TEXT,"
      " lesson           TEXT"
      ")", RECEPTION_CTX);

  (void)db_exec(
      "CREATE INDEX IF NOT EXISTS idx_chat_reception_bot_ts"
      " ON chat_reception(bot_name, anchor_ts DESC)", RECEPTION_CTX);
}
