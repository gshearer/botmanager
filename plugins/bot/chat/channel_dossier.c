// botmanager — MIT
// The channel dossier: once a week a model reads what a room said and
// keeps a list of what a newcomer would misread without. Code checks
// every line it cites and counts the weeks and people behind each entry;
// a reply prompt sees the list only where in_prompt is set.

#define CHANDOSS_INTERNAL
#include "channel_dossier.h"

#include "alloc.h"
#include "clam.h"
#include "cmd.h"
#include "colors.h"
#include "common.h"
#include "display.h"
#include "kv.h"
#include "task.h"
#include "when.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool
chandoss_query(const char *what, const char *sql, const char *const *params,
    uint16_t n_params, db_result_t *res)
{
  if(db_query_params(sql, params, n_params, res) == SUCCESS && res->ok)
    return(SUCCESS);

  clam(CLAM_WARN, CHANDOSS_CTX, "%s: %s", what, res->error);
  return(FAIL);
}

// ---------- the stretch to read ----------

static void
chandoss_slice_clear(chandoss_sweep_t *sw)
{
  if(sw->notes  != NULL) mem_free(sw->notes);
  if(sw->lines  != NULL) mem_free(sw->lines);
  if(sw->prompt != NULL) mem_free(sw->prompt);

  sw->notes   = NULL;
  sw->lines   = NULL;
  sw->prompt  = NULL;
  sw->n_notes = 0;
  sw->n_lines = 0;
}

// The oldest finished week nobody in the namespace has read yet.
static bool
chandoss_slice_next(chandoss_sweep_t *sw)
{
  db_result_t *res = db_result_alloc();
  char         kinds[MEM_PUBLIC_KINDS_SZ];
  char         sql[MEM_PUBLIC_KINDS_SZ + 2048];
  char         ns[16];
  const char  *params[] = { sw->bot_name, ns };
  bool         found    = false;

  memory_public_kinds(kinds);
  snprintf(ns,  sizeof(ns),  "%u", sw->room.ns_id);
  snprintf(sql, sizeof(sql), CHANDOSS_SLICE_SQL(MEM_ROW_PUBLIC_SQL), kinds);

  if(chandoss_query("next stretch", sql, params, 2, res) == SUCCESS
      && res->rows > 0)
  {
    db_result_copy(sw->room.method,  sizeof(sw->room.method),  res, 0, 0);
    db_result_copy(sw->room.channel, sizeof(sw->room.channel), res, 0, 1);
    sw->read_to  = db_result_get_i64(res, 0, 2, 0);
    sw->attempts = db_result_get_i64(res, 0, 3, 0);
    sw->last_id  = db_result_get_i64(res, 0, 4, 0);
    found        = true;
  }

  db_result_free(res);
  return(found);
}

// Append the notebook so far, remembering which ids the model may name.
// A rejected entry is printed without one, so no answer can revive it.
static bool
chandoss_load_notes(chandoss_sweep_t *sw, FILE *out)
{
  db_result_t *res = db_result_alloc();
  char         ns[16];
  const char  *params[] = { ns, sw->room.method, sw->room.channel };
  bool         rejected = false;

  snprintf(ns, sizeof(ns), "%u", sw->room.ns_id);

  if(chandoss_query("notebook",
      "SELECT id, state, kind, text FROM chat_channel_notes"
      " WHERE ns_id = $1::int AND method = $2 AND channel = $3"
      " ORDER BY state = 2, id", params, 3, res) != SUCCESS)
  {
    db_result_free(res);
    return(FAIL);
  }

  sw->notes = mem_alloc("chat", "chandoss_notes",
      (res->rows + 1) * sizeof(*sw->notes));
  fputs("<<<NOTEBOOK SO FAR>>>\n", out);

  for(uint32_t i = 0; i < res->rows; i++)
  {
    int64_t     id    = db_result_get_i64(res, i, 0, 0);
    int64_t     state = db_result_get_i64(res, i, 1, 0);
    const char *kind  = db_result_get(res, i, 2);
    const char *text  = db_result_get(res, i, 3);

    if(state == CHANDOSS_DROPPED)
    {
      if(!rejected)
        fputs("<<<REJECTED, never add these or anything like them>>>\n", out);

      rejected = true;
      fprintf(out, "- %s\n", text);
      continue;
    }

    sw->notes[sw->n_notes].id      = id;
    sw->notes[sw->n_notes++].state = (chandoss_state_t)state;
    fprintf(out, "%" PRId64 ". (%s%s) %s\n", id, kind,
        state == CHANDOSS_PINNED ? ", fixed" : "", text);
  }

  if(sw->n_notes == 0)
    fputs("(empty)\n", out);

  db_result_free(res);
  return(SUCCESS);
}

// Append the room's lines, remembering their ids. People only: the
// query leaves out what this bot said and the loop leaves out every
// other bot, so a room is not described by what its bots do there.
static bool
chandoss_load_lines(chandoss_sweep_t *sw, FILE *out)
{
  db_result_t *res = db_result_alloc();
  char         ns[16];
  char         from[24];
  char         to[24];
  const char  *params[] = { sw->bot_name, ns, sw->room.method,
                            sw->room.channel, from, to };

  snprintf(ns,   sizeof(ns),   "%u", sw->room.ns_id);
  snprintf(from, sizeof(from), "%" PRId64, sw->read_to);
  snprintf(to,   sizeof(to),   "%" PRId64, sw->last_id);

  if(chandoss_query("lines",
      "SELECT c.id, TO_CHAR(c.ts, 'Dy YYYY-MM-DD HH24:MI'), d.display_label,"
      " c.text FROM conversation_log c JOIN dossier d ON d.id = c.dossier_id"
      " WHERE c.bot_name = $1 AND c.ns_id = $2::int AND c.method = $3"
      " AND c.channel = $4 AND c.kind <> 2"
      " AND c.id > $5::bigint AND c.id <= $6::bigint ORDER BY c.id",
      params, 6, res) != SUCCESS)
  {
    db_result_free(res);
    return(FAIL);
  }

  sw->lines = mem_alloc("chat", "chandoss_lines",
      (res->rows + 1) * sizeof(*sw->lines));
  fprintf(out, "<<<THE NEW STRETCH OF %s>>>\n", sw->room.channel);

  for(uint32_t i = 0; i < res->rows; i++)
  {
    int64_t     id   = db_result_get_i64(res, i, 0, 0);
    const char *who  = db_result_get(res, i, 2);
    const char *text = db_result_get(res, i, 3);
    char        flat[CHANDOSS_LINE_COLS * 4 + 8];

    if(who == NULL || text == NULL || extract_is_bot_name(who))
      continue;

    chatbot_flatten_line(text, CHANDOSS_LINE_COLS, flat, sizeof(flat));
    fprintf(out, "[%" PRId64 "] %s %s: %s\n", id, db_result_get(res, i, 1),
        who, flat);
    sw->lines[sw->n_lines++] = id;
  }

  fputs("<<<END>>>\n", out);
  db_result_free(res);
  return(SUCCESS);
}

static bool
chandoss_slice_load(chandoss_sweep_t *sw)
{
  char   now[96];
  char  *text = NULL;
  size_t len  = 0;
  FILE  *out  = open_memstream(&text, &len);
  bool   rc;

  if(out == NULL)
    return(FAIL);

  // Also what makes a second attempt a different question: a server that
  // seeds its sampler from the prompt answers an identical one alike.
  when_fmt_now(time(NULL), now, sizeof(now));
  fprintf(out, "It is now %s.\n\n", now);

  rc = (chandoss_load_notes(sw, out) == SUCCESS
      && chandoss_load_lines(sw, out) == SUCCESS) ? SUCCESS : FAIL;

  if(fclose(out) != 0)
    rc = FAIL;

  if(rc == SUCCESS)
    sw->prompt = mem_strdup("chat", "chandoss_prompt", text);

  free(text);
  return(rc);
}

// ---------- keeping what it said ----------

static void
chandoss_lines_param(const chandoss_op_t *op, char *dst, size_t cap)
{
  size_t pos = 0;

  for(size_t i = 0; i < op->n_lines && pos < cap; i++)
    pos += (size_t)snprintf(dst + pos, cap - pos, "%c%" PRId64,
        i == 0 ? '{' : ',', op->lines[i]);

  strlcat(dst, "}", cap);
}

static bool
chandoss_save_op(db_txn_t *txn, const chandoss_room_t *room,
    const chandoss_op_t *op)
{
  db_result_t *res = db_result_alloc();
  char         ns[16];
  char         id[24];
  char         lines[CHANDOSS_OP_LINES_MAX * 21 + 4] = "{";
  const char  *add[]    = { ns, room->method, room->channel, op->kind,
                            op->text };
  const char  *revise[] = { id, op->text };
  const char  *cite[]   = { id, lines };
  bool         rc       = SUCCESS;

  snprintf(ns, sizeof(ns), "%u", room->ns_id);
  snprintf(id, sizeof(id), "%" PRId64, op->note_id);
  chandoss_lines_param(op, lines, sizeof(lines));

  if(op->note_id == 0)
  {
    rc = db_txn_query_params(txn,
        "INSERT INTO chat_channel_notes (ns_id, method, channel, kind, text)"
        " VALUES ($1::int, $2, $3, $4, $5) RETURNING id", add, 5, res);

    if(rc == SUCCESS)
      db_result_copy(id, sizeof(id), res, 0, 0);
  }

  // Asked again here because the operator may have fixed or dropped the
  // entry in the minutes the model was reading.
  else if(op->text[0] != '\0')
    rc = db_txn_query_params(txn,
        "UPDATE chat_channel_notes SET text = $2, updated_at = NOW()"
        " WHERE id = $1::bigint AND state = 0", revise, 2, res);

  db_result_free(res);

  if(rc != SUCCESS)
    return(FAIL);

  res = db_result_alloc();
  rc  = db_txn_query_params(txn,
      "INSERT INTO chat_channel_evidence (note_id, line_id)"
      " SELECT n.id, c.id FROM chat_channel_notes n, conversation_log c"
      " WHERE n.id = $1::bigint AND c.id = ANY($2::bigint[])"
      " ON CONFLICT DO NOTHING", cite, 2, res);

  db_result_free(res);
  return(rc);
}

// Move the room's mark past this stretch, writing what `answer` said
// (NULL = nothing) with it or not at all. Two bots may collect in one
// channel: whoever moves the mark first has read it, and the other's
// answer is thrown away.
static bool
chandoss_save(const chandoss_sweep_t *sw, const chandoss_answer_t *answer)
{
  db_result_t *res;
  char         err[DB_ERROR_SZ];
  char         ns[16];
  char         from[24];
  char         to[24];
  const char  *params[] = { ns, sw->room.method, sw->room.channel, from, to };
  db_txn_t    *txn      = db_txn_begin(err, sizeof(err));
  bool         ok;

  if(txn == NULL)
  {
    clam(CLAM_WARN, CHANDOSS_CTX, "save %s: %s", sw->room.channel, err);
    return(FAIL);
  }

  snprintf(ns,   sizeof(ns),   "%u", sw->room.ns_id);
  snprintf(from, sizeof(from), "%" PRId64, sw->read_to);
  snprintf(to,   sizeof(to),   "%" PRId64, sw->last_id);

  res = db_result_alloc();
  ok  = (db_txn_query_params(txn,
      "INSERT INTO chat_channel_reads AS r (ns_id, method, channel, read_to)"
      " VALUES ($1::int, $2, $3, $5::bigint)"
      " ON CONFLICT (ns_id, method, channel) DO UPDATE"
      " SET read_to = EXCLUDED.read_to, attempts = 0, read_at = NOW()"
      " WHERE r.read_to = $4::bigint RETURNING read_to",
      params, 5, res) == SUCCESS);

  if(ok && res->rows == 0)
  {
    clam(CLAM_INFO, CHANDOSS_CTX, "bot=%s %s was read by another bot first",
        sw->bot_name, sw->room.channel);
    db_result_free(res);
    db_txn_rollback(txn);
    return(SUCCESS);
  }

  db_result_free(res);

  for(size_t i = 0; ok && answer != NULL && i < answer->n_ops; i++)
    ok = (chandoss_save_op(txn, &sw->room, &answer->ops[i]) == SUCCESS);

  if(!ok)
  {
    clam(CLAM_WARN, CHANDOSS_CTX, "save %s: a statement failed",
        sw->room.channel);
    db_txn_rollback(txn);
    return(FAIL);
  }

  return(db_txn_commit(txn));
}

// A reading that came to nothing. The stretch is asked about again next
// time, and given up on after CHANDOSS_ATTEMPTS_MAX so that one week
// cannot hold back every later one.
static void
chandoss_miss(const chandoss_sweep_t *sw)
{
  db_result_t *res;
  char         ns[16];
  const char  *params[] = { ns, sw->room.method, sw->room.channel };
  bool         give_up  = (sw->attempts + 1 >= CHANDOSS_ATTEMPTS_MAX);

  clam(CLAM_WARN, CHANDOSS_CTX, "bot=%s %s unusable reading from '%s'%s",
      sw->bot_name, sw->room.channel, sw->model,
      give_up ? ", stretch skipped" : "");

  if(give_up)
  {
    (void)chandoss_save(sw, NULL);
    return;
  }

  snprintf(ns, sizeof(ns), "%u", sw->room.ns_id);
  res = db_result_alloc();
  (void)chandoss_query("count attempt",
      "INSERT INTO chat_channel_reads AS r (ns_id, method, channel, attempts)"
      " VALUES ($1::int, $2, $3, 1)"
      " ON CONFLICT (ns_id, method, channel) DO UPDATE"
      " SET attempts = r.attempts + 1", params, 3, res);
  db_result_free(res);
}

// ---------- the sweep ----------

static void
chandoss_free(chandoss_sweep_t *sw)
{
  chandoss_slice_clear(sw);

  if(sw->reply != NULL)
    mem_free(sw->reply);

  chatbot_hold_unlink(&sw->hold);
  mem_free(sw);
}

// End a sweep that left the tick. The latch goes first: a teardown
// waiting on the hold may free the schedule once it is unlinked.
static void
chandoss_finish(chandoss_sweep_t *sw)
{
  soul_chore_done(sw->sched, sw->chore);
  chandoss_free(sw);
}

// The second half of a reading, on a task worker because it writes to
// the database.
static void
chandoss_read_task(task_t *t)
{
  chandoss_sweep_t  *sw = t->data;
  chandoss_answer_t *answer;
  bool               ok;

  t->state = TASK_ENDED;

  if(chatbot_hold_disowned(&sw->hold))
  {
    chandoss_finish(sw);
    return;
  }

  answer = mem_alloc("chat", "chandoss_answer", sizeof(*answer));
  ok     = (chandoss_answer_parse(sw->reply, sw->notes, sw->n_notes,
      sw->lines, sw->n_lines, answer) == SUCCESS
      && chandoss_save(sw, answer) == SUCCESS);

  if(ok)
    clam(CLAM_INFO, CHANDOSS_CTX,
        "bot=%s %s read %zu line(s) to %" PRId64 ": %zu change(s), %u refused",
        sw->bot_name, sw->room.channel, sw->n_lines, sw->last_id,
        answer->n_ops, answer->refused);

  else
    chandoss_miss(sw);

  mem_free(answer);

  if(sw->reply != NULL)
  {
    mem_free(sw->reply);
    sw->reply = NULL;
  }

  if(!ok || !chandoss_advance(sw))
    chandoss_finish(sw);
}

// Curl worker: copy and get out. A model that could not be reached
// leaves the mark where it was and costs no attempt.
static void
chandoss_done(const llm_chat_response_t *resp)
{
  chandoss_sweep_t *sw = resp->user_data;

  if(!chatbot_hold_disowned(&sw->hold))
  {
    if(!resp->ok)
      clam(CLAM_WARN, CHANDOSS_CTX, "bot=%s '%s' failed (http %ld)%s%s",
          sw->bot_name, sw->model, resp->http_status,
          resp->error != NULL ? ": " : "",
          resp->error != NULL ? resp->error : "");

    else
    {
      if(resp->content != NULL)
        sw->reply = mem_strdup("chat", "chandoss_reply", resp->content);

      if(task_add(CHANDOSS_CTX, TASK_THREAD, 200, chandoss_read_task, sw)
          != NULL)
        return;
    }
  }

  chandoss_finish(sw);
}

// True when the model has the stretch, and with it the sweep.
static bool
chandoss_submit(chandoss_sweep_t *sw)
{
  llm_message_t      messages[2];
  llm_chat_params_t  params;
  bool               airborne;

  memset(messages, 0, sizeof(messages));
  messages[0].role    = LLM_ROLE_SYSTEM;
  messages[0].content = CHANDOSS_SYSTEM;
  messages[1].role    = LLM_ROLE_USER;
  messages[1].content = sw->prompt;

  memset(&params, 0, sizeof(params));
  params.temperature  = 0.3f;
  params.timeout_secs = CHANDOSS_TIMEOUT_SECS;
  params.purpose      = "channel dossier";
  params.max_tokens   = (uint32_t)kv_get_bot_uint(sw->bot_name,
      "behavior.soul.channel_dossier.max_tokens");
  params.effort       = chatbot_bot_effort(sw->bot_name,
      "behavior.soul.channel_dossier.reasoning_effort");

  airborne = (llm_chat_submit(sw->model, &params, messages, 2,
      chandoss_done, NULL, sw) == SUCCESS);

  // On success the callback may already have freed the sweep.
  if(!airborne)
    clam(CLAM_WARN, CHANDOSS_CTX, "bot=%s could not ask '%s'",
        sw->bot_name, sw->model);

  return(airborne);
}

// Take stretches until one is with the model (true; the callback owns
// the sweep) or there is nothing more to do this run (false; the caller
// still does).
static bool
chandoss_advance(chandoss_sweep_t *sw)
{
  while(sw->budget > 0 && chandoss_slice_next(sw))
  {
    sw->budget--;
    chandoss_slice_clear(sw);

    if(chandoss_slice_load(sw) != SUCCESS)
      return(false);

    if(sw->n_lines > 0)
      return(chandoss_submit(sw));

    // Nobody but bots spoke.
    if(chandoss_save(sw, NULL) != SUCCESS)
      return(false);
  }

  return(false);
}

bool
chatbot_channel_dossier_run(soul_sched_t *sched, uint32_t chore,
    chatbot_state_t *st, const char *bot_name, uint32_t ns_id)
{
  chandoss_sweep_t *sw;
  const char       *model;

  if(kv_get_bot_uint(bot_name, "behavior.soul.channel_dossier.enabled") == 0)
    return(false);

  model = kv_get_bot_str(bot_name, "behavior.soul.channel_dossier.model");

  if(model == NULL || model[0] == '\0')
    model = kv_get_bot_str(bot_name, "chat_model");

  if(model == NULL || model[0] == '\0')
    model = kv_get_str("llm.default_chat_model");

  if(model == NULL || model[0] == '\0')
    return(false);

  sw = mem_alloc("chat", "chandoss_sweep", sizeof(*sw));
  memset(sw, 0, sizeof(*sw));
  chatbot_hold_link(&sw->hold, st, sw);

  sw->sched      = sched;
  sw->chore      = chore;
  sw->room.ns_id = ns_id;
  sw->budget     = (uint32_t)kv_get_bot_uint(bot_name,
      "behavior.soul.channel_dossier.max_per_sweep");
  strlcpy(sw->bot_name, bot_name, sizeof(sw->bot_name));
  strlcpy(sw->model,    model,    sizeof(sw->model));

  if(chandoss_advance(sw))
    return(true);

  chandoss_free(sw);
  return(false);
}

// ---------- the prompt ----------

char *
chatbot_channel_dossier_lines(uint32_t ns_id, const char *method,
    const char *channel)
{
  db_result_t *res = db_result_alloc();
  char         ns[16];
  char         limit[16];
  const char  *params[] = { ns, method, channel, limit };
  char        *out      = NULL;
  size_t       cap;

  snprintf(ns,    sizeof(ns),    "%u", ns_id);
  snprintf(limit, sizeof(limit), "%d", CHANDOSS_PROMPT_LINES);

  if(chandoss_query("prompt lines",
      "SELECT text FROM (" CHANDOSS_NOTES_SQL ") v WHERE shown"
      " ORDER BY state DESC, weeks DESC, id LIMIT $4::int",
      params, 4, res) == SUCCESS && res->rows > 0)
  {
    cap    = res->rows * (CHANDOSS_TEXT_SZ + 4);
    out    = mem_alloc("chat", "chandoss_lines", cap);
    out[0] = '\0';

    for(uint32_t i = 0; i < res->rows; i++)
    {
      const char *text = db_result_get(res, i, 0);
      char        flat[CHANDOSS_TEXT_SZ];

      chatbot_flatten_line(text != NULL ? text : "", CHANDOSS_TEXT_COLS, flat,
          sizeof(flat));
      strlcat(out, "- ",  cap);
      strlcat(out, flat,  cap);
      strlcat(out, "\n",  cap);
    }
  }

  db_result_free(res);
  return(out);
}

// ---------- /show bot <name> channel <channel> [all|<id>] ----------

static bool
chandoss_room_of(const cmd_ctx_t *ctx, bot_inst_t *bot, const char *channel,
    chandoss_room_t *room)
{
  namespace_t   *ns = bot_get_namespace(bot);
  method_inst_t *m  = bot_first_method(bot);
  bool           rc = (ns != NULL && m != NULL) ? SUCCESS : FAIL;

  if(rc == SUCCESS)
  {
    room->ns_id = ns->id;
    strlcpy(room->method,  method_inst_kind(m), sizeof(room->method));
    strlcpy(room->channel, channel,             sizeof(room->channel));
  }

  else
    cmd_reply(ctx, "that bot has no namespace or no method bound");

  if(m != NULL)
    method_release(m);

  return(rc);
}

static const char *
chandoss_yn(const char *bot_name, const char *key)
{
  return(kv_get_bot_uint(bot_name, key) != 0
      ? CLR_GREEN "on" CLR_RESET : CLR_GRAY "off" CLR_RESET);
}

static void
chandoss_show_list(const cmd_ctx_t *ctx, const chandoss_room_t *room,
    bool all)
{
  db_result_t *res  = db_result_alloc();
  const char  *bot  = bot_inst_name(ctx->bot);
  uint32_t     used = 0;
  char         ns[16];
  const char  *params[] = { ns, room->method, room->channel };
  char         line[CHANDOSS_TEXT_SZ + 160];

  snprintf(ns, sizeof(ns), "%u", room->ns_id);

  if(chandoss_query("show list",
      "SELECT id, kind, text, state, weeks, people,"
      " COALESCE(TO_CHAR(last, 'MM-DD'), '-'), shown::int,"
      " (SELECT TO_CHAR(c.ts, 'YYYY-MM-DD') FROM chat_channel_reads r"
      "  JOIN conversation_log c ON c.id = r.read_to WHERE r.ns_id = $1::int"
      "  AND r.method = $2 AND r.channel = $3)"
      " FROM (" CHANDOSS_NOTES_SQL ") v"
      " ORDER BY shown DESC, state = 2, weeks DESC, id", params, 3, res)
      != SUCCESS)
  {
    cmd_reply(ctx, "query failed");
    db_result_free(res);
    return;
  }

  for(uint32_t i = 0; i < res->rows; i++)
    used += (uint32_t)db_result_get_i64(res, i, 7, 0);

  snprintf(line, sizeof(line),
      CLR_BOLD "%s" CLR_RESET "  ·  %u of %u entries strong enough to use"
      "  ·  read up to %s", room->channel, used, res->rows,
      res->rows > 0 && db_result_get(res, 0, 8) != NULL
          ? db_result_get(res, 0, 8) : "—");
  cmd_reply(ctx, line);

  snprintf(line, sizeof(line), "  %s: collecting %s  ·  in its prompts %s",
      bot, chandoss_yn(bot, "behavior.soul.channel_dossier.enabled"),
      chandoss_yn(bot, "behavior.channel_dossier.in_prompt"));
  cmd_reply(ctx, line);

  for(uint32_t i = 0; i < res->rows; i++)
  {
    int64_t     state = db_result_get_i64(res, i, 3, 0);
    bool        shown = db_result_get_i64(res, i, 7, 0) != 0;
    const char *mark  = state == CHANDOSS_PINNED  ? CLR_GREEN "pinned  "
                      : state == CHANDOSS_DROPPED ? CLR_RED "dropped  " : "";

    if(!shown && !all)
      break;

    snprintf(line, sizeof(line),
        "  %s%4s" CLR_RESET "  %s" CLR_GRAY "%s wk, %s ppl, last %s, %s"
        CLR_RESET "  %s", shown ? CLR_BOLD : CLR_GRAY, db_result_get(res, i, 0),
        mark, db_result_get(res, i, 4), db_result_get(res, i, 5),
        db_result_get(res, i, 6), db_result_get(res, i, 1),
        db_result_get(res, i, 2));
    cmd_reply(ctx, line);
  }

  db_result_free(res);
}

// The room's own words behind one entry, newest first.
static void
chandoss_show_evidence(const cmd_ctx_t *ctx, const chandoss_room_t *room,
    const char *id)
{
  db_result_t *res = db_result_alloc();
  char         ns[16];
  char         limit[16];
  const char  *params[] = { ns, room->method, room->channel, id, limit };
  char         line[CHANDOSS_TEXT_SZ + 160];

  snprintf(ns,    sizeof(ns),    "%u", room->ns_id);
  snprintf(limit, sizeof(limit), "%d", CHANDOSS_SHOW_LINES);

  if(chandoss_query("show evidence",
      "SELECT n.text, TO_CHAR(c.ts, 'YYYY-MM-DD HH24:MI'),"
      " COALESCE(d.display_label, 'someone'), c.text,"
      " COUNT(c.id) OVER ()"
      " FROM chat_channel_notes n"
      " LEFT JOIN chat_channel_evidence e ON e.note_id = n.id"
      " LEFT JOIN conversation_log c ON c.id = e.line_id"
      " LEFT JOIN dossier d ON d.id = c.dossier_id"
      " WHERE n.ns_id = $1::int AND n.method = $2 AND n.channel = $3"
      " AND n.id = $4::bigint ORDER BY c.ts DESC LIMIT $5::int",
      params, 5, res) != SUCCESS || res->rows == 0)
    cmd_reply(ctx, "no such entry in that channel");

  else
  {
    snprintf(line, sizeof(line), CLR_BOLD "%s" CLR_RESET "  %s", id,
        db_result_get(res, 0, 0));
    cmd_reply(ctx, line);

    snprintf(line, sizeof(line), "  %s line(s) behind it, newest first",
        db_result_get(res, 0, 4));
    cmd_reply(ctx, line);

    for(uint32_t i = 0; i < res->rows && db_result_get(res, i, 3) != NULL; i++)
    {
      char text[256];

      chatbot_flatten_line(db_result_get(res, i, 3), DISPLAY_COLS, text,
          sizeof(text));
      snprintf(line, sizeof(line), "  " CLR_GRAY "%s" CLR_RESET "  %s: %s",
          db_result_get(res, i, 1), db_result_get(res, i, 2), text);
      cmd_reply(ctx, line);
    }
  }

  db_result_free(res);
}

static void
cmd_show_bot_channel(const cmd_ctx_t *ctx)
{
  const char      *which = ctx->parsed->argc > 1 ? ctx->parsed->argv[1] : "";
  chandoss_room_t  room;

  if(chandoss_room_of(ctx, ctx->bot, ctx->parsed->argv[0], &room) != SUCCESS)
    return;

  if(which[0] >= '0' && which[0] <= '9')
    chandoss_show_evidence(ctx, &room, which);

  else
    chandoss_show_list(ctx, &room, strcmp(which, "all") == 0);
}

static bool
chandoss_which_valid(const char *s)
{
  return(strcmp(s, "all") == 0
      || (strlen(s) <= 18 && s[strspn(s, "0123456789")] == '\0'));
}

static const cmd_arg_desc_t ad_show_bot_channel[] = {
  { "channel", CMD_ARG_CHANNEL, CMD_ARG_REQUIRED, METHOD_CHANNEL_SZ - 1, NULL },
  { "all|id",  CMD_ARG_CUSTOM,  CMD_ARG_OPTIONAL, 18, chandoss_which_valid },
};

// Admin-only: the evidence quotes one channel's lines wherever it is run.
static const cmd_decl_t show_bot_channel_decl = {
  .module      = "chat",
  .name        = "channel",
  .usage       = "show bot <name> channel <channel> [all|<id>]",
  .description = "What the bots have learned about a channel",
  .help_long   =
      "The channel's dossier: slang, running jokes, rituals and shared\n"
      "history that a newcomer would misread the room without. Every bot\n"
      "in the namespace shares one list per channel, and a model reads\n"
      "each week of the room once it is over to keep it up to date.\n"
      "\n"
      "By default you see the entries strong enough to use: pinned ones,\n"
      "and learned ones seen in at least 5 weeks, from at least 3\n"
      "people, and not gone quiet for 8 weeks. 'all' adds the weaker and\n"
      "dropped ones, and an entry's number shows the lines behind it.\n"
      "Correct the list with 'dossier channel'.\n"
      "\n"
      "bot.<name>.behavior.soul.channel_dossier.enabled makes a bot\n"
      "collect; bot.<name>.behavior.channel_dossier.in_prompt lets it\n"
      "use the list.\n"
      "\n"
      "Examples:\n"
      "  show bot mybot channel #lobby\n"
      "  show bot mybot channel #lobby all\n"
      "  show bot mybot channel #lobby 42",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_show_bot_channel,
  .parent_path = "show/bot",
  .arg_desc    = ad_show_bot_channel,
  .arg_count   = (uint8_t)(sizeof(ad_show_bot_channel)
                 / sizeof(ad_show_bot_channel[0])),
};

// ---------- /dossier channel add | edit | pin | drop | release ----------

static void
chandoss_reply_changed(const cmd_ctx_t *ctx, bool rc, const db_result_t *res,
    const char *done)
{
  char line[96];

  if(rc != SUCCESS)
    cmd_reply(ctx, "query failed");

  else if(res->rows == 0)
    cmd_reply(ctx, "no such entry");

  else
  {
    snprintf(line, sizeof(line), "entry %s %s", db_result_get(res, 0, 0),
        done);
    cmd_reply(ctx, line);
  }
}

static void
cmd_dossier_channel_add(const cmd_ctx_t *ctx)
{
  const char *const *argv = ctx->parsed->argv;
  bot_inst_t        *bot  = bot_find(argv[0]);
  chandoss_room_t    room;
  db_result_t       *res;
  char               ns[16];
  const char        *params[] = { ns, room.method, room.channel, argv[2],
                                  argv[3] };
  bool               rc;

  if(bot == NULL)
  {
    cmd_reply(ctx, "no such bot");
    return;
  }

  if(!chandoss_kind_valid(argv[2]))
  {
    cmd_reply(ctx, "kind is one of language, joke, ritual, taste, history,"
        " people, storyline, norm");
    return;
  }

  if(chandoss_room_of(ctx, bot, argv[1], &room) != SUCCESS)
    return;

  snprintf(ns, sizeof(ns), "%u", room.ns_id);
  res = db_result_alloc();
  rc  = chandoss_query("add",
      "INSERT INTO chat_channel_notes (ns_id, method, channel, kind, text,"
      " state) VALUES ($1::int, $2, $3, $4, $5, 1) RETURNING id",
      params, 5, res);

  chandoss_reply_changed(ctx, rc, res, "added and pinned");
  db_result_free(res);
}

static void
cmd_dossier_channel_edit(const cmd_ctx_t *ctx)
{
  const char  *params[] = { ctx->parsed->argv[0], ctx->parsed->argv[1] };
  db_result_t *res      = db_result_alloc();
  bool         rc       = chandoss_query("edit",
      "UPDATE chat_channel_notes SET text = $2, state = 1, updated_at = NOW()"
      " WHERE id = $1::bigint RETURNING id", params, 2, res);

  chandoss_reply_changed(ctx, rc, res, "rewritten and pinned");
  db_result_free(res);
}

static void
chandoss_set_state(const cmd_ctx_t *ctx, chandoss_state_t state,
    const char *done)
{
  char         cell[16];
  const char  *params[] = { ctx->parsed->argv[0], cell };
  db_result_t *res      = db_result_alloc();
  bool         rc;

  snprintf(cell, sizeof(cell), "%d", (int)state);
  rc = chandoss_query("set state",
      "UPDATE chat_channel_notes SET state = $2::smallint, updated_at = NOW()"
      " WHERE id = $1::bigint RETURNING id", params, 2, res);

  chandoss_reply_changed(ctx, rc, res, done);
  db_result_free(res);
}

static void
cmd_dossier_channel_pin(const cmd_ctx_t *ctx)
{
  chandoss_set_state(ctx, CHANDOSS_PINNED, "pinned");
}

static void
cmd_dossier_channel_drop(const cmd_ctx_t *ctx)
{
  chandoss_set_state(ctx, CHANDOSS_DROPPED, "dropped");
}

static void
cmd_dossier_channel_release(const cmd_ctx_t *ctx)
{
  chandoss_set_state(ctx, CHANDOSS_LEARNED, "back in the bots' hands");
}

static void
cmd_dossier_channel_root(const cmd_ctx_t *ctx)
{
  cmd_reply(ctx, "dossier channel: add | edit | pin | drop | release");
}

static const cmd_arg_desc_t ad_dossier_channel_add[] = {
  { "bot",     CMD_ARG_ALNUM,   CMD_ARG_REQUIRED, BOT_NAME_SZ - 1,       NULL },
  { "channel", CMD_ARG_CHANNEL, CMD_ARG_REQUIRED, METHOD_CHANNEL_SZ - 1, NULL },
  { "kind",    CMD_ARG_ALNUM,   CMD_ARG_REQUIRED, CHANDOSS_KIND_SZ - 1,  NULL },
  { "text",    CMD_ARG_NONE,    CMD_ARG_REQUIRED | CMD_ARG_REST, 0,      NULL },
};

static const cmd_arg_desc_t ad_dossier_channel_edit[] = {
  { "id",   CMD_ARG_DIGITS, CMD_ARG_REQUIRED,                18, NULL },
  { "text", CMD_ARG_NONE,   CMD_ARG_REQUIRED | CMD_ARG_REST, 0,  NULL },
};

static const cmd_arg_desc_t ad_dossier_channel_id[] = {
  { "id", CMD_ARG_DIGITS, CMD_ARG_REQUIRED, 18, NULL },
};

#define CHANDOSS_ADMIN_DECL(verb, desc, args, help, n_args, fn) \
  { .module      = "dossier", \
    .name        = verb, \
    .usage       = "dossier channel " verb args, \
    .description = desc, \
    .help_long   = help, \
    .group       = NAMESPACE_GROUP_ADMIN, \
    .level       = 100, \
    .scope       = CMD_SCOPE_ANY, \
    .methods     = METHOD_T_ANY, \
    .cb          = fn, \
    .parent_path = "dossier/channel", \
    .arg_desc    = n_args, \
    .arg_count   = (uint8_t)(sizeof(n_args) / sizeof(n_args[0])) }

static const cmd_decl_t dossier_channel_decl = {
  .module      = "dossier",
  .name        = "channel",
  .usage       = "dossier channel <add|edit|pin|drop|release> ...",
  .description = "Correct what the bots have learned about a channel",
  .help_long   =
      "Hand corrections to a channel's dossier, the list every bot in a\n"
      "namespace shares. Entry numbers come from\n"
      "'show bot <name> channel <channel>'.\n"
      "\n"
      "  add      write an entry yourself; it is pinned\n"
      "  edit     replace an entry's sentence; it is pinned\n"
      "  pin      always use it, and never let a reading change it\n"
      "  drop     never use it, and never let a reading learn it again\n"
      "  release  undo a pin or a drop\n"
      "\n"
      "A sentence that begins with a quotation mark must be wrapped whole\n"
      "in another pair, or the command takes its first mark as its own.\n"
      "\n"
      "Examples:\n"
      "  dossier channel add mybot #lobby joke the toaster is a person\n"
      "  dossier channel drop 42",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_dossier_channel_root,
  .parent_path = "dossier",
};

static const cmd_decl_t dossier_channel_verbs[] = {
  CHANDOSS_ADMIN_DECL("add", "Write a channel entry yourself",
      " <bot> <channel> <kind> <text>",
      "Adds an entry to the channel's dossier for the namespace <bot>\n"
      "belongs to. It is pinned: always used, never changed by a\n"
      "reading. <kind> is one of language, joke, ritual, taste,\n"
      "history, people, storyline or norm.\n"
      "\n"
      "Example:\n"
      "  dossier channel add mybot #lobby language gg means good game",
      ad_dossier_channel_add, cmd_dossier_channel_add),
  CHANDOSS_ADMIN_DECL("edit", "Rewrite a channel entry",
      " <id> <text>",
      "Replaces entry <id>'s sentence and pins it, so a reading never\n"
      "changes it back.\n"
      "\n"
      "Example:\n"
      "  dossier channel edit 42 the toaster is the channel mascot",
      ad_dossier_channel_edit, cmd_dossier_channel_edit),
  CHANDOSS_ADMIN_DECL("pin", "Always use a channel entry, as it stands",
      " <id>",
      "Marks entry <id> always used, however weak its evidence, and\n"
      "never changed by a reading. 'dossier channel release' undoes it.",
      ad_dossier_channel_id, cmd_dossier_channel_pin),
  CHANDOSS_ADMIN_DECL("drop", "Never use a channel entry or relearn it",
      " <id>",
      "Marks entry <id> never used, and keeps a reading from learning\n"
      "it again. 'dossier channel release' undoes it.",
      ad_dossier_channel_id, cmd_dossier_channel_drop),
  CHANDOSS_ADMIN_DECL("release", "Undo a pin or a drop",
      " <id>",
      "Hands entry <id> back to the bots: readings may change it again,\n"
      "and it is used only while its evidence is strong enough.",
      ad_dossier_channel_id, cmd_dossier_channel_release),
};

bool
chatbot_channel_dossier_register(void)
{
  if(cmd_register(&show_bot_channel_decl) != SUCCESS
      || cmd_register(&dossier_channel_decl) != SUCCESS)
    return(FAIL);

  for(size_t i = 0; i < sizeof(dossier_channel_verbs)
      / sizeof(dossier_channel_verbs[0]); i++)
    if(cmd_register(&dossier_channel_verbs[i]) != SUCCESS)
      return(FAIL);

  return(SUCCESS);
}

void
chatbot_channel_dossier_ensure_schema(void)
{
  // `method` is a kind ("irc"), as it is in conversation_log, so two
  // networks in one namespace share a list for a channel of one name.
  (void)db_exec(
      "CREATE TABLE IF NOT EXISTS chat_channel_notes ("
      " id         BIGSERIAL    PRIMARY KEY,"
      " ns_id      INTEGER      NOT NULL REFERENCES namespace(id) ON DELETE CASCADE,"
      " method     VARCHAR(64)  NOT NULL,"
      " channel    VARCHAR(128) NOT NULL,"
      " kind       VARCHAR(16)  NOT NULL,"
      " text       TEXT         NOT NULL,"
      " state      SMALLINT     NOT NULL DEFAULT 0,"
      " created_at TIMESTAMPTZ  NOT NULL DEFAULT NOW(),"
      " updated_at TIMESTAMPTZ  NOT NULL DEFAULT NOW()"
      ")", CHANDOSS_CTX);

  (void)db_exec(
      "CREATE INDEX IF NOT EXISTS idx_chat_channel_notes_room"
      " ON chat_channel_notes(ns_id, method, channel)", CHANDOSS_CTX);

  // The lines that show an entry. Its weeks, people and age are counted
  // from these, so an entry weakens as the log it rests on expires.
  (void)db_exec(
      "CREATE TABLE IF NOT EXISTS chat_channel_evidence ("
      " note_id BIGINT NOT NULL REFERENCES chat_channel_notes(id)"
      "  ON DELETE CASCADE,"
      " line_id BIGINT NOT NULL REFERENCES conversation_log(id)"
      "  ON DELETE CASCADE,"
      " PRIMARY KEY (note_id, line_id)"
      ")", CHANDOSS_CTX);

  // Log expiry deletes by line, and the key above leads with the note.
  (void)db_exec(
      "CREATE INDEX IF NOT EXISTS idx_chat_channel_evidence_line"
      " ON chat_channel_evidence(line_id)", CHANDOSS_CTX);

  // How far each room has been read. Not a foreign key: the mark must
  // outlive the line it names.
  (void)db_exec(
      "CREATE TABLE IF NOT EXISTS chat_channel_reads ("
      " ns_id    INTEGER      NOT NULL REFERENCES namespace(id) ON DELETE CASCADE,"
      " method   VARCHAR(64)  NOT NULL,"
      " channel  VARCHAR(128) NOT NULL,"
      " read_to  BIGINT       NOT NULL DEFAULT 0,"
      " attempts INTEGER      NOT NULL DEFAULT 0,"
      " read_at  TIMESTAMPTZ  NOT NULL DEFAULT NOW(),"
      " PRIMARY KEY (ns_id, method, channel)"
      ")", CHANDOSS_CTX);
}
