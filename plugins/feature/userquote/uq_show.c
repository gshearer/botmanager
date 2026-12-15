// botmanager — MIT
// `show quotes`: three read-only views of the quote book — a telemetry
// card for the whole of it, the same card cut down to one sayer, and an
// index of everyone in it. All of them are namespace-scoped, so each
// answers for exactly the book the caller's `quote` recalls from.

#define USERQUOTE_INTERNAL
#include "userquote.h"

#include "alloc.h"
#include "colors.h"
#include "display.h"
#include "namespace.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

// Card geometry, derived from the house width: one column of indent,
// three stat cells, one space between them.
#define UQ_W_INDENT  1
#define UQ_W_CELL   ((DISPLAY_COLS - UQ_W_INDENT - 2) / 3)
#define UQ_W_LABEL   11
#define UQ_W_VALUE  (UQ_W_CELL - UQ_W_LABEL)

// Leaderboard: name, bar, count. The bar takes whatever the other two
// leave, which is what keeps the card on DISPLAY_COLS.
#define UQ_W_NAME    16
#define UQ_W_COUNT   7
#define UQ_W_BAR    (DISPLAY_COLS - UQ_W_INDENT - UQ_W_NAME - UQ_W_COUNT - 2)

// A block is three bytes and the bar is padded to its full width.
#define UQ_BAR_SZ   (UQ_W_BAR * 3 + UQ_W_BAR + 1)

// A name cell at its widest: UQ_W_NAME code points, the cut mark, a NUL.
#define UQ_NAME_SZ  (UQ_W_NAME * 4 + 8)

// Index: the gutter between two name-and-count cells. Everything else
// about that grid is measured from the names it is asked to draw.
#define UQ_W_GAP     2

// ------------------------------------------------------------------ //
// Small renderers                                                     //
// ------------------------------------------------------------------ //

// Thousands separators. A book that has run since 1999 reads in the
// thousands, and four undifferentiated digits is the one number on the
// card nobody can take in at a glance.
static void
uq_commify(char *out, size_t cap, int64_t v)
{
  char raw[24];
  int  len;
  int  i;
  int  n = 0;

  len = snprintf(raw, sizeof(raw), "%" PRId64, v);

  for(i = 0; i < len && (size_t)n + 2 < cap; i++)
  {
    if(i > 0 && ((len - i) % 3) == 0)
      out[n++] = ',';

    out[n++] = raw[i];
  }

  out[n] = '\0';
}

// "n (p%)": a count beside the share of `whole` it comes to, rounded to
// the nearest point. Rounding stops short of both ends — "<1%" and
// ">99%" — because a nonzero count at 0%, or a partial one at 100%,
// reads as an arithmetic slip. `whole` is never zero: a caller with
// nothing to take a share of has no card to draw.
static void
uq_share(char *out, size_t cap, int64_t part, int64_t whole)
{
  char    num[24];
  int64_t pct = (part * 100 + whole / 2) / whole;

  uq_commify(num, sizeof(num), part);

  if(part > 0 && pct == 0)
    snprintf(out, cap, "%s (<1%%)", num);

  else if(part < whole && pct == 100)
    snprintf(out, cap, "%s (>99%%)", num);

  else
    snprintf(out, cap, "%s (%" PRId64 "%%)", num, pct);
}

// Coarse duration, with the exact day count beside it: the interesting
// part of a 27-year book is the years. Under a month the day count is
// the duration, and is written once. At its longest — two digits of
// years, five of days — this is UQ_W_VALUE wide, which is what lets it
// close a stat row without running past DISPLAY_COLS.
static void
uq_span_text(char *out, size_t cap, int64_t days)
{
  char    exact[24];
  int64_t years  = days / 365;
  int64_t months = (days % 365) / 30;

  uq_commify(exact, sizeof(exact), days);

  // Twelve thirties fall five days short of a year.
  if(months > 11)
    months = 11;

  if(years > 0)
    snprintf(out, cap, "%" PRId64 "y %" PRId64 "mo (%sd)",
        years, months, exact);

  else if(days >= 30)
    snprintf(out, cap, "%" PRId64 "mo (%sd)", days / 30, exact);

  else
    snprintf(out, cap, "%sd", exact);
}

// Scaled to the leader, rounded UP: a name with one quote against a
// leader's two hundred still gets a mark, because an empty bar beside a
// nonzero count reads as a rendering fault rather than as scale.
static void
uq_bar(char *out, size_t cap, int64_t count, int64_t max, int cols)
{
  size_t n      = 0;
  int    filled = 0;
  int    i;

  if(max > 0 && count > 0)
    filled = (int)((count * cols + max - 1) / max);

  if(filled > cols)
    filled = cols;

  for(i = 0; i < filled && n + 4 < cap; i++)
  {
    memcpy(out + n, "█", 3);
    n += 3;
  }

  out[n] = '\0';
  display_align_left(out, cap, cols);
}

// A name as a cell: whole when it fits UQ_W_NAME, cut and marked when it
// does not. Either way it comes out no wider than that.
static void
uq_name_cell(const char *name, char *out, size_t cap)
{
  if(display_vis_len(name) <= UQ_W_NAME)
    strlcpy(out, name, cap);

  else
    display_fit(name, UQ_W_NAME - 1, out, cap, "…");
}

static void
uq_show_rule(const cmd_ctx_t *ctx)
{
  char rule[DISPLAY_RULE_SZ(DISPLAY_COLS)] = "";

  display_rule(rule, sizeof(rule), DISPLAY_COLS);
  cmd_reply(ctx, rule);
}

// The line every view opens with, and the rule under it. `crumb` says
// which part of the book the view is of, already wearing its colors;
// NULL is the book itself.
static void
uq_show_title(const cmd_ctx_t *ctx, const namespace_t *ns,
    const char *crumb)
{
  char line[512];

  snprintf(line, sizeof(line),
      "📖 " CLR_BOLD "QUOTE BOOK" CLR_RESET CLR_GRAY " — " CLR_RESET
      CLR_CYAN "%s" CLR_RESET "%s%s",
      ns->name,
      (crumb != NULL) ? CLR_GRAY " › " CLR_RESET : "",
      (crumb != NULL) ? crumb : "");
  cmd_reply(ctx, line);

  uq_show_rule(ctx);
}

// One row of three label/value pairs. The last value is not padded —
// trailing blanks buy nothing on a chat line.
static void
uq_stat_row(const cmd_ctx_t *ctx,
    const char *l1, const char *v1,
    const char *l2, const char *v2,
    const char *l3, const char *v3)
{
  char line[512];

  snprintf(line, sizeof(line),
      "%*s"
      CLR_GRAY "%-*s" CLR_RESET CLR_BOLD "%-*s" CLR_RESET " "
      CLR_GRAY "%-*s" CLR_RESET CLR_BOLD "%-*s" CLR_RESET " "
      CLR_GRAY "%-*s" CLR_RESET CLR_BOLD "%s" CLR_RESET,
      UQ_W_INDENT, "",
      UQ_W_LABEL, l1, UQ_W_VALUE, v1,
      UQ_W_LABEL, l2, UQ_W_VALUE, v2,
      UQ_W_LABEL, l3, v3);

  cmd_reply(ctx, line);
}

static void
uq_reply_unread(const cmd_ctx_t *ctx)
{
  cmd_result_set(ctx, CMD_RESULT_REFUSED);
  cmd_reply(ctx, "Couldn't read the quote book. :~(");
}

// ------------------------------------------------------------------ //
// The card, whole book or one sayer                                   //
// ------------------------------------------------------------------ //

// The three rows both cards share: when the quotes were captured, how
// long they run, and how many of them anyone has gone back to.
static void
uq_show_figures(const cmd_ctx_t *ctx, const uq_stats_t *st)
{
  char span[64];
  char avg[32];
  char longest[32];
  char chans[24];
  char recent[24];
  char unseen[48];
  char busy[48];
  char num[24];

  uq_span_text(span, sizeof(span), st->span_days);

  uq_commify(num, sizeof(num), st->avg_len);
  snprintf(avg, sizeof(avg), "%s chars", num);
  uq_commify(num, sizeof(num), st->max_len);
  snprintf(longest, sizeof(longest), "%s chars", num);

  uq_commify(chans, sizeof(chans), st->channels);
  uq_commify(recent, sizeof(recent), st->recent);

  // A share, not a second raw count: "never recalled" only means
  // anything against the number of quotes it is counted out of.
  uq_share(unseen, sizeof(unseen), st->unseen, st->total);

  if(st->busiest[0] != '\0')
  {
    uq_commify(num, sizeof(num), st->busiest_n);
    snprintf(busy, sizeof(busy), "%s (%s)", st->busiest, num);
  }

  else
    strlcpy(busy, "—", sizeof(busy));

  uq_stat_row(ctx, "oldest", st->oldest, "newest", st->newest,
      "span", span);
  uq_stat_row(ctx, "channels", chans, "avg len", avg, "longest", longest);
  uq_stat_row(ctx, "last 30d", recent, "unrecalled", unseen,
      "busiest", busy);
}

static void
uq_show_leaderboard(const cmd_ctx_t *ctx, const uq_stats_t *st,
    const char *caption)
{
  char     line[512];
  char     bar[UQ_BAR_SZ];
  char     num[24];
  char     name[UQ_NAME_SZ];
  uint32_t i;

  if(st->n_top == 0)
    return;

  snprintf(line, sizeof(line), "%*s" CLR_GRAY "%s" CLR_RESET,
      UQ_W_INDENT, "", caption);
  cmd_reply(ctx, line);

  // top[0] is the leader — the result arrived ordered by count.
  for(i = 0; i < st->n_top; i++)
  {
    uq_name_cell(st->top[i].name, name, sizeof(name));
    display_align_left(name, sizeof(name), UQ_W_NAME);
    uq_bar(bar, sizeof(bar), st->top[i].count, st->top[0].count, UQ_W_BAR);
    uq_commify(num, sizeof(num), st->top[i].count);

    snprintf(line, sizeof(line),
        "%*s" CLR_CYAN "%s" CLR_RESET " " CLR_BLUE "%s" CLR_RESET
        " " CLR_BOLD "%s" CLR_RESET,
        UQ_W_INDENT, "", name, bar, num);
    cmd_reply(ctx, line);
  }
}

static void
uq_show_book(const cmd_ctx_t *ctx, const namespace_t *ns)
{
  uq_stats_t st;
  char       line[256];
  char       total[24];
  char       sayers[24];
  char       quoters[24];

  if(uq_db_stats(ns->id, NULL, &st) != SUCCESS)
  {
    uq_reply_unread(ctx);
    return;
  }

  if(st.total == 0)
  {
    snprintf(line, sizeof(line),
        "The quote book for " CLR_CYAN "%s" CLR_RESET
        " is empty — `quote add` starts it.", ns->name);
    cmd_reply(ctx, line);
    return;
  }

  uq_commify(total,   sizeof(total),   st.total);
  uq_commify(sayers,  sizeof(sayers),  st.sayers);
  uq_commify(quoters, sizeof(quoters), st.quoters);

  uq_show_title(ctx, ns, NULL);
  uq_stat_row(ctx, "quotes", total, "sayers", sayers, "quoters", quoters);
  uq_show_figures(ctx, &st);

  uq_show_rule(ctx);
  uq_show_leaderboard(ctx, &st, "most quoted");
}

// The book's card again, cut down to the quotes saved under one name.
// Only its first row differs — a sayer has a share of the book and a
// place in it where the book has a head count — and its leaderboard
// turns round, from who is quoted to who did the quoting.
static void
uq_show_sayer(const cmd_ctx_t *ctx, const namespace_t *ns,
    const char *sayer)
{
  uq_standing_t at;
  uq_stats_t    st;
  char          line[384];
  char          crumb[UQ_SAYER_SZ + 16];
  char          quotes[48];
  char          rank[64];
  char          quoters[24];
  char          of[24];
  char          num[24];

  if(uq_db_standing(ns->id, sayer, &at) != SUCCESS
      || uq_db_stats(ns->id, sayer, &st) != SUCCESS)
  {
    uq_reply_unread(ctx);
    return;
  }

  // Two reads, so a quote deleted between them can empty the second.
  if(at.who.count == 0 || st.total == 0)
  {
    snprintf(line, sizeof(line),
        "Nobody is quoted as " CLR_CYAN "%s" CLR_RESET " in the quote "
        "book for " CLR_CYAN "%s" CLR_RESET " — `show quotes sayers` "
        "lists who is.", sayer, ns->name);
    cmd_reply(ctx, line);
    return;
  }

  uq_share(quotes, sizeof(quotes), st.total, at.book);
  uq_commify(num, sizeof(num), at.who.rank);
  uq_commify(of,  sizeof(of),  at.sayers);
  snprintf(rank, sizeof(rank), "#%s of %s", num, of);
  uq_commify(quoters, sizeof(quoters), st.quoters);

  snprintf(crumb, sizeof(crumb), CLR_CYAN CLR_BOLD "%s" CLR_RESET,
      at.who.name);

  uq_show_title(ctx, ns, crumb);
  uq_stat_row(ctx, "quotes", quotes, "rank", rank, "quoters", quoters);
  uq_show_figures(ctx, &st);

  uq_show_rule(ctx);
  uq_show_leaderboard(ctx, &st, "quoted by");
}

static void
uq_cmd_show(const cmd_ctx_t *ctx)
{
  namespace_t *ns = namespace_session_resolve(ctx);

  if(ns == NULL)   // the resolver already replied
    return;

  if(ctx->parsed->argc > 0)
    uq_show_sayer(ctx, ns, ctx->parsed->argv[0]);

  else
    uq_show_book(ctx, ns);
}

// ------------------------------------------------------------------ //
// The index of sayers                                                 //
// ------------------------------------------------------------------ //

// Names and counts in columns. The fill is row-major, as core's help
// index is and for its reason: on IRC every row is a message of its own,
// so the alphabet has to read in the order the messages arrive.
//
// Nothing here is a fixed width. The longest name on show sets the name
// column and the largest count sets the count column, so a book of short
// nicks is drawn in more columns, and fewer lines, than one fixed grid
// could afford every book.
static void
uq_show_index(const cmd_ctx_t *ctx, const uq_sayer_t *who, uint32_t n)
{
  char     name[UQ_NAME_SZ];
  char     num[32];
  int      w_name  = 0;
  int      w_count = 0;
  int      len;
  uint32_t per_row;
  uint32_t i;
  uint32_t j;

  for(i = 0; i < n; i++)
  {
    uq_name_cell(who[i].name, name, sizeof(name));
    uq_commify(num, sizeof(num), who[i].count);

    if((len = (int)display_vis_len(name)) > w_name)
      w_name = len;

    if((len = (int)strlen(num)) > w_count)
      w_count = len;
  }

  // Never zero: a name is cut at UQ_W_NAME and no count runs to thirty
  // digits, so the widest cell there can be is under half the row.
  per_row = (uint32_t)((DISPLAY_COLS - UQ_W_INDENT + UQ_W_GAP)
      / (w_name + 1 + w_count + UQ_W_GAP));

  for(i = 0; i < n; i += per_row)
  {
    char line[1024];

    snprintf(line, sizeof(line), "%*s", UQ_W_INDENT, "");

    for(j = i; j < n && j < i + per_row; j++)
    {
      // The names the book's leaderboard draws are the ones set in bold
      // here, so the alphabet can be read for rank as well.
      bool leads = who[j].rank <= UQ_LEADERS;
      char cell[UQ_NAME_SZ + sizeof(num) + 32];

      uq_name_cell(who[j].name, name, sizeof(name));
      display_align_left(name, sizeof(name), w_name);
      uq_commify(num, sizeof(num), who[j].count);
      display_align_right(num, sizeof(num), w_count);

      // The gutter leads each cell but the first, so a row never ends
      // in blanks. Color before bold: on a console the color's own
      // escape is what would switch the bold back off.
      snprintf(cell, sizeof(cell), "%*s%s%s" CLR_RESET " %s%s" CLR_RESET,
          (j > i) ? UQ_W_GAP : 0, "",
          leads ? CLR_CYAN CLR_BOLD : CLR_CYAN, name,
          leads ? CLR_BOLD : CLR_GRAY, num);
      display_cat(line, sizeof(line), cell);
    }

    cmd_reply(ctx, line);
  }
}

static void
uq_cmd_show_sayers(const cmd_ctx_t *ctx)
{
  namespace_t *ns = namespace_session_resolve(ctx);
  uq_sayer_t  *who;
  uint32_t     n;
  char         line[256];
  char         num[24];

  if(ns == NULL)   // the resolver already replied
    return;

  if(uq_db_sayers(ns->id, &who, &n) != SUCCESS)
  {
    uq_reply_unread(ctx);
    return;
  }

  if(n == 0)
  {
    snprintf(line, sizeof(line),
        "Nobody is in the quote book for " CLR_CYAN "%s" CLR_RESET
        " yet — `quote add` starts it.", ns->name);
    cmd_reply(ctx, line);
    return;
  }

  uq_commify(num, sizeof(num), n);
  snprintf(line, sizeof(line), CLR_BOLD "%s" CLR_RESET " %s",
      num, (n == 1) ? "sayer" : "sayers");

  uq_show_title(ctx, ns, line);
  uq_show_index(ctx, who, n);

  mem_free(who);
}

// ------------------------------------------------------------------ //
// Registration                                                        //
// ------------------------------------------------------------------ //

// The model is taught the leaf's own name, and `dispatch_text` supplies
// the path to it. The bridge looks up the first word of the line it is
// handed, so a hint written as `/show quotes` asks it for `show`, which
// is nothing a model may run, and the question is refused.
//
// The index has no hint of its own: it is longer than the bridge's
// capture and in alphabetical order, so a persona retelling it would be
// reading out whoever sorts first. "Who is in the book?" is answered
// from the card, which carries the head count and the five who lead it.
static const cmd_nl_slot_t uq_show_slots[] = {
  { .name = "sayer", .type = CMD_NL_ARG_NICK, .flags = CMD_NL_SLOT_OPTIONAL },
};

static const cmd_nl_example_t uq_show_examples[] = {
  { .utterance  = "how many quotes do we have?",
    .invocation = "/quotes" },
  { .utterance  = "who's in the quote book?",
    .invocation = "/quotes" },
  { .utterance  = "how many quotes does hawken have?",
    .invocation = "/quotes hawken" },
  { .utterance  = "who quotes doc the most?",
    .invocation = "/quotes doc" },
};

static const cmd_nl_t uq_show_nl = {
  .when          = "User asks about the quote book itself: its size or"
                   " age, who is in it, or how many quotes one person has"
                   " and who saved them. Not for recalling a quote.",
  .syntax        = "/quotes [sayer]",
  .slots         = uq_show_slots,
  .slot_count    = (uint8_t)(sizeof(uq_show_slots) / sizeof(uq_show_slots[0])),
  .examples      = uq_show_examples,
  .example_count = (uint8_t)(sizeof(uq_show_examples) / sizeof(uq_show_examples[0])),
  .dispatch_text = "show quotes",
};

static const cmd_arg_desc_t uq_show_args[] = {
  { "sayer", CMD_ARG_NONE, CMD_ARG_OPTIONAL, UQ_SAYER_SZ - 1, NULL },
};

static const cmd_decl_t show_quotes_decl = {
  .module      = "userquote",
  .name        = "quotes",
  .usage       = "show quotes [<sayer>|sayers]",
  .description = "Statistics for this namespace's quote book, or one sayer",
  .help_long   =
      "With nothing after it, the whole book: how many quotes there are,\n"
      "the years it covers, how much of it has never been recalled, the\n"
      "busiest year, and the five people quoted most. Covers the same\n"
      "book quote recalls from.\n"
      "\n"
      "  show quotes            the whole book\n"
      "  show quotes <sayer>    one sayer: their share of the book and\n"
      "                         their rank in it, the same figures for\n"
      "                         their quotes alone, and the five people\n"
      "                         who quoted them most (exact name, any\n"
      "                         case)\n"
      "  show quotes sayers     everyone in the book\n"
      "  show \" ...             short form of show quotes\n"
      "\n"
      "Examples:\n"
      "  show quotes\n"
      "  show quotes hawken\n"
      "  show \" sayers",
  .group       = NAMESPACE_GROUP_EVERYONE,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = uq_cmd_show,
  .parent_path = "show",
  .abbrev      = "\"",
  .arg_desc    = uq_show_args,
  .arg_count   = (uint8_t)(sizeof(uq_show_args) / sizeof(uq_show_args[0])),
  .nl          = &uq_show_nl,
};

static const cmd_decl_t show_quotes_sayers_decl = {
  .module      = "userquote",
  .name        = "sayers",
  .usage       = "show quotes sayers",
  .description = "Everyone in this namespace's quote book",
  .help_long   =
      "An index of every name a quote is saved under, in alphabetical\n"
      "order, each with the number of quotes it has. The most quoted are\n"
      "in bold. Any name on it works with quote <sayer>, and with\n"
      "show quotes <sayer> for that person's own card. Takes no\n"
      "arguments.",
  .group       = NAMESPACE_GROUP_EVERYONE,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = uq_cmd_show_sayers,
  .parent_path = "show/quotes",
};

// Abbrev `"` mirrors the root recall's, so `show "` is the whole card.
//
// `sayers` is a real child, so the bare word is spent on the index.
// Children match whole words only — `sayer` and `say` are names like any
// other — and they match the token as typed, so a sayer saved under that
// exact name is one pair of quotes away: show quotes "sayers".
bool
uq_show_register(void)
{
  if(cmd_register(&show_quotes_decl) != SUCCESS)
    return(FAIL);

  return(cmd_register(&show_quotes_sayers_decl));
}

// One path takes `sayers` with it.
void
uq_show_unregister(void)
{
  cmd_unregister_path("show/quotes");
}
