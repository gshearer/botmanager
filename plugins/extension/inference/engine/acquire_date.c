// botmanager — MIT
// Acquisition engine: when an article was published, read off a feed item or a page.

#include "acquire_priv.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>

// A page names its own publication time in markup a link-preview card
// reads, and SearXNG's news engines name none: 0 of 118 results carried
// publishedDate, 22 of 26 fetched pages carried one of these (2026-12-01).
// Lower rank wins; a page commonly carries several and they agree.
static const struct
{
  const char *name;
  int         rank;
} acq_date_meta[] =
{
  { "article:published_time", 0 },
  { "og:published_time",      0 },
  { "datepublished",          1 },
  { "parsely-pub-date",       2 },
  { "sailthru.date",          2 },
  { "pubdate",                2 },
  { "publishdate",            2 },
  { "dc.date",                3 },
  { "dc.date.issued",         3 },
  { "date",                   4 },
};

static const char *const acq_date_months[12] =
{
  "jan", "feb", "mar", "apr", "may", "jun",
  "jul", "aug", "sep", "oct", "nov", "dec",
};

// RFC 822 named zones a feed still emits. Anything else unnamed is UTC.
static const struct
{
  const char *name;
  int         offset_min;
} acq_date_zones[] =
{
  { "gmt", 0 }, { "ut", 0 }, { "utc", 0 }, { "z", 0 },
  { "est", -300 }, { "edt", -240 }, { "cst", -360 }, { "cdt", -300 },
  { "mst", -420 }, { "mdt", -360 }, { "pst", -480 }, { "pdt", -420 },
};

// Case-insensitive search for a NUL-terminated needle inside a counted
// haystack. The page is the haystack and it carries its own length.
static const char *
acq_date_find(const char *hay, size_t hay_len, const char *needle)
{
  size_t n = strlen(needle);

  if(n == 0 || hay_len < n)
    return(NULL);

  for(size_t i = 0; i + n <= hay_len; i++)
    if(strncasecmp(hay + i, needle, n) == 0)
      return(hay + i);

  return(NULL);
}

// Assemble a broken-down UTC time and an offset east of UTC into an
// epoch, refusing a field out of range. 1990 is older than any article
// worth reading as news and newer than every epoch-zero artifact.
static time_t
acq_date_make(int y, int mo, int d, int h, int mi, int s, int offset_min)
{
  struct tm tm;
  time_t    t;

  if(y < 1990 || y > 2100 || mo < 1 || mo > 12 || d < 1 || d > 31
      || h < 0 || h > 23 || mi < 0 || mi > 59 || s < 0 || s > 60)
    return(0);

  memset(&tm, 0, sizeof(tm));
  tm.tm_year = y - 1900;
  tm.tm_mon  = mo - 1;
  tm.tm_mday = d;
  tm.tm_hour = h;
  tm.tm_min  = mi;
  tm.tm_sec  = s;

  if((t = timegm(&tm)) == (time_t)-1)
    return(0);

  return(t - (time_t)offset_min * 60);
}

// A numeric zone: "+0500", "-05:00", "+05". Writes minutes east of UTC.
static bool
acq_date_numeric_zone(const char *p, int *offset_min)
{
  int sign;
  int hh;
  int mm;

  if(*p != '+' && *p != '-')
    return(false);

  sign = *p == '-' ? -1 : 1;
  p++;

  if(!isdigit((unsigned char)p[0]) || !isdigit((unsigned char)p[1]))
    return(false);

  hh = (p[0] - '0') * 10 + (p[1] - '0');
  p += 2;

  if(*p == ':')
    p++;

  mm = 0;

  if(isdigit((unsigned char)p[0]) && isdigit((unsigned char)p[1]))
    mm = (p[0] - '0') * 10 + (p[1] - '0');

  if(hh > 14 || mm > 59)
    return(false);

  *offset_min = sign * (hh * 60 + mm);
  return(true);
}

// ISO 8601 as feeds and pages write it: a date, optionally a time with
// optional seconds and fraction, optionally a zone. No zone reads as UTC.
static time_t
acq_date_iso(const char *s)
{
  int y;
  int mo;
  int d;
  int h;
  int mi;
  int sec;
  int n;
  int off;

  h = mi = sec = off = 0;
  n = 0;

  if(sscanf(s, "%4d-%2d-%2d%n", &y, &mo, &d, &n) != 3 || n != 10)
    return(0);

  s += n;

  if(*s == 'T' || *s == 't' || *s == ' ')
  {
    n = 0;

    if(sscanf(s + 1, "%2d:%2d%n", &h, &mi, &n) != 2)
      return(acq_date_make(y, mo, d, 0, 0, 0, 0));

    s += 1 + n;

    if(*s == ':' && isdigit((unsigned char)s[1]))
    {
      n = 0;

      if(sscanf(s + 1, "%2d%n", &sec, &n) == 1)
        s += 1 + n;
    }

    if(*s == '.' || *s == ',')
      for(s++; isdigit((unsigned char)*s); s++)
        ;

    if(*s == 'Z' || *s == 'z')
      off = 0;

    else
      (void)acq_date_numeric_zone(s, &off);
  }

  return(acq_date_make(y, mo, d, h, mi, sec, off));
}

// RFC 822 / 2822, the RSS <pubDate> shape: "Tue, 1 Dec 2026 20:00:46 +0000".
// The weekday is optional and never checked; seconds are optional.
static time_t
acq_date_rfc822(const char *s)
{
  char mon[4];
  char zone[8];
  int  d;
  int  y;
  int  h;
  int  mi;
  int  sec;
  int  mo;
  int  off;
  int  n;

  if(isalpha((unsigned char)*s))
  {
    const char *comma = strchr(s, ',');

    if(comma == NULL || comma - s > 9)
      return(0);

    s = comma + 1;
  }

  sec = 0;
  zone[0] = '\0';
  n = 0;

  if(sscanf(s, " %2d %3s %4d %2d:%2d%n", &d, mon, &y, &h, &mi, &n) != 5)
    return(0);

  s += n;

  if(*s == ':')
  {
    n = 0;

    if(sscanf(s + 1, "%2d%n", &sec, &n) == 1)
      s += 1 + n;
  }

  if(y < 100)
    y += 2000;

  mo = 0;

  for(int i = 0; i < 12; i++)
    if(strcasecmp(mon, acq_date_months[i]) == 0)
      mo = i + 1;

  if(mo == 0)
    return(0);

  while(*s == ' ')
    s++;

  off = 0;

  if(!acq_date_numeric_zone(s, &off) && sscanf(s, "%7[A-Za-z]", zone) == 1)
    for(size_t i = 0; i < sizeof(acq_date_zones) / sizeof(acq_date_zones[0]);
        i++)
      if(strcasecmp(zone, acq_date_zones[i].name) == 0)
        off = acq_date_zones[i].offset_min;

  return(acq_date_make(y, mo, d, h, mi, sec, off));
}

time_t
acq_date_parse(const char *s)
{
  if(s == NULL)
    return(0);

  while(isspace((unsigned char)*s))
    s++;

  if(isdigit((unsigned char)s[0]) && isdigit((unsigned char)s[1])
      && isdigit((unsigned char)s[2]) && isdigit((unsigned char)s[3])
      && s[4] == '-')
    return(acq_date_iso(s));

  return(acq_date_rfc822(s));
}

// Copy the value of attribute `attr` out of one tag [tag, end). Quoted
// with either quote; false when absent, unquoted or too long to be a date.
static bool
acq_date_attr(const char *tag, const char *end, const char *attr,
    char *out, size_t cap)
{
  size_t      alen = strlen(attr);
  const char *p    = tag;

  while((p = acq_date_find(p, (size_t)(end - p), attr)) != NULL)
  {
    const char *v = p + alen;
    const char *close;
    char        q;

    // A whole attribute name: not the tail of a longer one.
    if(p > tag && (isalnum((unsigned char)p[-1]) || p[-1] == '-'
        || p[-1] == ':'))
    {
      p = v;
      continue;
    }

    while(v < end && isspace((unsigned char)*v))
      v++;

    if(v >= end || *v != '=')
    {
      p = v;
      continue;
    }

    for(v++; v < end && isspace((unsigned char)*v); v++)
      ;

    if(v >= end || (*v != '"' && *v != '\''))
      return(false);

    q = *v++;

    if((close = memchr(v, q, (size_t)(end - v))) == NULL
        || (size_t)(close - v) >= cap)
      return(false);

    memcpy(out, v, (size_t)(close - v));
    out[close - v] = '\0';
    return(true);
  }

  return(false);
}

// The best-ranked <meta> date in the document, or 0.
static time_t
acq_date_from_meta(const char *html, size_t len)
{
  const char *end  = html + len;
  const char *p    = html;
  time_t      best = 0;
  int         rank = 1 << 30;

  while((p = acq_date_find(p, (size_t)(end - p), "<meta")) != NULL)
  {
    const char *close = memchr(p, '>', (size_t)(end - p));
    char        name   [48];
    char        content[64];

    if(close == NULL)
      break;

    if(acq_date_attr(p, close, "content", content, sizeof(content))
        && (acq_date_attr(p, close, "property", name, sizeof(name))
            || acq_date_attr(p, close, "name", name, sizeof(name))
            || acq_date_attr(p, close, "itemprop", name, sizeof(name))))
    {
      for(size_t i = 0; i < sizeof(acq_date_meta) / sizeof(acq_date_meta[0]);
          i++)
      {
        time_t t;

        if(acq_date_meta[i].rank >= rank
            || strcasecmp(name, acq_date_meta[i].name) != 0)
          continue;

        if((t = acq_date_parse(content)) != 0)
        {
          best = t;
          rank = acq_date_meta[i].rank;
        }
      }
    }

    p = close + 1;
  }

  return(best);
}

// JSON-LD: the first "datePublished": "<value>" in the document.
static time_t
acq_date_from_jsonld(const char *html, size_t len)
{
  const char *end = html + len;
  const char *p   = acq_date_find(html, len, "\"datePublished\"");
  const char *close;
  char        val[64];

  if(p == NULL)
    return(0);

  for(p += 15; p < end && (isspace((unsigned char)*p) || *p == ':'); p++)
    ;

  if(p >= end || *p != '"')
    return(0);

  p++;

  if((close = memchr(p, '"', (size_t)(end - p))) == NULL
      || (size_t)(close - p) >= sizeof(val))
    return(0);

  memcpy(val, p, (size_t)(close - p));
  val[close - p] = '\0';
  return(acq_date_parse(val));
}

// A date the URL path spells: /2023/11/19/ or 2025-03-20 between
// separators. The page markup outranks it; it is the fallback for a page
// that carries none, and it is how the 2021-2023 Ron Jeremy write-ups
// that were re-told as news give themselves away.
static time_t
acq_date_from_url(const char *url)
{
  const char *p;

  if(url == NULL)
    return(0);

  for(p = url; *p != '\0'; p++)
  {
    int y;
    int mo;
    int d;
    int n;

    if(*p != '/' && *p != '-' && *p != '_')
      continue;

    n = 0;

    if(sscanf(p + 1, "%4d/%2d/%2d%n", &y, &mo, &d, &n) == 3 && n == 10
        && (p[11] == '/' || p[11] == '\0' || p[11] == '-'))
      return(acq_date_make(y, mo, d, 0, 0, 0, 0));

    n = 0;

    if(sscanf(p + 1, "%4d-%2d-%2d%n", &y, &mo, &d, &n) == 3 && n == 10
        && !isdigit((unsigned char)p[11]))
      return(acq_date_make(y, mo, d, 0, 0, 0, 0));
  }

  return(0);
}

time_t
acq_page_published(const char *html, size_t len, const char *url,
    time_t now)
{
  time_t t = 0;

  if(html != NULL && len > 0)
  {
    if((t = acq_date_from_meta(html, len)) == 0)
      t = acq_date_from_jsonld(html, len);
  }

  if(t == 0)
    t = acq_date_from_url(url);

  // A date more than a day ahead is a template default or a scheduled
  // embargo, not a publication time.
  if(t > now + 86400)
    return(0);

  return(t);
}

bool
acq_is_stale(time_t published, time_t now, uint32_t max_age_days)
{
  return(published != 0 && max_age_days > 0
      && now - published > (time_t)max_age_days * 86400);
}
