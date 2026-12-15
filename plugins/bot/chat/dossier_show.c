// botmanager — MIT
// /show dossier, /show dossiers candidates: who the bots have on file.

#include "common.h"
#include "bot.h"
#include "clam.h"
#include "cmd.h"
#include "colors.h"
#include "db.h"
#include "display.h"
#include "dossier.h"
#include "memory.h"
#include "show_kit.h"
#include "namespace.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// Every view here is a card and tables drawn with show_kit.h. Two rules
// shape them, and the help for each command repeats both:
//
//   - a number a command takes is printed bare, exactly as it is typed
//     back: a dossier id, an identity id for `dossier split`, a fact id
//     for `dossier fact del`.
//   - a column whose value is the same on every row is not drawn; the
//     line above the table names the value once (include/display.h).

#define DOS_LIST_MAX    200     // dossiers one listing draws
#define DOS_IDENTS_MAX  48      // identities one dossier draws
#define DOS_FACTS_MAX   64      // facts one dossier draws
#define DOS_NAME_COLS   28      // a label is cut to this in the listing
#define DOS_NUM         7       // a grouped count: "999,999"
#define DOS_FLOW_MIN    30      // a wrapped fact never gets less width
#define DOS_FADE_SOON   (2 * 86400)   // a fact this close to gone is marked
#define DOS_CELL        256

#define DOS_STR_(x)  #x
#define DOS_STR(x)   DOS_STR_(x)

// An opt-out of every chore is stored as DOSSIER_OPTOUT_ALL.
#define DOS_CHORE_SQL \
    "CASE o.chore WHEN '" DOSSIER_OPTOUT_ALL "' THEN 'everything'" \
    " ELSE o.chore END"

// -----------------------------------------------------------------------
// Shared pieces
// -----------------------------------------------------------------------

static void
dos_rtrim(char *line)
{
  size_t n = strlen(line);

  while(n > 0 && line[n - 1] == ' ')
    line[--n] = '\0';
}

// A header row built from cells ends in the separator the last cell
// left, and cmd_reply_table_head would rule under it.
static void
dos_head(const cmd_ctx_t *ctx, char *line, size_t cap)
{
  dos_rtrim(line);
  display_cat(line, cap, CLR_RESET);
  cmd_reply_table_head(ctx, line);
}

static void
dos_row(const cmd_ctx_t *ctx, char *line)
{
  dos_rtrim(line);
  cmd_reply(ctx, line);
}

// Widens *w to the visible width of `text`.
static void
dos_widen(int *w, const char *text)
{
  int n = (int)display_vis_len(text);

  if(n > *w)
    *w = n;
}

// A count from the result, grouped; a dash for zero where `dash_zero`.
static void
dos_num(const db_result_t *r, uint32_t row, uint32_t col, bool dash_zero,
    char *out, size_t cap)
{
  uint64_t v = (uint64_t)db_result_get_i64(r, row, col, 0);

  if(v == 0 && dash_zero)
    strlcpy(out, CHAT_SHOW_NONE, cap);
  else
    chat_show_num(v, out, cap);
}

// How long ago the time in a column was: "12m ago".
static void
dos_ago(const db_result_t *r, uint32_t row, uint32_t col, time_t now,
    char *out, size_t cap)
{
  chat_show_ago((time_t)db_result_get_i64(r, row, col, 0), now, out, cap);
}

// A text cell from the result, or a dash where the row has none.
static void
dos_text(const db_result_t *r, uint32_t row, uint32_t col, char *out,
    size_t cap)
{
  db_result_copy(out, cap, r, row, col);

  if(out[0] == '\0')
    strlcpy(out, CHAT_SHOW_NONE, cap);
}

static void
dos_cut(const cmd_ctx_t *ctx, uint64_t count, uint32_t shown)
{
  char line[96];
  char num[32];

  if(count <= shown)
    return;

  chat_show_num(count - shown, num, sizeof num);
  snprintf(line, sizeof(line), "  " CLR_GRAY "… +%s not shown" CLR_RESET,
      num);
  cmd_reply(ctx, line);
}

// A read that failed is not an empty answer, and says so.
static void
dos_read_failed(const cmd_ctx_t *ctx, const char *label, const char *what,
    const db_result_t *r)
{
  clam(CLAM_WARN, "dossier", "show %s: %s", what, r->error);
  cmd_result_set(ctx, CMD_RESULT_REFUSED);
  chat_show_kv(ctx, label, CLR_RED "could not be read" CLR_RESET CLR_GRAY
      " · see the log" CLR_RESET);
}

// -----------------------------------------------------------------------
// The dossier table: show dossier, show dossiers candidates
// -----------------------------------------------------------------------

// Column order of DOS_LIST_SQL.
enum
{
  DL_ID, DL_NAME, DL_USER, DL_LINES, DL_SEEN, DL_IDENTS, DL_ON, DL_FACTS,
  DL_QUIET, DL_TOTAL, DL_OWNED
};

// %u is the namespace id, %s an optional " AND d.id IN (…)".
#define DOS_LIST_SQL \
    "SELECT d.id, d.display_label, COALESCE(u.username, '')," \
    " d.message_count, EXTRACT(EPOCH FROM d.last_seen)::bigint," \
    " (SELECT COUNT(*) FROM dossier_signature s" \
    "   WHERE s.dossier_id = d.id)," \
    " (SELECT COALESCE(string_agg(DISTINCT s.method_kind, ', '" \
    "     ORDER BY s.method_kind), '')" \
    "   FROM dossier_signature s WHERE s.dossier_id = d.id)," \
    " (SELECT COUNT(*) FROM dossier_facts f WHERE f.dossier_id = d.id)," \
    " (SELECT COALESCE(string_agg(" DOS_CHORE_SQL ", ', '" \
    "     ORDER BY o.chore), '')" \
    "   FROM dossier_optout o WHERE o.dossier_id = d.id)," \
    " COUNT(*) OVER ()," \
    " COUNT(*) FILTER (WHERE d.user_id IS NOT NULL) OVER ()" \
    " FROM dossier d LEFT JOIN namespace_user u ON u.id = d.user_id" \
    " WHERE d.ns_id = %u%s" \
    " ORDER BY d.last_seen DESC NULLS LAST, d.id DESC" \
    " LIMIT " DOS_STR(DOS_LIST_MAX)

static void
dos_list_name(const db_result_t *r, uint32_t row, char *out, size_t cap)
{
  char raw[DOSSIER_LABEL_SZ];
  char fit[DOSSIER_LABEL_SZ + 8];

  db_result_copy(raw, sizeof raw, r, row, DL_NAME);

  if(raw[0] == '\0')
  {
    strlcpy(out, CHAT_SHOW_NONE, cap);
    return;
  }

  display_fit(raw, DOS_NAME_COLS, fit, sizeof(fit), "…");
  snprintf(out, cap, CLR_WHITE "%s" CLR_RESET, fit);
}

// Draws the title and the rows `r` holds; `note` is the title's gray half.
// Where everybody was met on the same method the title says so and the
// `on` column is not drawn. That is a claim about every dossier, so it is
// made only when every one of them is on screen.
static void
dos_table(const cmd_ctx_t *ctx, const db_result_t *r, const char *left,
    const char *note)
{
  uint64_t total   = (uint64_t)db_result_get_i64(r, 0, DL_TOTAL, 0);
  int      w_id    = (int)strlen("id");
  int      w_name  = (int)strlen("name");
  int      w_user  = (int)strlen("user");
  int      w_seen  = (int)strlen("seen");
  int      w_lines = (int)strlen("lines");
  int      w_on    = (int)strlen("on");
  bool     col_on  = total > r->rows;
  bool     col_out = false;
  time_t   now     = time(NULL);
  char     on0[DOS_CELL];
  char     right[512];
  char     line[CHAT_SHOW_LINE];
  char     cell[DOS_CELL + 16];

  db_result_copy(on0, sizeof on0, r, 0, DL_ON);

  for(uint32_t i = 0; i < r->rows; i++)
  {
    db_result_copy(cell, sizeof cell, r, i, DL_ID);
    dos_widen(&w_id, cell);

    dos_list_name(r, i, cell, sizeof cell);
    dos_widen(&w_name, cell);

    db_result_copy(cell, sizeof cell, r, i, DL_USER);
    dos_widen(&w_user, cell);

    dos_ago(r, i, DL_SEEN, now, cell, sizeof cell);
    dos_widen(&w_seen, cell);

    dos_num(r, i, DL_LINES, false, cell, sizeof cell);
    dos_widen(&w_lines, cell);

    db_result_copy(cell, sizeof cell, r, i, DL_ON);
    dos_widen(&w_on, cell);
    col_on = col_on || strcmp(cell, on0) != 0;

    db_result_copy(cell, sizeof cell, r, i, DL_QUIET);
    col_out = col_out || cell[0] != '\0';
  }

  if(col_on || on0[0] == '\0')
    strlcpy(right, note, sizeof right);
  else
    snprintf(right, sizeof(right), "%s · %son %s", note,
        r->rows > 1 ? "all " : "", on0);

  chat_show_title(ctx, left, right);

  strlcpy(line, "  " CLR_BOLD, sizeof line);
  chat_show_cell(line, sizeof(line), "id",         w_id,    true);
  chat_show_cell(line, sizeof(line), "name",       w_name,  false);
  chat_show_cell(line, sizeof(line), "user",       w_user,  false);
  chat_show_cell(line, sizeof(line), "seen",       w_seen,  false);
  chat_show_cell(line, sizeof(line), "lines",      w_lines, true);
  chat_show_cell(line, sizeof(line), "identities", 10,      true);
  chat_show_cell(line, sizeof(line), "facts",      5,       true);

  if(col_on)
    chat_show_cell(line, sizeof(line), "on", w_on, false);

  if(col_out)
    display_cat(line, sizeof(line), "opted out of");

  dos_head(ctx, line, sizeof line);

  for(uint32_t i = 0; i < r->rows; i++)
  {
    char raw[DOS_CELL];

    strlcpy(line, "  ", sizeof line);

    db_result_copy(raw, sizeof raw, r, i, DL_ID);
    snprintf(cell, sizeof(cell), CLR_BOLD "%s" CLR_RESET, raw);
    chat_show_cell(line, sizeof(line), cell, w_id, true);

    dos_list_name(r, i, cell, sizeof cell);
    chat_show_cell(line, sizeof(line), cell, w_name, false);

    dos_text(r, i, DL_USER, cell, sizeof cell);
    chat_show_cell(line, sizeof(line), cell, w_user, false);

    dos_ago(r, i, DL_SEEN, now, cell, sizeof cell);
    chat_show_cell(line, sizeof(line), cell, w_seen, false);

    dos_num(r, i, DL_LINES, false, cell, sizeof cell);
    chat_show_cell(line, sizeof(line), cell, w_lines, true);

    dos_num(r, i, DL_IDENTS, false, cell, sizeof cell);
    chat_show_cell(line, sizeof(line), cell, 10, true);

    dos_num(r, i, DL_FACTS, true, cell, sizeof cell);
    chat_show_cell(line, sizeof(line), cell, 5, true);

    if(col_on)
    {
      dos_text(r, i, DL_ON, cell, sizeof cell);
      chat_show_cell(line, sizeof(line), cell, w_on, false);
    }

    if(col_out)
    {
      db_result_copy(raw, sizeof raw, r, i, DL_QUIET);

      if(raw[0] != '\0')
      {
        snprintf(cell, sizeof(cell), CLR_YELLOW "%s" CLR_RESET, raw);
        display_cat(line, sizeof(line), cell);
      }
    }

    dos_row(ctx, line);
  }

  dos_cut(ctx, total, r->rows);
}

// -----------------------------------------------------------------------
// show dossier
// -----------------------------------------------------------------------

static void
dos_show_list(const cmd_ctx_t *ctx, const namespace_t *ns)
{
  db_result_t *r = db_result_alloc();
  char         sql[2048];
  char         left[NAMESPACE_NAME_SZ + 48];
  char         note[160];
  char         a[32];
  char         b[32];

  snprintf(sql, sizeof(sql), DOS_LIST_SQL, ns->id, "");
  snprintf(left, sizeof(left), CLR_BOLD "dossiers" CLR_RESET "  ·  %s",
      ns->name);

  if(db_query(sql, r) != SUCCESS || !r->ok)
  {
    chat_show_title(ctx, left, "");
    dos_read_failed(ctx, "dossiers", "dossier", r);
    db_result_free(r);
    return;
  }

  if(r->rows == 0)
  {
    chat_show_title(ctx, left, "");
    cmd_reply(ctx, "  " CLR_GRAY "nobody on file in this namespace"
        CLR_RESET);
    db_result_free(r);
    return;
  }

  chat_show_num((uint64_t)db_result_get_i64(r, 0, DL_TOTAL, 0), a, sizeof a);
  chat_show_num((uint64_t)db_result_get_i64(r, 0, DL_OWNED, 0), b, sizeof b);
  snprintf(note, sizeof(note), "%s on file · %s belong to a user", a, b);

  dos_table(ctx, r, left, note);
  db_result_free(r);

  chat_show_kv(ctx, "others", CLR_CYAN "show dossier <id>  ·  show dossier"
      " stats" CLR_RESET);
}

// Column order of the head query in dos_show_one.
enum
{
  DH_NAME, DH_USER, DH_FIRST, DH_LAST, DH_LINES, DH_QUIET
};

static void
dos_one_head(const cmd_ctx_t *ctx, const db_result_t *r, const namespace_t *ns,
    dossier_id_t did)
{
  struct tm tm;
  time_t    first = (time_t)db_result_get_i64(r, 0, DH_FIRST, 0);
  char      left[DOSSIER_LABEL_SZ + 64];
  char      right[NAMESPACE_NAME_SZ + NAMESPACE_USER_SZ + 48];
  char      val[CHAT_SHOW_LINE];
  char      name[DOSSIER_LABEL_SZ];
  char      user[NAMESPACE_USER_SZ];
  char      quiet[DOS_CELL];
  char      ago[48];
  char      since[32] = "";
  char      lines[32];

  db_result_copy(name,  sizeof name,  r, 0, DH_NAME);
  db_result_copy(user,  sizeof user,  r, 0, DH_USER);
  db_result_copy(quiet, sizeof quiet, r, 0, DH_QUIET);

  snprintf(left, sizeof(left), CLR_BOLD "dossier %" PRId64 CLR_RESET
      "  ·  " CLR_WHITE "%s" CLR_RESET, (int64_t)did,
      name[0] != '\0' ? name : "unnamed");

  if(user[0] != '\0')
    snprintf(right, sizeof(right), "in %s · belongs to user %s", ns->name,
        user);
  else
    snprintf(right, sizeof(right), "in %s · no user claims it", ns->name);

  chat_show_title(ctx, left, right);

  if(first > 0 && localtime_r(&first, &tm) != NULL)
    strftime(since, sizeof(since), "%Y-%m-%d", &tm);

  dos_ago(r, 0, DH_LAST, time(NULL), ago, sizeof ago);
  chat_show_num((uint64_t)db_result_get_i64(r, 0, DH_LINES, 0), lines,
      sizeof lines);
  snprintf(val, sizeof(val), "%s · since %s · %s lines", ago, since, lines);
  chat_show_kv(ctx, "seen", val);

  // The one place an operator can see why a chore went quiet about this
  // person — the scans skip them without a word.
  if(quiet[0] != '\0')
  {
    snprintf(val, sizeof(val), CLR_YELLOW "%s" CLR_RESET CLR_GRAY
        " · chores this person has refused" CLR_RESET, quiet);
    chat_show_kv(ctx, "opted out", val);
  }
}

// ---- identities ---------------------------------------------------------

// Column order of the identities query.
enum
{
  DI_ID, DI_ON, DI_NICK, DI_USER, DI_HOST, DI_VERIFIED, DI_LINES, DI_LAST,
  DI_TOTAL
};

// One of the four parts of an identity that may be the same on every row.
typedef struct
{
  uint32_t    col;        // its column in the result
  const char *head;       // its column header
  const char *lead;       // how the shared value reads: "on irc"
  int         width;
  bool        draw;       // it has a column
  bool        shared;     // every row has `first`, said once above
  char        first[DOS_CELL];
} dos_part_t;

// "5 identities · all on irc, user doc": the count, then each part that
// is said once here in place of a column.
static void
dos_idents_summary(const cmd_ctx_t *ctx, const dos_part_t *part,
    size_t n_part, uint64_t total)
{
  bool any = false;
  char val[CHAT_SHOW_LINE];
  char piece[DOS_CELL + 32];

  chat_show_num(total, piece, sizeof piece);
  snprintf(val, sizeof(val), "%s identit%s", piece,
      total == 1 ? "y" : "ies");

  for(size_t p = 0; p < n_part; p++)
  {
    if(!part[p].shared)
      continue;

    snprintf(piece, sizeof(piece), "%s%s%s",
        any ? ", " : (total > 1 ? " · all " : " · "), part[p].lead,
        part[p].first);
    display_cat(val, sizeof(val), piece);
    any = true;
  }

  chat_show_kv(ctx, "seen as", val);
}

static void
dos_show_idents(const cmd_ctx_t *ctx, dossier_id_t did)
{
  dos_part_t part[] = {
    { DI_ON,       "on",       "on ",          2, false, false, "" },
    { DI_USER,     "user",     "user ",        4, false, false, "" },
    { DI_HOST,     "host",     "host ",        4, false, false, "" },
    { DI_VERIFIED, "verified", "verified as ", 8, false, false, "" },
  };
  const size_t n_part  = sizeof(part) / sizeof(part[0]);
  db_result_t *r       = db_result_alloc();
  int          w_id    = (int)strlen("id");
  int          w_nick  = (int)strlen("nick");
  int          w_lines = (int)strlen("lines");
  time_t       now     = time(NULL);
  uint64_t     total;
  char         sql[512];
  char         line[CHAT_SHOW_LINE];
  char         cell[DOS_CELL + 16];

  snprintf(sql, sizeof(sql),
      "SELECT id, method_kind, nickname, username, hostname, verified_id,"
      " seen_count, EXTRACT(EPOCH FROM last_seen)::bigint, COUNT(*) OVER ()"
      " FROM dossier_signature WHERE dossier_id = %" PRId64
      " ORDER BY last_seen DESC, id DESC LIMIT " DOS_STR(DOS_IDENTS_MAX),
      (int64_t)did);

  if(db_query(sql, r) != SUCCESS || !r->ok)
  {
    dos_read_failed(ctx, "seen as", "identities", r);
    db_result_free(r);
    return;
  }

  if(r->rows == 0)
  {
    chat_show_kv(ctx, "seen as", CLR_GRAY "no identity on file" CLR_RESET);
    db_result_free(r);
    return;
  }

  total = (uint64_t)db_result_get_i64(r, 0, DI_TOTAL, 0);

  for(size_t p = 0; p < n_part; p++)
    db_result_copy(part[p].first, sizeof part[p].first, r, 0, part[p].col);

  for(uint32_t i = 0; i < r->rows; i++)
  {
    db_result_copy(cell, sizeof cell, r, i, DI_ID);
    dos_widen(&w_id, cell);

    db_result_copy(cell, sizeof cell, r, i, DI_NICK);
    dos_widen(&w_nick, cell);

    dos_num(r, i, DI_LINES, false, cell, sizeof cell);
    dos_widen(&w_lines, cell);

    for(size_t p = 0; p < n_part; p++)
    {
      db_result_copy(cell, sizeof cell, r, i, part[p].col);
      dos_widen(&part[p].width, cell);
      part[p].draw = part[p].draw || strcmp(cell, part[p].first) != 0;
    }
  }

  // A value every row has is said once above the table. That is a claim
  // about every identity, so it is made only when every one is on screen;
  // a part no row has gets neither a column nor a mention.
  for(size_t p = 0; p < n_part; p++)
  {
    bool named = part[p].first[0] != '\0';

    part[p].draw   = part[p].draw || (named && total > r->rows);
    part[p].shared = named && !part[p].draw;
  }

  dos_idents_summary(ctx, part, n_part, total);

  strlcpy(line, "  " CLR_BOLD, sizeof line);
  chat_show_cell(line, sizeof(line), "id",   w_id,   true);
  chat_show_cell(line, sizeof(line), "nick", w_nick, false);

  for(size_t p = 0; p < n_part; p++)
  {
    if(part[p].draw)
      chat_show_cell(line, sizeof(line), part[p].head, part[p].width, false);
  }

  chat_show_cell(line, sizeof(line), "lines", w_lines, true);
  display_cat(line, sizeof(line), "last");
  dos_head(ctx, line, sizeof line);

  for(uint32_t i = 0; i < r->rows; i++)
  {
    strlcpy(line, "  ", sizeof line);

    db_result_copy(cell, sizeof cell, r, i, DI_ID);
    chat_show_cell(line, sizeof(line), cell, w_id, true);

    dos_text(r, i, DI_NICK, cell, sizeof cell);
    chat_show_cell(line, sizeof(line), cell, w_nick, false);

    for(size_t p = 0; p < n_part; p++)
    {
      if(!part[p].draw)
        continue;

      dos_text(r, i, part[p].col, cell, sizeof cell);
      chat_show_cell(line, sizeof(line), cell, part[p].width, false);
    }

    dos_num(r, i, DI_LINES, false, cell, sizeof cell);
    chat_show_cell(line, sizeof(line), cell, w_lines, true);

    dos_ago(r, i, DI_LAST, now, cell, sizeof cell);
    display_cat(line, sizeof(line), cell);

    dos_row(ctx, line);
  }

  dos_cut(ctx, total, r->rows);
  db_result_free(r);
}

// ---- facts --------------------------------------------------------------

// Column order of the facts query.
enum
{
  DF_ID, DF_KIND, DF_KEY, DF_VALUE, DF_SOURCE, DF_CHANNEL, DF_SURE,
  DF_FADES, DF_TOWARD, DF_TOTAL
};

// Where a fact came from, in a word. A source this does not know is
// shown as it is stored.
static const char *
dos_source_word(const char *source)
{
  if(strcmp(source, "llm_extract") == 0) return("overheard");
  if(strcmp(source, "user_stated") == 0) return("told");
  if(strcmp(source, "nl_observe")  == 0) return("noticed");
  if(strcmp(source, "admin_seed")  == 0) return("set by an admin");

  return(source);
}

// "overheard in #cabal". A fact with no channel was learned in a private
// message, and is kept out of public replies for it (AGENTS.md §Prompt-
// injection hardening); an admin's has no place at all.
static void
dos_fact_how(const db_result_t *r, uint32_t row, char *out, size_t cap)
{
  char source [MEM_FACT_SOURCE_SZ];
  char channel[MEM_FACT_CHANNEL_SZ];

  db_result_copy(source,  sizeof source,  r, row, DF_SOURCE);
  db_result_copy(channel, sizeof channel, r, row, DF_CHANNEL);

  if(strcmp(source, "admin_seed") == 0)
    strlcpy(out, dos_source_word(source), cap);
  else
    snprintf(out, cap, "%s in %s", dos_source_word(source),
        channel[0] != '\0' ? channel : "private");
}

// How long until the decay sweep deletes the fact, if nobody says it
// again. The seconds come from the query, which runs the sweep's own
// arithmetic (memory_decay_sweep).
static void
dos_fact_fades(const db_result_t *r, uint32_t row, bool decays, char *out,
    size_t cap)
{
  int64_t left = db_result_get_i64(r, row, DF_FADES, 0);
  char    source[MEM_FACT_SOURCE_SZ];
  char    span[24];

  db_result_copy(source, sizeof source, r, row, DF_SOURCE);

  if(!decays || strcmp(source, "admin_seed") == 0)
  {
    strlcpy(out, CLR_GRAY "never" CLR_RESET, cap);
    return;
  }

  if(left <= 0)
  {
    strlcpy(out, CLR_ORANGE "soon" CLR_RESET, cap);
    return;
  }

  chat_show_span(left, span, sizeof span);

  if(left < DOS_FADE_SOON)
    snprintf(out, cap, CLR_YELLOW "%s" CLR_RESET, span);
  else
    strlcpy(out, span, cap);
}

// A control byte becomes a space, as it does on the way into a prompt
// (sanitize_copy). A fact's key and value are text a model wrote: a
// newline in one must not start a line of its own, and a colour marker in
// one must colour nothing.
static void
dos_clean(char *s)
{
  for(; *s != '\0'; s++)
  {
    if((unsigned char)*s < ' ' || *s == 0x7f)
      *s = ' ';
  }
}

// Ends a row with `lead` and then `text`, wrapped at spaces to
// DISPLAY_COLS and carried on under its own column: a fact is read whole
// or it is not read.
static void
dos_flow(const cmd_ctx_t *ctx, char *line, size_t cap, const char *lead,
    const char *text)
{
  const char *p      = text;
  int         col    = (int)display_vis_len(line);
  int         budget = DISPLAY_COLS - col;
  int         used;

  if(budget < DOS_FLOW_MIN)
    budget = DOS_FLOW_MIN;

  display_cat(line, cap, lead);
  used = (int)display_vis_len(lead);

  for(;;)
  {
    char   word[MEM_FACT_VALUE_SZ];
    size_t n = 0;
    int    need;

    while(*p == ' ')
      p++;

    while(*p != '\0' && *p != ' ' && n + 1 < sizeof word)
      word[n++] = *p++;

    if(n == 0)
      break;

    word[n] = '\0';
    need    = (int)display_vis_len(word);

    if(used > 0 && used + 1 + need > budget)
    {
      cmd_reply(ctx, line);
      snprintf(line, cap, "%*s", col, "");
      used = 0;
    }

    if(used > 0)
    {
      display_cat(line, cap, " ");
      used++;
    }

    display_cat(line, cap, word);
    used += need;
  }

  cmd_reply(ctx, line);
}

// Reads the DOS_FACTS_MAX facts of a dossier that were heard most
// recently. *decays is whether the sweep deletes anything at all: with no
// half-life or no floor it does not, and the `fades` column reads 0.
static bool
dos_facts_read(dossier_id_t did, bool *decays, db_result_t *r)
{
  uint32_t half_life;
  double   floor;
  char     fades[256];
  char     sql[1280];

  memory_fact_decay(&half_life, &floor);
  *decays = half_life > 0 && floor > 0.0;

  // The sweep's own test (memory_decay_sweep) solved for the seconds
  // left: half_life * log2(confidence / floor) - age.
  if(*decays)
    snprintf(fades, sizeof(fades),
        "(%u * 86400.0 * ln(GREATEST(f.confidence, 0.000001)::float8 / %f)"
        " / ln(2.0) - EXTRACT(EPOCH FROM NOW() - f.observed_at))::bigint",
        half_life, floor);
  else
    strlcpy(fades, "0", sizeof fades);

  // `toward:<id>` is one person's view of another; the query says who.
  snprintf(sql, sizeof(sql),
      "SELECT f.id, f.kind, f.fact_key, f.fact_value, f.source, f.channel,"
      " ROUND(f.confidence * 100)::int, %s,"
      " CASE WHEN f.fact_key ~ '^toward:[0-9]{1,18}$' THEN COALESCE("
      "   (SELECT t.display_label FROM dossier t"
      "     WHERE t.id = substring(f.fact_key from 8)::bigint), '')"
      "  ELSE '' END,"
      " COUNT(*) OVER ()"
      " FROM dossier_facts f WHERE f.dossier_id = %" PRId64
      " ORDER BY f.last_seen DESC, f.id DESC LIMIT " DOS_STR(DOS_FACTS_MAX),
      fades, (int64_t)did);

  if(db_query(sql, r) != SUCCESS || !r->ok)
    return(FAIL);

  return(SUCCESS);
}

// One fact. `w_how` is the width of the `learned` column, or 0 where the
// line above the table has said it for every row.
static void
dos_fact_row(const cmd_ctx_t *ctx, const db_result_t *r, uint32_t row,
    bool decays, int w_id, int w_how)
{
  char line  [CHAT_SHOW_LINE];
  char cell  [DOS_CELL + 16];
  char key   [MEM_FACT_KEY_SZ];
  char value [MEM_FACT_VALUE_SZ];
  char toward[DOSSIER_LABEL_SZ];
  char lead  [MEM_FACT_KEY_SZ + DOSSIER_LABEL_SZ + 48];

  strlcpy(line, "  ", sizeof line);

  db_result_copy(cell, sizeof cell, r, row, DF_ID);
  chat_show_cell(line, sizeof(line), cell, w_id, true);

  snprintf(cell, sizeof(cell), CLR_GRAY "%s" CLR_RESET,
      memory_kind_name(db_result_get_i64(r, row, DF_KIND, -1)));
  chat_show_cell(line, sizeof(line), cell, 10, false);

  snprintf(cell, sizeof(cell), "%" PRId64 "%%",
      db_result_get_i64(r, row, DF_SURE, 0));
  chat_show_cell(line, sizeof(line), cell, 4, true);

  dos_fact_fades(r, row, decays, cell, sizeof cell);
  chat_show_cell(line, sizeof(line), cell, 5, true);

  if(w_how > 0)
  {
    dos_fact_how(r, row, cell, sizeof cell);
    chat_show_cell(line, sizeof(line), cell, w_how, false);
  }

  db_result_copy(key,    sizeof key,    r, row, DF_KEY);
  db_result_copy(value,  sizeof value,  r, row, DF_VALUE);
  db_result_copy(toward, sizeof toward, r, row, DF_TOWARD);
  dos_clean(key);
  dos_clean(value);

  if(toward[0] != '\0')
    snprintf(lead, sizeof(lead), CLR_CYAN "%s" CLR_RESET CLR_GRAY
        " (%s) =" CLR_RESET, key, toward);
  else
    snprintf(lead, sizeof(lead), CLR_CYAN "%s" CLR_RESET CLR_GRAY " ="
        CLR_RESET, key);

  dos_flow(ctx, line, sizeof(line), lead, value);
}

static void
dos_show_facts(const cmd_ctx_t *ctx, dossier_id_t did)
{
  db_result_t *r     = db_result_alloc();
  int          w_id  = (int)strlen("id");
  int          w_how = (int)strlen("learned");
  bool         col_how;
  bool         decays;
  uint64_t     total;
  char         how0[DOS_CELL];
  char         val[CHAT_SHOW_LINE];
  char         line[CHAT_SHOW_LINE];
  char         cell[DOS_CELL + 16];

  if(dos_facts_read(did, &decays, r) != SUCCESS)
  {
    dos_read_failed(ctx, "facts", "facts", r);
    db_result_free(r);
    return;
  }

  if(r->rows == 0)
  {
    chat_show_kv(ctx, "facts", CLR_GRAY "none on file" CLR_RESET);
    db_result_free(r);
    return;
  }

  // How every fact was learned is said once above the table when it is
  // the same for all of them, and all of them are on screen.
  total   = (uint64_t)db_result_get_i64(r, 0, DF_TOTAL, 0);
  col_how = total > r->rows;
  dos_fact_how(r, 0, how0, sizeof how0);

  for(uint32_t i = 0; i < r->rows; i++)
  {
    db_result_copy(cell, sizeof cell, r, i, DF_ID);
    dos_widen(&w_id, cell);

    dos_fact_how(r, i, cell, sizeof cell);
    dos_widen(&w_how, cell);
    col_how = col_how || strcmp(cell, how0) != 0;
  }

  chat_show_num(total, val, sizeof val);

  if(total > 1)
    display_cat(val, sizeof(val), " · most recent first");

  if(!col_how)
  {
    snprintf(cell, sizeof(cell), " · %s%s", total > 1 ? "all " : "", how0);
    display_cat(val, sizeof(val), cell);
  }

  chat_show_kv(ctx, "facts", val);

  strlcpy(line, "  " CLR_BOLD, sizeof line);
  chat_show_cell(line, sizeof(line), "id",    w_id, true);
  chat_show_cell(line, sizeof(line), "kind",  10,   false);
  chat_show_cell(line, sizeof(line), "sure",  4,    true);
  chat_show_cell(line, sizeof(line), "fades", 5,    true);

  if(col_how)
    chat_show_cell(line, sizeof(line), "learned", w_how, false);

  display_cat(line, sizeof(line), "fact");
  dos_head(ctx, line, sizeof line);

  for(uint32_t i = 0; i < r->rows; i++)
    dos_fact_row(ctx, r, i, decays, w_id, col_how ? w_how : 0);

  dos_cut(ctx, total, r->rows);
  db_result_free(r);
}

// One dossier: who it is, every identity it was seen under, what is on
// file about it. The namespace is in the query, so a dossier in another
// one is simply not found.
static void
dos_show_one(const cmd_ctx_t *ctx, const namespace_t *ns, dossier_id_t did)
{
  db_result_t *r = db_result_alloc();
  char         sql[768];
  char         line[160];

  snprintf(sql, sizeof(sql),
      "SELECT d.display_label, COALESCE(u.username, ''),"
      " EXTRACT(EPOCH FROM d.first_seen)::bigint,"
      " EXTRACT(EPOCH FROM d.last_seen)::bigint, d.message_count,"
      " (SELECT COALESCE(string_agg(" DOS_CHORE_SQL ", ', '"
      "     ORDER BY o.chore), '')"
      "   FROM dossier_optout o WHERE o.dossier_id = d.id)"
      " FROM dossier d LEFT JOIN namespace_user u ON u.id = d.user_id"
      " WHERE d.id = %" PRId64 " AND d.ns_id = %u",
      (int64_t)did, ns->id);

  if(db_query(sql, r) != SUCCESS || !r->ok)
  {
    dos_read_failed(ctx, "dossier", "dossier", r);
    db_result_free(r);
    return;
  }

  if(r->rows == 0)
  {
    snprintf(line, sizeof(line), "no dossier %" PRId64 " in %s — show"
        " dossier lists the ones there are", (int64_t)did, ns->name);
    cmd_reply(ctx, line);
    db_result_free(r);
    return;
  }

  dos_one_head(ctx, r, ns, did);
  db_result_free(r);

  dos_show_idents(ctx, did);
  dos_show_facts(ctx, did);

  chat_show_kv(ctx, "to change", CLR_CYAN "dossier fact del <fact id>  ·  "
      "dossier split <identity id>  ·  help dossier" CLR_RESET);
}

static const cmd_arg_desc_t ad_show_dossier[] = {
  { "id", CMD_ARG_DIGITS, CMD_ARG_OPTIONAL, 20, NULL },
};

static void
cmd_show_dossier(const cmd_ctx_t *ctx)
{
  const namespace_t *ns = namespace_session_resolve(ctx);
  dossier_id_t       did;

  // namespace_session_resolve has said why.
  if(ns == NULL)
    return;

  if(ctx->parsed == NULL || ctx->parsed->argc < 1
      || ctx->parsed->argv[0][0] == '\0')
  {
    dos_show_list(ctx, ns);
    return;
  }

  // The argument is digits by the time it is here; what is left to go
  // wrong is a number too long to be an id.
  errno = 0;
  did   = (dossier_id_t)strtoll(ctx->parsed->argv[0], NULL, 10);

  if(errno != 0 || did <= 0)
  {
    cmd_result_set(ctx, CMD_RESULT_REFUSED);
    cmd_reply(ctx, "that is not a dossier id — show dossier lists them");
    return;
  }

  dos_show_one(ctx, ns, did);
}

// -----------------------------------------------------------------------
// show dossier stats
// -----------------------------------------------------------------------

// One count: the figure right-aligned under its neighbours, then what it
// counts.
static void
dos_count(const cmd_ctx_t *ctx, const char *label, uint64_t v,
    const char *note)
{
  char val[CHAT_SHOW_LINE];
  char num[32];

  chat_show_num(v, num, sizeof num);
  display_align_right(num, sizeof num, DOS_NUM);

  snprintf(val, sizeof(val), "%s%s%s   " CLR_GRAY "%s" CLR_RESET,
      v == 0 ? CLR_GRAY : "", num, v == 0 ? CLR_RESET : "", note);
  chat_show_kv(ctx, label, val);
}

// Column order of the totals query.
enum
{
  DT_DOSSIERS, DT_SPACES, DT_OWNED, DT_IDENTS, DT_FACTS, DT_QUIET
};

static void
cmd_show_dossier_stats(const cmd_ctx_t *ctx)
{
  db_result_t    *r = db_result_alloc();
  dossier_stats_t s;
  uint32_t        half_life;
  double          floor;
  char            when[48];
  char            note[256];
  char            a[32];
  char            b[32];

  dossier_get_stats(&s);
  memory_fact_decay(&half_life, &floor);

  chat_show_since(s.since, when, sizeof when);
  chat_show_title(ctx, CLR_BOLD "dossiers" CLR_RESET "  ·  stats", when);

  if(db_query(
      "SELECT (SELECT COUNT(*) FROM dossier),"
      " (SELECT COUNT(DISTINCT ns_id) FROM dossier),"
      " (SELECT COUNT(*) FROM dossier WHERE user_id IS NOT NULL),"
      " (SELECT COUNT(*) FROM dossier_signature),"
      " (SELECT COUNT(*) FROM dossier_facts),"
      " (SELECT COUNT(DISTINCT dossier_id) FROM dossier_optout)", r)
      == SUCCESS && r->ok && r->rows > 0)
  {
    chat_show_num((uint64_t)db_result_get_i64(r, 0, DT_SPACES, 0), a,
        sizeof a);
    chat_show_num((uint64_t)db_result_get_i64(r, 0, DT_OWNED, 0), b,
        sizeof b);
    snprintf(note, sizeof(note), "on file, in %s namespace%s · %s belong to"
        " a user", a, db_result_get_i64(r, 0, DT_SPACES, 0) == 1 ? "" : "s",
        b);
    dos_count(ctx, "dossiers",
        (uint64_t)db_result_get_i64(r, 0, DT_DOSSIERS, 0), note);

    dos_count(ctx, "seen as",
        (uint64_t)db_result_get_i64(r, 0, DT_IDENTS, 0),
        "identities: each nick and address a person was seen under");

    if(half_life > 0 && floor > 0.0)
      snprintf(note, sizeof(note), "fade unless heard again · halve every"
          " %u days, gone below %.0f%%", half_life, floor * 100.0);
    else
      strlcpy(note, "kept for good · fading is switched off", sizeof note);

    dos_count(ctx, "facts", (uint64_t)db_result_get_i64(r, 0, DT_FACTS, 0),
        note);
    dos_count(ctx, "opted out",
        (uint64_t)db_result_get_i64(r, 0, DT_QUIET, 0),
        "people who have refused a chore");
  }

  else
    dos_read_failed(ctx, "dossiers", "totals", r);

  db_result_free(r);

  dos_count(ctx, "lookups", s.resolves, "speakers looked up");

  chat_show_num(s.creates, a, sizeof a);
  snprintf(note, sizeof(note), "times one was recorded on a dossier · %s"
      " new dossier%s", a, s.creates == 1 ? "" : "s");
  dos_count(ctx, "sightings", s.sightings, note);

  dos_count(ctx, "merged", s.merges, "dossiers folded into another");

  if(s.resolves > 0)
  {
    chat_show_num(s.scorer_calls / s.resolves, a, sizeof a);
    snprintf(note, sizeof(note), "identities compared to find them · %s a"
        " lookup", a);
  }

  else
    strlcpy(note, "identities compared to find them", sizeof note);

  dos_count(ctx, "compared", s.scorer_calls, note);
}

// -----------------------------------------------------------------------
// show dossiers candidates <bot> <user>
// -----------------------------------------------------------------------
//
// Reconstructs each dossier's nick!user@host from its identities and
// tests it against the user's registered host patterns
// (namespace_user_mfa_match). Only IRC identities take part: the patterns
// are written in IRC's hostmask shape.

typedef struct
{
  const namespace_t *ns;
  const char        *username;
} mfa_filter_t;

// An alias row — one with no user or host — is not a real sighting and
// is not matched.
static bool
mfa_sig_filter(const dossier_sig_t *sig, void *user)
{
  mfa_filter_t *f = user;
  char          mfa[320];

  if(sig == NULL || strcmp(sig->method_kind, "irc") != 0)
    return(false);

  if(sig->nickname == NULL || sig->nickname[0] == '\0'
      || sig->username == NULL || sig->username[0] == '\0'
      || sig->hostname == NULL || sig->hostname[0] == '\0')
    return(false);

  snprintf(mfa, sizeof(mfa), "%s!%s@%s",
      sig->nickname, sig->username, sig->hostname);

  return(namespace_user_mfa_match(f->ns, f->username, mfa));
}

static const cmd_arg_desc_t ad_show_dossiers_candidates[] =
{
  { "bot",  CMD_ARG_ALNUM, CMD_ARG_REQUIRED, BOT_NAME_SZ - 1,       NULL },
  { "user", CMD_ARG_ALNUM, CMD_ARG_REQUIRED, NAMESPACE_USER_SZ - 1, NULL },
};

static void
cmd_show_dossiers_root(const cmd_ctx_t *ctx)
{
  cmd_result_set(ctx, CMD_RESULT_REFUSED);
  cmd_reply(ctx, "usage: show dossiers candidates <bot> <user>");
}

static void
cmd_show_dossiers_candidates(const cmd_ctx_t *ctx)
{
  const char  *arg_bot  = ctx->parsed->argv[0];
  const char  *username = ctx->parsed->argv[1];
  bot_inst_t  *bot      = bot_find(arg_bot);
  dossier_id_t ids[64];
  mfa_filter_t f;
  db_result_t *r;
  namespace_t *ns;
  size_t       n;
  size_t       o;
  char         in[64 * 22 + 32];
  char         sql[2048 + sizeof in];
  char         left[NAMESPACE_USER_SZ + 64];
  char         line[BOT_NAME_SZ + NAMESPACE_USER_SZ + 160];

  if(bot == NULL)
  {
    snprintf(line, sizeof(line), "no bot named '%s' — show bots lists them",
        arg_bot);
    cmd_reply(ctx, line);
    return;
  }

  ns = bot_get_namespace(bot);

  if(ns == NULL)
  {
    snprintf(line, sizeof(line), "%s is not bound to a namespace", arg_bot);
    cmd_reply(ctx, line);
    return;
  }

  if(!namespace_user_exists(ns, username))
  {
    snprintf(line, sizeof(line), "no user '%s' in %s", username, ns->name);
    cmd_reply(ctx, line);
    return;
  }

  if(!namespace_user_has_mfa(ns, username))
  {
    snprintf(line, sizeof(line), "%s has no host patterns registered, so"
        " nothing can be matched to them", username);
    cmd_reply(ctx, line);
    return;
  }

  f.ns       = ns;
  f.username = username;

  n = dossier_find_candidates(ns->id, mfa_sig_filter, &f, ids,
      sizeof(ids) / sizeof(ids[0]));

  snprintf(left, sizeof(left), CLR_BOLD "dossiers" CLR_RESET
      "  ·  candidates for %s", username);

  r = db_result_alloc();

  if(n > 0)
  {
    o = strlcpy(in, " AND d.id IN (", sizeof in);

    for(size_t i = 0; i < n; i++)
      o += (size_t)snprintf(in + o, sizeof(in) - o, "%s%" PRId64,
          i > 0 ? "," : "", (int64_t)ids[i]);

    strlcpy(in + o, ")", sizeof(in) - o);
    snprintf(sql, sizeof(sql), DOS_LIST_SQL, ns->id, in);

    if(db_query(sql, r) != SUCCESS || !r->ok)
    {
      chat_show_title(ctx, left, "");
      dos_read_failed(ctx, "dossiers", "candidates", r);
      db_result_free(r);
      return;
    }
  }

  if(r->rows == 0)
  {
    chat_show_title(ctx, left, "");
    snprintf(line, sizeof(line), "  " CLR_GRAY "no dossier in %s was seen"
        " under one of %s's host patterns" CLR_RESET, ns->name, username);
    cmd_reply(ctx, line);
    db_result_free(r);
    return;
  }

  snprintf(line, sizeof(line), "%u in %s seen under one of their host"
      " patterns", r->rows, ns->name);
  dos_table(ctx, r, left, line);
  db_result_free(r);

  snprintf(line, sizeof(line), CLR_CYAN "dossier merge %s %s <id> [<id>...]"
      CLR_RESET CLR_GRAY " · the first id is the one that is kept"
      CLR_RESET, arg_bot, username);
  chat_show_kv(ctx, "to merge", line);
}

// -----------------------------------------------------------------------
// Registration
// -----------------------------------------------------------------------

static const cmd_decl_t show_dossiers_decl = {
  .module      = "dossier",
  .name        = "dossiers",
  .usage       = "show dossiers candidates <bot> <user>",
  .description = "Find the dossiers that could belong to a user",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_show_dossiers_root,
  .parent_path = "show",
};

static const cmd_decl_t show_dossiers_candidates_decl = {
  .module      = "dossier",
  .name        = "candidates",
  .usage       = "show dossiers candidates <bot> <user>",
  .description = "Dossiers seen under a user's host patterns",
  .help_long   =
      "The dossiers in <bot>'s namespace that were seen under a\n"
      "nick!user@host matching one of <user>'s registered host\n"
      "patterns: the ones dossier merge could fold into that user.\n"
      "The table is the one show dossier draws, and help -v show\n"
      "dossier explains its columns.\n"
      "\n"
      "Only identities met on IRC are tested, and a user with no host\n"
      "patterns has nothing to match.\n"
      "\n"
      "Example:\n"
      "  show dossiers candidates mybot alice",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_show_dossiers_candidates,
  .parent_path = "show/dossiers",
  .arg_desc    = ad_show_dossiers_candidates,
  .arg_count   = (uint8_t)(sizeof(ad_show_dossiers_candidates)
                 / sizeof(ad_show_dossiers_candidates[0])),
};

void
dossier_show_register_candidates(void)
{
  cmd_register(&show_dossiers_decl);
  cmd_register(&show_dossiers_candidates_decl);
}

static const cmd_decl_t show_dossier_decl = {
  .module      = "dossier",
  .name        = "dossier",
  .usage       = "show dossier [<id>]",
  .description = "The people the bots have met, or all that is on one",
  .help_long   =
      "A dossier is what the bots have on file about one person: the\n"
      "identities they were seen under, and the facts learned about\n"
      "them. Dossiers belong to a namespace and every bot in it shares\n"
      "them. This reads your working namespace: the one you chose with\n"
      "namespace cd, else the bot's own.\n"
      "\n"
      "Without <id>: one row for each dossier, most recently seen first.\n"
      "\n"
      "  id            what show dossier <id> and the dossier commands\n"
      "                take\n"
      "  name          the label the dossier goes by\n"
      "  user          the registered user it belongs to, if any\n"
      "  seen          when the person last spoke\n"
      "  lines         lines of theirs a bot has heard\n"
      "  identities    different nick and address combinations seen\n"
      "  facts         facts on file\n"
      "  on            where they were met, such as irc or reachy\n"
      "  opted out of  chores the person has refused, when anyone has\n"
      "\n"
      "With <id>: that dossier, as a card and two tables.\n"
      "\n"
      "Identities, the nick and address combinations it was seen under:\n"
      "\n"
      "  id        what dossier split takes, to move one identity out\n"
      "            into a dossier of its own\n"
      "  nick      the name used\n"
      "  on, user, host\n"
      "            where it was met, the login name and the address\n"
      "  verified  the account the server vouched for, if it did\n"
      "  lines     lines heard under this identity\n"
      "  last      when it was last used\n"
      "\n"
      "Facts, the most recently heard first:\n"
      "\n"
      "  id       what dossier fact del takes\n"
      "  kind     preference, attribute, relation, event, opinion or\n"
      "           freeform\n"
      "  sure     how confident the bot is in it\n"
      "  fades    how long until it is forgotten if nobody says it\n"
      "           again. A fact loses strength with a half-life of\n"
      "           memory.fact_decay_half_life_days and is deleted below\n"
      "           memory.min_fact_confidence; hearing it again starts\n"
      "           the clock over. One an admin set never fades.\n"
      "  learned  how and where: overheard in a channel, told by the\n"
      "           person, noticed in a command they ran, or set by an\n"
      "           admin. A fact learned in private stays out of public\n"
      "           replies.\n"
      "  fact     its key, then what the bot believes. toward:<id> is\n"
      "           what this person thinks of the dossier named.\n"
      "\n"
      "In every table a column whose value is the same on each row is\n"
      "not drawn: the line above the table says it once.\n"
      "\n"
      "Examples:\n"
      "  show dossier\n"
      "  show dossier 42\n"
      "\n"
      "See also:\n"
      "  show dossier stats\n"
      "  show dossiers candidates",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_show_dossier,
  .parent_path = "show",
  .abbrev      = "dos",
  .arg_desc    = ad_show_dossier,
  .arg_count   = (uint8_t)(sizeof(ad_show_dossier)
                 / sizeof(ad_show_dossier[0])),
};

static const cmd_decl_t show_dossier_stats_decl = {
  .module      = "dossier",
  .name        = "stats",
  .usage       = "show dossier stats",
  .description = "How much is on file, and how busy matching has been",
  .help_long   =
      "The first four lines are what is on file now, across every\n"
      "namespace:\n"
      "\n"
      "  dossiers   people on file\n"
      "  seen as    identities: the nick and address combinations they\n"
      "             were seen under\n"
      "  facts      facts held, and the rule by which they fade\n"
      "  opted out  people who have refused a chore\n"
      "\n"
      "The rest count since the time in the title, which is when the\n"
      "chat plugin was last loaded:\n"
      "\n"
      "  lookups    times a speaker was looked up\n"
      "  sightings  times one was recorded on a dossier, found or new\n"
      "  merged     dossiers folded into another by dossier merge\n"
      "  compared   identities compared to do the looking up",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_show_dossier_stats,
  .parent_path = "show/dossier",
};

void
dossier_show_register_commands(void)
{
  cmd_register(&show_dossier_decl);
  cmd_register(&show_dossier_stats_decl);
}
