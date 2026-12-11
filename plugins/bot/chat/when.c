// botmanager — MIT
// The moment a person asks for, read off the head of what they typed, and
// the words for one that has passed.

#define WHEN_INTERNAL
#include "when.h"

#include <ctype.h>
#include <inttypes.h>
#include <strings.h>
#include <unistd.h>

// ---------- words ----------

// The word at `p`, blanks before it skipped. false at the end of text.
static bool
when_next_word(const char *p, when_word_t *w)
{
  const char *start;
  size_t      n;

  while(*p == ' ' || *p == '\t')
    p++;

  if(*p == '\0')
    return(false);

  start = p;

  while(*p != '\0' && *p != ' ' && *p != '\t')
    p++;

  w->end = p;
  n      = (size_t)(p - start);

  while(n > 0 && strchr(",;.!?", start[n - 1]) != NULL)
    n--;

  w->long_word = (n >= sizeof(w->raw));

  if(w->long_word)
    n = 0;

  memcpy(w->raw, start, n);
  w->raw[n] = '\0';

  for(size_t i = 0; i <= n; i++)
    w->norm[i] = (char)tolower((unsigned char)w->raw[i]);

  return(true);
}

static bool
when_is(const when_word_t *w, const char *s)
{
  return(strcmp(w->norm, s) == 0);
}

static bool
when_all_digits(const char *s)
{
  if(*s == '\0')
    return(false);

  for(; *s != '\0'; s++)
    if(*s < '0' || *s > '9')
      return(false);

  return(true);
}

// What a zone name may be made of, and the whole reason when_t.tz can
// be quoted into SQL: letters, digits and "/_+-", no leading slash and
// no "..". Explicit ranges rather than isalnum(), which is the
// locale's to answer.
static bool
when_zone_valid(const char *s)
{
  if(s[0] == '\0' || s[0] == '/' || strstr(s, "..") != NULL)
    return(false);

  for(; *s != '\0'; s++)
  {
    char ch = *s;

    if(!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')
        || (ch >= '0' && ch <= '9') || strchr("/_+-", ch) != NULL))
      return(false);
  }

  return(true);
}

static int
when_weekday(const char *norm)
{
  for(size_t i = 0; i < sizeof(when_weekdays) / sizeof(when_weekdays[0]); i++)
    if(strcmp(norm, when_weekdays[i].name) == 0)
      return(when_weekdays[i].dow);

  return(-1);
}

// "mon" or "mon,wed,fri" as a mask; 0 when any piece is not a day.
static uint8_t
when_weekday_list(const char *norm)
{
  const char *p    = norm;
  uint8_t     mask = 0;

  for(;;)
  {
    const char *comma = strchr(p, ',');
    size_t      n     = comma != NULL ? (size_t)(comma - p) : strlen(p);
    char        piece[16];
    int         dow;

    if(n == 0 || n >= sizeof(piece))
      return(0);

    memcpy(piece, p, n);
    piece[n] = '\0';

    if((dow = when_weekday(piece)) < 0)
      return(0);

    mask |= (uint8_t)(1u << dow);

    if(comma == NULL)
      return(mask);

    p = comma + 1;
  }
}

// "december", "dec", "sept" as 1..12; 0 for anything else.
static uint8_t
when_month(const char *norm)
{
  if(strcmp(norm, "sept") == 0)
    return(9);

  for(uint8_t i = 0; i < 12; i++)
    if(strcasecmp(norm, when_month_names[i]) == 0
        || (strlen(norm) == 3 && strncasecmp(norm, when_month_names[i], 3) == 0))
      return((uint8_t)(i + 1));

  return(0);
}

// A day of the month the ways people write one — "1", "1st", "first" —
// or 0. `*ordinal` says it can only be a day, where "1" may be anything.
static uint8_t
when_mday(const char *norm, bool *ordinal)
{
  const char *s = norm;
  unsigned    n = 0;

  *ordinal = true;

  if(strcmp(norm, "first") == 0)
    return(1);

  for(; *s >= '0' && *s <= '9' && s - norm < 2; s++)
    n = n * 10 + (unsigned)(*s - '0');

  if(n < 1 || n > 31)
    return(0);

  if(*s == '\0')
    *ordinal = false;

  else if(strcmp(s, "st") != 0 && strcmp(s, "nd") != 0
      && strcmp(s, "rd") != 0 && strcmp(s, "th") != 0)
    return(0);

  return((uint8_t)n);
}

static uint32_t
when_unit(const char *s)
{
  for(size_t i = 0; i < sizeof(when_units) / sizeof(when_units[0]); i++)
    if(strcmp(s, when_units[i].name) == 0)
      return(when_units[i].secs);

  return(0);
}

// 0 for AM, 12 for PM, -1 for neither.
static int
when_ampm(const char *s)
{
  if(strcmp(s, "am") == 0 || strcmp(s, "a.m") == 0)
    return(0);

  if(strcmp(s, "pm") == 0 || strcmp(s, "p.m") == 0)
    return(12);

  return(-1);
}

// ---------- durations ----------

uint64_t
when_parse_duration(const char *tok)
{
  const char *p     = tok;
  uint64_t    total = 0;

  if(tok == NULL || *tok == '\0')
    return(0);

  // A bare number is seconds — /bot hush has always read it that way.
  if(when_all_digits(tok))
  {
    for(; *p != '\0'; p++)
      if((total = total * 10 + (uint64_t)(*p - '0')) > WHEN_DURATION_MAX)
        return(0);

    return(total);
  }

  // "1h30m": number-unit pairs, every unit a known one. Until this
  // replaced chatbot_parse_duration_secs only the first letter of the
  // first unit was read, so "1h30m" was an hour and "1mo" a minute.
  while(*p != '\0')
  {
    uint64_t n = 0;
    uint32_t mult;
    char     unit[16];
    size_t   u = 0;

    if(*p < '0' || *p > '9')
      return(0);

    for(; *p >= '0' && *p <= '9'; p++)
      if((n = n * 10 + (uint64_t)(*p - '0')) > WHEN_DURATION_MAX)
        return(0);

    for(; *p != '\0' && (*p < '0' || *p > '9'); p++)
    {
      if(u + 1 >= sizeof(unit))
        return(0);

      unit[u++] = (char)tolower((unsigned char)*p);
    }

    unit[u] = '\0';

    if((mult = when_unit(unit)) == 0)
      return(0);

    // n and mult are each bounded, so the product cannot wrap.
    if((total += n * mult) > WHEN_DURATION_MAX)
      return(0);
  }

  return(total);
}

// A delay — "15m", "1h30m", or a number and its unit as two words
// ("15 minutes"). Consumes it into out->secs, or consumes nothing.
static bool
when_try_duration(when_cur_t *c)
{
  when_word_t w;
  when_word_t nx;
  const char *end;
  uint64_t    secs;
  bool        more;

  if(!when_next_word(c->p, &w) || w.long_word)
    return(false);

  more = when_next_word(w.end, &nx) && !nx.long_word;
  end  = w.end;
  secs = when_parse_duration(w.norm);

  if(when_all_digits(w.norm) && more)
  {
    // "3 pm" is a clock and "1 december" a date, and the clock grammar
    // will say so.
    if(when_ampm(nx.norm) >= 0 || when_month(nx.norm) != 0)
      return(false);

    // Neither is a fixed length, and the number alone would be read as
    // seconds: "6 months" must not come due in six of them.
    if(when_is(&nx, "month") || when_is(&nx, "months")
        || when_is(&nx, "year") || when_is(&nx, "years"))
    {
      c->unsupported = true;
      c->why = "I can't count off months or years — give me a date"
          " instead";
      return(false);
    }

    if(when_unit(nx.norm) != 0)
    {
      secs *= when_unit(nx.norm);
      end   = nx.end;
    }
  }

  if(secs == 0 || secs > WHEN_DURATION_MAX)
    return(false);

  c->out->secs = secs;
  c->p         = end;
  return(true);
}

// ---------- clock parts ----------

// A time of day: "3pm", "3:30 PM", "15:00", "noon". A bare hour counts
// only after "at", and then only past 12 — "at 3" is a coin toss the
// person has to call, never one we call for them. HH:MM with no AM/PM
// is 24-hour.
static when_part_t
when_try_time(when_cur_t *c, bool after_at)
{
  when_word_t w;
  when_word_t nx;
  const char *s;
  const char *end;
  unsigned    h      = 0;
  unsigned    m      = 0;
  size_t      nd     = 0;
  bool        colon  = false;
  int         ampm   = -1;

  if(!when_next_word(c->p, &w) || w.long_word)
    return(WHEN_PART_NONE);

  if(when_is(&w, "noon") || when_is(&w, "midnight"))
  {
    c->out->minute = when_is(&w, "noon") ? 720 : 0;
    c->p           = w.end;
    return(WHEN_PART_FOUND);
  }

  for(s = w.norm; *s >= '0' && *s <= '9' && nd < 3; s++, nd++)
    h = h * 10 + (unsigned)(*s - '0');

  if(nd == 0 || nd > 2)
    return(WHEN_PART_NONE);

  if(*s == ':')
  {
    if(!(s[1] >= '0' && s[1] <= '9' && s[2] >= '0' && s[2] <= '9'))
      return(WHEN_PART_NONE);

    m     = (unsigned)(s[1] - '0') * 10 + (unsigned)(s[2] - '0');
    s    += 3;
    colon = true;
  }

  end = w.end;

  if(*s != '\0')
  {
    if((ampm = when_ampm(s)) < 0)
      return(WHEN_PART_NONE);
  }

  else if(when_next_word(w.end, &nx) && (ampm = when_ampm(nx.norm)) >= 0)
    end = nx.end;

  if(ampm < 0 && !colon && !after_at)
    return(WHEN_PART_NONE);

  if(m > 59)
  {
    c->why = "minutes run 00 to 59";
    return(WHEN_PART_ERROR);
  }

  if(ampm >= 0)
  {
    if(h < 1 || h > 12)
    {
      c->why = "with AM or PM the hour runs 1 to 12";
      return(WHEN_PART_ERROR);
    }

    h = h % 12 + (unsigned)ampm;
  }

  else if(!colon && h <= 12)
  {
    c->why = "is that AM or PM? (say 3pm, or 15:00)";
    return(WHEN_PART_ERROR);
  }

  else if(h > 23)
  {
    c->why = "the hour runs 0 to 23";
    return(WHEN_PART_ERROR);
  }

  c->out->minute = (uint16_t)(h * 60 + m);
  c->p           = end;
  return(WHEN_PART_FOUND);
}

// The time, with or without its "at". An "at" that is not followed by
// a time is an error rather than the start of the message, because
// every caller asks only while the phrase still owes one.
static when_part_t
when_try_at_time(when_cur_t *c)
{
  when_word_t w;
  const char *save = c->p;
  when_part_t t;

  if(!when_next_word(c->p, &w) || !when_is(&w, "at"))
    return(when_try_time(c, false));

  c->p = w.end;
  t    = when_try_time(c, true);

  if(t == WHEN_PART_NONE)
  {
    c->p   = save;
    c->why = "at what time?";
    return(WHEN_PART_ERROR);
  }

  return(t);
}

static bool
when_try_zone(when_cur_t *c)
{
  when_word_t w;
  when_word_t nx;
  const char *zone = NULL;

  if(!when_next_word(c->p, &w) || w.long_word)
    return(false);

  for(size_t i = 0; i < sizeof(when_zones) / sizeof(when_zones[0]); i++)
    if(strcmp(w.norm, when_zones[i].name) == 0)
    {
      zone = when_zones[i].zone;
      break;
    }

  if(zone != NULL && strlen(w.raw) == 2)
    for(const char *s = w.raw; *s != '\0'; s++)
      if(*s < 'A' || *s > 'Z')
        zone = NULL;

  // An IANA name is Area/Location and every Area is a word, which is
  // what keeps "at 3pm 50/50 split" a message rather than a zone.
  if(zone == NULL && strchr(w.raw, '/') != NULL && when_zone_valid(w.raw)
      && ((w.raw[0] >= 'A' && w.raw[0] <= 'Z')
          || (w.raw[0] >= 'a' && w.raw[0] <= 'z')))
    zone = w.raw;

  if(zone == NULL)
    return(false);

  // Both sources fit: the table's literals are short and `raw` is
  // already bounded by WHEN_TZ_SZ.
  strlcpy(c->out->tz, zone, sizeof(c->out->tz));
  c->out->tz_named = true;
  c->p             = w.end;

  if(when_next_word(c->p, &nx) && when_is(&nx, "time"))
    c->p = nx.end;

  return(true);
}

// The days a repeat lands on: "day", "weekday", "weekend", "monday",
// "mon,wed,fri", "monday and thursday". 0 when the word is none of it.
static uint8_t
when_try_days(when_cur_t *c)
{
  when_word_t w;
  uint8_t     mask;

  if(!when_next_word(c->p, &w) || w.long_word)
    return(0);

  if(when_is(&w, "day") || when_is(&w, "days"))
    mask = WHEN_DAYS_ALL;

  else if(when_is(&w, "weekday") || when_is(&w, "weekdays"))
    mask = 0x3e;

  else if(when_is(&w, "weekend") || when_is(&w, "weekends"))
    mask = 0x41;

  else if((mask = when_weekday_list(w.norm)) == 0)
    return(0);

  c->p = w.end;

  for(;;)
  {
    when_word_t nx;
    when_word_t day;
    uint8_t     more;

    if(!when_next_word(c->p, &nx) || nx.long_word)
      break;

    if(when_is(&nx, "and") || when_is(&nx, "&"))
    {
      if(!when_next_word(nx.end, &day)
          || (more = when_weekday_list(day.norm)) == 0)
        break;

      c->p = day.end;
    }

    else if((more = when_weekday_list(nx.norm)) != 0)
      c->p = nx.end;

    else
      break;

    mask |= more;
  }

  return(mask);
}

// "2026-12-25". Only a one-shot may name its year.
static bool
when_try_iso_date(when_cur_t *c, const when_word_t *w)
{
  const char *s = w->norm;
  unsigned    month;
  unsigned    mday;

  if(strlen(s) != 10)
    return(false);

  for(size_t i = 0; i < 10; i++)
    if(i == 4 || i == 7 ? s[i] != '-' : s[i] < '0' || s[i] > '9')
      return(false);

  month = (unsigned)(s[5] - '0') * 10 + (unsigned)(s[6] - '0');
  mday  = (unsigned)(s[8] - '0') * 10 + (unsigned)(s[9] - '0');

  if(s[0] != '2' || s[1] != '0' || month < 1 || month > 12 || mday < 1
      || mday > when_month_days[month - 1])
    return(false);

  c->out->days  = 0;
  c->out->year  = (uint16_t)(2000 + (s[2] - '0') * 10 + (s[3] - '0'));
  c->out->month = (uint8_t)month;
  c->out->mday  = (uint8_t)mday;
  c->p          = w->end;
  return(true);
}

// "second thursday", "last friday": which one, the weekday into `*days`
// and `*end` past both words. 0 when it is not that.
static uint8_t
when_nth_weekday(const when_word_t *w, const char **end, uint8_t *days)
{
  when_word_t day;
  int         dow;

  for(uint8_t i = 0; i < WHEN_NTH_LAST; i++)
  {
    if(!when_is(w, when_nths[i].word) && !when_is(w, when_nths[i].number))
      continue;

    if(!when_next_word(w->end, &day) || (dow = when_weekday(day.norm)) < 0)
      return(0);

    *days = (uint8_t)(1u << dow);
    *end  = day.end;
    return((uint8_t)(i + 1));
  }

  return(0);
}

// The month after a day: "of december", "in december", "of the month",
// "of every month", "of every december" — or nothing at all, which is
// FOUND with `*month` untouched. An "of" that is none of those makes the
// day somebody's words ("the 1st of many"), where an "in" only begins
// the message ("the first monday in the office").
static when_part_t
when_month_tail(when_cur_t *c, const char **end, uint8_t *month)
{
  when_word_t w;
  when_word_t nx;
  bool        of;
  bool        each;
  uint8_t     named;

  if(!when_next_word(*end, &w))
    return(WHEN_PART_FOUND);

  of = when_is(&w, "of");

  if(!of && !when_is(&w, "in"))
    return(WHEN_PART_FOUND);

  if(!when_next_word(w.end, &nx))
    return(of ? WHEN_PART_NONE : WHEN_PART_FOUND);

  each = when_is(&nx, "every") || when_is(&nx, "each");

  if((each || when_is(&nx, "the")) && !when_next_word(nx.end, &nx))
    return(of ? WHEN_PART_NONE : WHEN_PART_FOUND);

  if((named = when_month(nx.norm)) == 0 && !when_is(&nx, "month"))
    return(of ? WHEN_PART_NONE : WHEN_PART_FOUND);

  *month      = named;
  *end        = nx.end;
  c->of_month = true;
  c->each     = each;
  return(WHEN_PART_FOUND);
}

// Whether the day just read is a count of something else — "the 5th
// monday", "every 2nd week" — which no rule here can keep.
static bool
when_day_is_count(when_cur_t *c, const char *end)
{
  when_word_t w;

  if(!when_next_word(end, &w))
    return(false);

  if(when_weekday(w.norm) >= 0)
    c->why = "I can only count a weekday from the first to the fourth of a"
        " month, or the last";

  else if(when_is(&w, "day") || when_is(&w, "week") || when_is(&w, "month")
      || when_is(&w, "weekday") || when_is(&w, "weekend"))
    c->why = "I can't count off days, weeks or months that way — give me a"
        " date, or a day of the week";

  else
    return(false);

  c->unsupported = true;
  return(true);
}

// A calendar day: "december 1", "dec 1st 2027", "the 1st of december",
// "2026-12-25", "the second thursday of december", and where `lone`
// allows a day without its month, "the 1st" and "the last friday". NONE
// consumes nothing. A month with no day in it is NONE too: "may" and
// "april" begin messages, and name people.
static when_part_t
when_try_date(when_cur_t *c, bool lone)
{
  when_word_t w;
  when_word_t nx;
  const char *end     = NULL;
  bool        repeats = (c->out->kind == WHEN_DATES);
  bool        ordinal = false;
  uint8_t     month;
  uint8_t     mday    = 0;
  uint8_t     days    = 0;
  uint8_t     nth;

  c->of_month = false;
  c->each     = false;

  if(!when_next_word(c->p, &w))
    return(WHEN_PART_NONE);

  if(!repeats && when_try_iso_date(c, &w))
    return(WHEN_PART_FOUND);

  if(when_is(&w, "the") && !when_next_word(w.end, &w))
    return(WHEN_PART_NONE);

  if((month = when_month(w.norm)) != 0)
  {
    // "december 1", "december the 1st", "december on the second thursday".
    if(!when_next_word(w.end, &w)
        || (when_is(&w, "on") && !when_next_word(w.end, &w))
        || (when_is(&w, "the") && !when_next_word(w.end, &w)))
      return(WHEN_PART_NONE);

    if((nth = when_nth_weekday(&w, &end, &days)) == 0)
    {
      mday = when_mday(w.norm, &ordinal);
      end  = w.end;
    }
  }

  else
  {
    if((nth = when_nth_weekday(&w, &end, &days)) == 0)
    {
      mday = when_mday(w.norm, &ordinal);
      end  = w.end;
    }

    if(nth == 0 && mday == 0)
      return(WHEN_PART_NONE);

    if(mday != 0 && when_next_word(end, &nx)
        && (month = when_month(nx.norm)) != 0)
      end = nx.end;

    else if(when_month_tail(c, &end, &month) != WHEN_PART_FOUND)
      return(WHEN_PART_NONE);

    if(month == 0)
    {
      if(!lone || (mday != 0 && !ordinal))
        return(WHEN_PART_NONE);

      if(mday != 0 && !c->of_month && when_day_is_count(c, end))
        return(WHEN_PART_ERROR);
    }
  }

  if(nth == 0 && mday == 0)
    return(WHEN_PART_NONE);

  if(month != 0 && mday > when_month_days[month - 1])
  {
    c->why = "that month doesn't have that many days";
    return(WHEN_PART_ERROR);
  }

  if(!repeats && !c->each && month != 0 && when_next_word(end, &nx)
      && strlen(nx.norm) == 4 && when_all_digits(nx.norm)
      && nx.norm[0] == '2' && nx.norm[1] == '0')
  {
    c->out->year = (uint16_t)(2000 + (nx.norm[2] - '0') * 10
        + (nx.norm[3] - '0'));
    end = nx.end;
  }

  c->out->month = month;
  c->out->mday  = mday;
  c->out->nth   = nth;
  c->out->days  = days;
  c->p          = end;
  return(WHEN_PART_FOUND);
}

// The day a one-shot lands on: "today", "tomorrow", or the next
// "friday" — which is today, if the time has not passed yet.
static bool
when_try_dayword(when_cur_t *c)
{
  when_word_t w;
  int         dow;

  if(!when_next_word(c->p, &w) || w.long_word)
    return(false);

  if(when_is(&w, "today") || when_is(&w, "tomorrow"))
  {
    c->out->days = WHEN_DAYS_ALL;
    c->out->lo   = when_is(&w, "tomorrow") ? 1 : 0;
    c->out->hi   = c->out->lo;
  }

  else if((dow = when_weekday(w.norm)) >= 0)
  {
    c->out->days = (uint8_t)(1u << dow);
    c->out->lo   = 0;
    c->out->hi   = 7;
  }

  else
    return(false);

  c->p = w.end;
  return(true);
}

// Any day a one-shot may name. "friday december 18" is the date: the
// weekday beside it is the person checking themselves. "the 1st of every
// month" repeats, whatever word the phrase began with.
static when_part_t
when_try_day(when_cur_t *c, bool lone)
{
  bool        word = when_try_dayword(c);
  when_part_t part = when_try_date(c, lone && !word);

  if(part == WHEN_PART_FOUND)
  {
    c->out->kind = c->each ? WHEN_DATES : WHEN_DATE;
    c->out->lo   = 0;
    c->out->hi   = 0;
  }

  return(part == WHEN_PART_NONE && word ? WHEN_PART_FOUND : part);
}

// A clock form that names no zone means the daemon's.
static bool
when_finish_zone(when_cur_t *c)
{
  if(c->out->tz_named)
    return(SUCCESS);

  if(c->local_tz == NULL || !when_zone_valid(c->local_tz)
      || strlcpy(c->out->tz, c->local_tz, sizeof(c->out->tz))
          >= sizeof(c->out->tz))
  {
    c->why = "I can't tell what timezone I'm in — name one"
        " (e.g. 3pm America/New_York)";
    return(FAIL);
  }

  return(SUCCESS);
}

// ---------- the two clock grammars ----------

// "every monday at 3pm EST", "every weekday at 8:30", "every 2h",
// "daily at 9am", "every december 1 at 7pm", "every month on the 1st at
// 9am", "every second thursday of december at 7pm". The time is required: a repeat with no hour in it is a question
// to put back to the person, not a default to pick.
static bool
when_parse_every(when_cur_t *c, const when_word_t *head)
{
  when_word_t w;
  bool        monthly   = when_is(head, "monthly");
  bool        yearly    = when_is(head, "yearly") || when_is(head, "annually");
  bool        have_date = false;
  bool        have_time = false;
  bool        have_zone = false;

  if(when_is(head, "every") && when_next_word(c->p, &w))
  {
    monthly = when_is(&w, "month");
    yearly  = when_is(&w, "year");

    if(monthly || yearly)
      c->p = w.end;
  }

  if(when_is(head, "daily"))
  {
    c->out->kind = WHEN_WEEKLY;
    c->out->days = WHEN_DAYS_ALL;
  }

  else if(monthly || yearly)
    c->out->kind = WHEN_DATES;

  else if((c->out->days = when_try_days(c)) != 0)
    c->out->kind = WHEN_WEEKLY;

  else if(when_try_duration(c))
  {
    c->out->kind = WHEN_EVERY;
    return(SUCCESS);
  }

  else
  {
    when_part_t part;

    c->out->kind = WHEN_DATES;
    part         = when_try_date(c, true);

    if(part == WHEN_PART_ERROR)
      return(FAIL);

    if(part == WHEN_PART_NONE)
    {
      c->unsupported = true;

      if(c->why == NULL)
        c->why = when_next_word(c->p, &w) && when_month(w.norm) != 0
            ? "I can't repeat on a whole month — I need the day as well"
            : "I can't repeat on that — I can do every few minutes, hours"
              " or days, days of the week, a day of the month, or a date"
              " every year";

      return(FAIL);
    }

    // "every second thursday" is every other one to most people and the
    // second of the month to the rest. "first" and "last" are only ever
    // the month's.
    if(c->out->nth > 1 && c->out->nth < WHEN_NTH_LAST && c->out->month == 0
        && !c->of_month)
    {
      c->unsupported = true;
      c->why = "I can't do every other or every third week — if you mean the"
          " second or third one of each month, say of the month";
      return(FAIL);
    }

    have_date = true;
  }

  while(when_next_word(c->p, &w))
  {
    if(c->out->kind == WHEN_DATES && !have_date)
    {
      const char *save = c->p;
      when_part_t part;

      if(when_is(&w, "on"))
        c->p = w.end;

      part = when_try_date(c, true);

      if(part == WHEN_PART_ERROR)
        return(FAIL);

      if(part == WHEN_PART_FOUND)
      {
        have_date = true;
        continue;
      }

      c->p = save;
    }

    if(!have_time)
    {
      when_part_t t = when_try_at_time(c);

      if(t == WHEN_PART_ERROR)
        return(FAIL);

      if(t == WHEN_PART_FOUND)
      {
        have_time = true;
        continue;
      }
    }

    if(have_time && !have_zone && when_try_zone(c))
    {
      have_zone = true;
      continue;
    }

    break;
  }

  if(c->out->kind == WHEN_DATES && (!have_date
      || (monthly && c->out->month != 0) || (yearly && c->out->month == 0)))
  {
    c->why = "on which date? (e.g. every december 1 at 7pm, or every"
        " month on the 1st at 9am)";
    return(FAIL);
  }

  if(!have_time)
  {
    c->why = "at what time? (e.g. every monday at 3pm)";
    return(FAIL);
  }

  return(when_finish_zone(c));
}

// A one-shot on the clock: "at 3pm", "tomorrow at 9am", "friday
// 15:00", "at 3pm on monday EST", "on december 1 at 7pm". Each part at
// most once, in any order, and the first word that is none of them
// starts the message. With no day named it is the next such time —
// today, or tomorrow.
//
// Before the time, "the 1st" can only be the day. After it the message
// may have begun, so there a day with no month needs "on the" in front:
// "at 5pm on 1st avenue" is a place.
//
// A date followed by "every year", or a day of the month by "every
// month", was a repeat all along.
static bool
when_parse_clock(when_cur_t *c)
{
  when_word_t w;
  bool        have_day  = false;
  bool        have_time = false;
  bool        have_zone = false;

  c->out->kind = WHEN_CLOCK;
  c->out->days = WHEN_DAYS_ALL;
  c->out->lo   = 0;
  c->out->hi   = 1;

  while(when_next_word(c->p, &w))
  {
    when_word_t span;
    when_part_t day;

    if(!have_day && when_is(&w, "on"))
    {
      const char *save = c->p;
      when_word_t nx;

      c->p = w.end;
      day  = when_try_day(c, !have_time
          || (when_next_word(w.end, &nx) && when_is(&nx, "the")));

      if(day == WHEN_PART_ERROR)
        return(FAIL);

      if(day == WHEN_PART_FOUND)
      {
        have_day = true;
        continue;
      }

      c->p = save;

      // "at 3pm on the call" — a complete moment, then the message.
      if(have_time)
        break;

      c->why = "on which day?";
      return(FAIL);
    }

    if(!have_day)
    {
      day = when_try_day(c, !have_time);

      if(day == WHEN_PART_ERROR)
        return(FAIL);

      if(day == WHEN_PART_FOUND)
      {
        have_day = true;
        continue;
      }
    }

    if(!have_time)
    {
      when_part_t t = when_try_at_time(c);

      if(t == WHEN_PART_ERROR)
        return(FAIL);

      if(t == WHEN_PART_FOUND)
      {
        have_time = true;
        continue;
      }
    }

    if(have_time && !have_zone && when_try_zone(c))
    {
      have_zone = true;
      continue;
    }

    if(c->out->kind == WHEN_DATE && c->out->year == 0
        && when_is(&w, "every") && when_next_word(w.end, &span)
        && when_is(&span, c->out->month != 0 ? "year" : "month"))
    {
      c->out->kind = WHEN_DATES;
      c->p         = span.end;
      continue;
    }

    break;
  }

  if(!have_time)
  {
    if(c->why == NULL)
      c->why = have_day ? "at what time? (e.g. tomorrow at 9am)"
          : "I can't tell when you mean — try 20m, at 3pm, tomorrow at"
            " 9am, on december 1 at 7pm, every monday at 3pm, or back";
    return(FAIL);
  }

  return(when_finish_zone(c));
}

// ---------- public ----------

when_status_t
when_parse(const char *text, const char *local_tz, when_t *out,
    const char **rest, const char **why)
{
  when_cur_t  c  = { .p = text != NULL ? text : "", .local_tz = local_tz,
                     .out = out };
  when_word_t w;
  bool        ok = SUCCESS;

  memset(out, 0, sizeof(*out));

  if(!when_next_word(c.p, &w))
  {
    *why = "tell me when — e.g. 20m, at 3pm, every monday at 3pm, or back";
    return(WHEN_MALFORMED);
  }

  if(when_is(&w, "back"))
  {
    out->kind = WHEN_BACK;
    c.p       = w.end;
  }

  else if(when_is(&w, "every") || when_is(&w, "daily")
      || when_is(&w, "monthly") || when_is(&w, "yearly")
      || when_is(&w, "annually"))
  {
    c.p = w.end;
    ok  = when_parse_every(&c, &w);
  }

  else if(when_is(&w, "in"))
  {
    c.p = w.end;

    if(!when_try_duration(&c))
    {
      if(c.why == NULL)
        c.why = "in how long? (e.g. in 20m)";

      ok = FAIL;
    }
  }

  // A delay first: no duration reads as a clock, and "3 pm" is refused
  // here so the clock grammar gets it.
  else if(!when_try_duration(&c))
    ok = when_parse_clock(&c);

  if(ok != SUCCESS)
  {
    *why = c.why;
    return(c.unsupported ? WHEN_UNSUPPORTED : WHEN_MALFORMED);
  }

  while(*c.p == ' ' || *c.p == '\t')
    c.p++;

  *rest = c.p;
  return(WHEN_OK);
}

bool
when_repeat_restore(const when_stored_t *stored, when_t *out)
{
  memset(out, 0, sizeof(*out));

  if(stored->days != 0 || stored->mday != 0)
  {
    if(stored->days < 0 || stored->days > WHEN_DAYS_ALL
        || stored->nth < 0 || stored->nth > WHEN_NTH_LAST
        || (stored->nth != 0 && (stored->mday != 0
            || (stored->days & (stored->days - 1)) != 0))
        || stored->month < 0 || stored->month > 12
        || stored->mday < 0 || stored->mday > 31
        || (stored->month != 0
            && stored->mday > when_month_days[stored->month - 1])
        || stored->minute < 0 || stored->minute >= 1440
        || stored->tz == NULL || !when_zone_valid(stored->tz)
        || strlcpy(out->tz, stored->tz, sizeof(out->tz)) >= sizeof(out->tz))
      return(FAIL);

    out->kind     = stored->mday != 0 || stored->nth != 0 ? WHEN_DATES
        : WHEN_WEEKLY;
    out->days     = (uint8_t)stored->days;
    out->nth      = (uint8_t)stored->nth;
    out->month    = (uint8_t)stored->month;
    out->mday     = (uint8_t)stored->mday;
    out->minute   = (uint16_t)stored->minute;
    out->tz_named = true;
    return(SUCCESS);
  }

  if(stored->secs <= 0 || (uint64_t)stored->secs > WHEN_DURATION_MAX)
    return(FAIL);

  out->kind = WHEN_EVERY;
  out->secs = (uint64_t)stored->secs;
  return(SUCCESS);
}

static const char *
when_zoneinfo_tail(const char *path)
{
  const char *z = strstr(path, "zoneinfo/");

  return(z != NULL ? z + strlen("zoneinfo/") : NULL);
}

bool
when_local_zone(char *dst, size_t cap)
{
  const char *env  = getenv("TZ");
  const char *name = NULL;
  char        link[256];
  ssize_t     n;

  if(env != NULL && env[0] != '\0')
  {
    if(env[0] == ':')
      env++;

    name = env[0] == '/' ? when_zoneinfo_tail(env) : env;
  }

  else if((n = readlink("/etc/localtime", link, sizeof(link) - 1)) > 0)
  {
    link[n] = '\0';
    name    = when_zoneinfo_tail(link);
  }

  // A POSIX rule string in $TZ ("EST5EDT,M3.2.0,M11.1.0") or a copied
  // rather than linked /etc/localtime names no zone we can pass on —
  // and a clock form refused beats one resolved in the wrong place.
  if(name == NULL || !when_zone_valid(name)
      || strlcpy(dst, name, cap) >= cap)
    return(FAIL);

  return(SUCCESS);
}

void
when_fmt_minute(uint16_t minute, char *dst, size_t cap)
{
  unsigned h   = (unsigned)(minute / 60) % 24;
  unsigned h12 = h % 12 == 0 ? 12 : h % 12;

  snprintf(dst, cap, "%u:%02u %s", h12, (unsigned)(minute % 60),
      h < 12 ? "AM" : "PM");
}

void
when_fmt_now(time_t now, char *dst, size_t cap)
{
  struct tm tm;
  char      day[48];
  char      clock[16];
  char      zone[16];

  localtime_r(&now, &tm);
  strftime(day, sizeof(day), "%A, %B", &tm);
  strftime(zone, sizeof(zone), "%Z", &tm);
  when_fmt_minute((uint16_t)(tm.tm_hour * 60 + tm.tm_min), clock,
      sizeof(clock));

  snprintf(dst, cap, "%s %d, %d, %s %s", day, tm.tm_mday,
      tm.tm_year + 1900, clock, zone);
}

// Days from 1970 to the calendar day `tm` falls on, whatever its zone.
static int64_t
when_day_number(const struct tm *tm)
{
  struct tm d = { .tm_year = tm->tm_year, .tm_mon = tm->tm_mon,
                  .tm_mday = tm->tm_mday };

  return((int64_t)timegm(&d) / 86400);
}

void
when_fmt_ago(time_t then, time_t now, char *dst, size_t cap)
{
  struct tm   a;
  struct tm   b;
  char        date[24];
  const char *unit;
  int64_t     days;
  int64_t     n;

  localtime_r(&then, &a);
  localtime_r(&now, &b);
  days = when_day_number(&b) - when_day_number(&a);

  if(days <= 0)
  {
    strlcpy(dst, "earlier today", cap);
    return;
  }

  if(days == 1)
  {
    strlcpy(dst, "yesterday", cap);
    return;
  }

  if(days < 14)       { n = days;       unit = "days";   }
  else if(days < 60)  { n = days / 7;   unit = "weeks";  }
  else if(days < 730) { n = days / 30;  unit = "months"; }
  else                { n = days / 365; unit = "years";  }

  strftime(date, sizeof(date), "%b", &a);

  if(a.tm_year == b.tm_year)
    snprintf(dst, cap, "%" PRId64 " %s ago (%s %d)", n, unit, date, a.tm_mday);

  else
    snprintf(dst, cap, "%" PRId64 " %s ago (%s %d %d)", n, unit, date,
        a.tm_mday, a.tm_year + 1900);
}

// "day", "weekday", "Monday", "Monday and Thursday", "Monday,
// Wednesday and Friday" — Monday first, because that is how a week
// reads aloud even where a calendar starts on Sunday.
static void
when_describe_days(uint8_t days, char *dst, size_t cap)
{
  static const uint8_t order[7] = { 1, 2, 3, 4, 5, 6, 0 };
  size_t               total    = 0;
  size_t               seen     = 0;

  dst[0] = '\0';

  if(days == WHEN_DAYS_ALL)
  {
    strlcpy(dst, "day", cap);
    return;
  }

  if(days == 0x3e)
  {
    strlcpy(dst, "weekday", cap);
    return;
  }

  for(size_t i = 0; i < 7; i++)
    if(days & (1u << order[i]))
      total++;

  for(size_t i = 0; i < 7; i++)
  {
    if(!(days & (1u << order[i])))
      continue;

    if(seen > 0)
      strlcat(dst, seen + 1 == total ? " and " : ", ", cap);

    strlcat(dst, when_day_names[order[i]], cap);
    seen++;
  }
}

// "December 1", "second Thursday of December"; "month on the 1st" and
// "last Friday of the month" when the rule names no month.
static void
when_describe_date(const when_t *w, char *dst, size_t cap)
{
  const char *suffix = "th";

  if(w->nth != 0)
  {
    char day[16];

    when_describe_days(w->days, day, sizeof(day));
    snprintf(dst, cap, "%s %s of %s", when_nths[w->nth - 1].word, day,
        w->month != 0 ? when_month_names[w->month - 1] : "the month");
    return;
  }

  if(w->month != 0)
  {
    snprintf(dst, cap, "%s %u", when_month_names[w->month - 1],
        (unsigned)w->mday);
    return;
  }

  if(w->mday / 10 != 1)
    switch(w->mday % 10)
    {
      case 1: suffix = "st"; break;
      case 2: suffix = "nd"; break;
      case 3: suffix = "rd"; break;
    }

  snprintf(dst, cap, "month on the %u%s", (unsigned)w->mday, suffix);
}

// "90s", "15m", "2h", "1h30m", "1d12h" — the largest two parts, which
// is all a repeat interval ever needs to say.
static void
when_fmt_secs(uint64_t secs, char *dst, size_t cap)
{
  static const struct
  {
    uint64_t secs;
    char     unit;
  } parts[] = { { 86400, 'd' }, { 3600, 'h' }, { 60, 'm' }, { 1, 's' } };
  size_t pos  = 0;
  int    used = 0;

  dst[0] = '\0';

  for(size_t i = 0; i < 4 && used < 2 && pos < cap; i++)
  {
    uint64_t n = secs / parts[i].secs;
    int      k;

    if(n == 0)
    {
      // Once the leading part is written, a zero between two parts
      // ends the phrase: "1d" rather than "1d0h".
      if(used > 0)
        break;

      continue;
    }

    k = snprintf(dst + pos, cap - pos, "%llu%c", (unsigned long long)n,
        parts[i].unit);

    if(k < 0)
      break;

    pos  += (size_t)k;
    secs -= n * parts[i].secs;
    used++;
  }
}

void
when_describe_repeat(const when_t *w, const char *local_tz, char *dst,
    size_t cap)
{
  char days[96];
  char clock[16];

  dst[0] = '\0';

  if(w->kind == WHEN_EVERY)
  {
    char span[32];

    when_fmt_secs(w->secs, span, sizeof(span));
    snprintf(dst, cap, "every %s", span);
    return;
  }

  if(w->kind == WHEN_WEEKLY)
    when_describe_days(w->days, days, sizeof(days));

  else if(w->kind == WHEN_DATES)
    when_describe_date(w, days, sizeof(days));

  else
    return;

  when_fmt_minute(w->minute, clock, sizeof(clock));

  if(local_tz != NULL && strcmp(w->tz, local_tz) == 0)
    snprintf(dst, cap, "every %s at %s", days, clock);

  else
    snprintf(dst, cap, "every %s at %s (%s)", days, clock, w->tz);
}
