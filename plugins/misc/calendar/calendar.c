// botmanager — MIT
// Calendar misc plugin: cal(1) for a channel (!calendar).
#define CALENDAR_INTERNAL
#include "calendar.h"

#include <errno.h>
#include <stdlib.h>
#include <strings.h>

#include "colors.h"

static const char *const calendar_months[] = {
  "January", "February", "March",     "April",   "May",      "June",
  "July",    "August",   "September", "October", "November", "December",
};

// Argument handling

// A month by name, whole or shortened to three letters or more.
static bool
calendar_arg_month(const char *s, int *out)
{
  size_t len = strlen(s);
  int    i;

  if(len < 3)
    return(false);

  for(i = 0; i < 12; i++)
    if(strncasecmp(s, calendar_months[i], len) == 0)
    {
      *out = i;
      return(true);
    }

  return(false);
}

static bool
calendar_arg_uint(const char *s, int min, int max, int *out)
{
  char *end;
  long  v;

  errno = 0;
  v     = strtol(s, &end, 10);

  if(errno != 0 || end == s || *end != '\0' || v < min || v > max)
    return(false);

  *out = (int)v;

  return(true);
}

// The boundary, and the grammar: [-3 | -y] [[month] year], the options
// anywhere. A lone number up to 12 is a month — cal(1) reads it as a
// year, and nobody asking a channel for "cal 3" means the third century.
static bool
calendar_parse(const cmd_args_t *parsed, const struct tm *now,
    calendar_spec_t *out)
{
  calendar_spec_t  spec = { .year  = now->tm_year + 1900,
                            .month = now->tm_mon,
                            .span  = CALENDAR_ONE };
  const char      *pos[2];
  int              argc = parsed != NULL ? parsed->argc : 0;
  int              n    = 0;
  int              i;

  for(i = 0; i < argc; i++)
  {
    const char *arg = parsed->argv[i];

    if(strcmp(arg, "-3") == 0)
      spec.span = CALENDAR_THREE;

    else if(strcmp(arg, "-y") == 0)
      spec.span = CALENDAR_YEAR;

    else if(n < 2)
      pos[n++] = arg;

    else
      return(false);
  }

  if(n > 0 && !calendar_arg_month(pos[0], &spec.month))
  {
    if(calendar_arg_uint(pos[0], 1, 12, &spec.month))
      spec.month--;

    else if(n == 1 && calendar_arg_uint(pos[0], CALENDAR_YEAR_MIN,
        CALENDAR_YEAR_MAX, &spec.year))
      spec.span = CALENDAR_YEAR;

    else
      return(false);
  }

  if(n > 1 && !calendar_arg_uint(pos[1], CALENDAR_YEAR_MIN,
      CALENDAR_YEAR_MAX, &spec.year))
    return(false);

  *out = spec;

  return(true);
}

// The calendar itself
//
// cal(1)'s: Julian until 2 September 1752, Gregorian from the day after,
// which was the 14th.

// Zeller's congruence, turned so that Sunday is 0. September 1752 still
// opens under the Julian rule.
static int
calendar_first_weekday(int year, int month)
{
  bool julian = year < 1752 || (year == 1752 && month <= 8);
  int  m      = month + 1;
  int  y      = year;
  int  leaps;

  // January and February close the previous year.
  if(m < 3)
  {
    m += 12;
    y--;
  }

  leaps = julian ? y / 4 + 5 : y / 4 - y / 100 + y / 400;

  return((1 + 13 * (m + 1) / 5 + y + leaps + 6) % 7);
}

static int
calendar_month_days(int year, int month)
{
  static const uint8_t days[] = {
    31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31
  };
  bool leap = year % 4 == 0
      && (year <= 1752 || year % 100 != 0 || year % 400 == 0);

  return(days[month] + (month == 1 && leap));
}

// `serial` counts months from January of year 0, so a caller steps to a
// neighbouring month by adding one.
static void
calendar_fill(int serial, calendar_month_t *out)
{
  int cell;
  int last;
  int day;

  *out = (calendar_month_t){ .year = serial / 12, .month = serial % 12 };

  cell = calendar_first_weekday(out->year, out->month);
  last = calendar_month_days(out->year, out->month);

  for(day = 1; day <= last; day++, cell++)
  {
    if(out->year == 1752 && out->month == 8 && day == 3)
      day = 14;

    out->day[cell / CALENDAR_DAYS][cell % CALENDAR_DAYS] = (uint8_t)day;
  }
}

// Rendering

static void
calendar_center(char *out, size_t cap, const char *text, int width)
{
  int pad = (width - (int)strlen(text)) / 2;

  snprintf(out, cap, "%*s" CLR_BOLD "%s" CLR_RESET, pad > 0 ? pad : 0, "",
      text);
}

// Draw `count` consecutive months side by side, at most CALENDAR_ACROSS.
static void
calendar_draw(const cmd_ctx_t *ctx, int serial, int count, bool with_year,
    const struct tm *now)
{
  calendar_month_t month[CALENDAR_ACROSS];
  char             line[CALENDAR_LINE_SZ] = "";
  char             cell[CALENDAR_CELL_SZ];
  char             title[32];
  int              i;
  int              w;
  int              d;

  for(i = 0; i < count; i++)
  {
    calendar_fill(serial + i, &month[i]);

    if(with_year)
      snprintf(title, sizeof title, "%s %d",
          calendar_months[month[i].month], month[i].year);

    else
      strlcpy(title, calendar_months[month[i].month], sizeof title);

    calendar_center(cell, sizeof cell, title, CALENDAR_COLS);

    if(i < count - 1)
      display_align_left(cell, sizeof cell, CALENDAR_COLS + CALENDAR_GAP);

    display_cat(line, sizeof line, cell);
  }

  cmd_reply(ctx, line);

  line[0] = '\0';

  for(i = 0; i < count; i++)
  {
    snprintf(cell, sizeof cell, "%*s" CLR_GRAY "Su Mo Tu We Th Fr Sa"
        CLR_RESET, i > 0 ? CALENDAR_GAP : 0, "");
    display_cat(line, sizeof line, cell);
  }

  cmd_reply(ctx, line);

  for(w = 0; w < CALENDAR_WEEKS; w++)
  {
    bool any = false;

    line[0] = '\0';

    for(i = 0; i < count; i++)
      for(d = 0; d < CALENDAR_DAYS; d++)
      {
        uint8_t day   = month[i].day[w][d];
        bool    today = day == now->tm_mday
            && month[i].month == now->tm_mon
            && month[i].year == now->tm_year + 1900;
        int     lead  = d > 0 ? 1 : i > 0 ? CALENDAR_GAP : 0;

        if(day == 0)
          snprintf(cell, sizeof cell, "%*s", lead + 2, "");

        else if(today)
          snprintf(cell, sizeof cell, "%*s" CLR_BOLD CLR_GREEN "%2u"
              CLR_RESET, lead, "", day);

        else
          snprintf(cell, sizeof cell, "%*s%2u", lead, "", day);

        any = any || day != 0;
        display_cat(line, sizeof line, cell);
      }

    if(any)
      cmd_reply(ctx, line);
  }
}

// calendar

static void
calendar_cmd(const cmd_ctx_t *ctx)
{
  calendar_spec_t spec;
  struct tm       now;
  time_t          t = time(NULL);
  char            line[CALENDAR_CELL_SZ];
  char            title[8];
  int             serial;
  int             i;

  localtime_r(&t, &now);

  if(!calendar_parse(ctx->parsed, &now, &spec))
  {
    cmd_result_set(ctx, CMD_RESULT_REFUSED);
    cmd_reply(ctx, "I need a month, a year from 1 to 9999, or both. Try "
        CLR_BOLD "calendar dec 2027" CLR_RESET ".");
    return;
  }

  serial = spec.year * 12 + spec.month;

  if(spec.span == CALENDAR_ONE)
  {
    calendar_draw(ctx, serial, 1, true, &now);
    return;
  }

  if(spec.span == CALENDAR_THREE)
  {
    calendar_draw(ctx, serial - 1, 3, true, &now);
    return;
  }

  // Two dozen lines is a flood, and anyone may ask.
  if(ctx->msg != NULL && ctx->msg->channel[0] != '\0')
  {
    cmd_result_set(ctx, CMD_RESULT_REFUSED);
    cmd_reply(ctx, "A whole year is too long for a channel. Ask me in"
        " private, or name a month: " CLR_BOLD "calendar dec 2027"
        CLR_RESET ".");
    return;
  }

  snprintf(title, sizeof title, "%d", spec.year);
  calendar_center(line, sizeof line, title,
      CALENDAR_ACROSS * (CALENDAR_COLS + CALENDAR_GAP) - CALENDAR_GAP);
  cmd_reply(ctx, line);

  for(i = 0; i < 12; i += CALENDAR_ACROSS)
    calendar_draw(ctx, spec.year * 12 + i,
        12 - i < CALENDAR_ACROSS ? 12 - i : CALENDAR_ACROSS, false, &now);
}

// Plugin lifecycle

static const cmd_arg_desc_t calendar_args[] = {
  { "month",  CMD_ARG_NONE, CMD_ARG_OPTIONAL, 0, NULL },
  { "year",   CMD_ARG_NONE, CMD_ARG_OPTIONAL, 0, NULL },
  { "option", CMD_ARG_NONE, CMD_ARG_OPTIONAL, 0, NULL },
};

static const cmd_decl_t calendar_decl = {
  .module      = CALENDAR_CTX,
  .name        = "calendar",
  .usage       = "calendar [-3 | -y] [[month] year]",
  .description = "Show a calendar",
  .help_long   =
      "Show this month, or any other, with today picked out.\n"
      "month is a number from 1 to 12 or a name (dec, december).\n"
      "year is 1 to 9999. On its own it shows the whole year.\n"
      "  -3   the month before and the month after as well\n"
      "  -y   the whole year; private messages only\n"
      "Short form: cal\n"
      "\n"
      "Examples:\n"
      "  calendar              this month\n"
      "  calendar feb          February this year\n"
      "  calendar 7 1976       July 1976\n"
      "  calendar -3           last month, this month and next\n"
      "  calendar 2027         all of 2027",
  .group       = "everyone",
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = calendar_cmd,
  .abbrev      = "cal",
  .arg_desc    = calendar_args,
  .arg_count   = (uint8_t)(sizeof(calendar_args)
      / sizeof(calendar_args[0])),
};

static bool
calendar_init(void)
{
  if(cmd_register(&calendar_decl) != SUCCESS)
    return(FAIL);

  return(SUCCESS);
}

static void
calendar_deinit(void)
{
  cmd_unregister_path("calendar");
}

// Plugin descriptor

const plugin_desc_t bm_plugin_desc = {
  .api_version     = PLUGIN_API_VERSION,
  .name            = "calendar",
  .version         = "1.0",
  .type            = PLUGIN_MISC,
  .kind            = "calendar",
  .provides        = { { .name = "misc_calendar" } },
  .provides_count  = 1,
  .requires        = { { .name = "bot_chat" } },
  .requires_count  = 1,
  .init            = calendar_init,
  .start           = NULL,
  .stop            = NULL,
  .deinit          = calendar_deinit,
  .ext             = NULL,
};
