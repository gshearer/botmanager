// botmanager — MIT
// Cases for reading an article's publication time off a feed item or a page.
//
// hedgehogg told the same years-old stories as news for months because
// nothing in acquisition knew when anything was published: a 2023 article
// digested today was stored as today's. A date read wrong is that failure
// again, silently, so the rows below are the shapes a feed and a page
// write the date in, and the ways a page can lie about it.

#include "test.h"

#include "acquire_priv.h"

#include <stdint.h>
#include <string.h>

#define SUITE "acq_date"

// 2026-12-01T20:00:46Z and friends, computed independently.
#define T_PUB       1796155246    // 2026-12-01 20:00:46 UTC
#define T_PUB_MIN   1796155200    // 2026-12-01 20:00:00 UTC
#define T_NOW       (T_PUB + 3600)

typedef struct
{
  const char *name;
  const char *in;
  time_t      want;
} parse_case_t;

static const parse_case_t parse_cases[] = {
  { "RSS pubDate with a numeric zone",
    "Tue, 1 Dec 2026 20:00:46 +0000", T_PUB },
  { "no weekday, GMT",
    "01 Dec 2026 20:00:46 GMT", T_PUB },
  { "a named US zone is applied",
    "Tue, 1 Dec 2026 15:00:46 EST", T_PUB },
  { "seconds are optional",
    "Tue, 1 Dec 2026 20:00 +0000", T_PUB_MIN },
  { "leading whitespace from a CDATA text node",
    "\n   Tue, 01 Dec 2026 20:00:46 +0000", T_PUB },
  { "ISO with a fraction and Z",
    "2026-11-25T14:11:31.527Z", 1795615891 },
  { "ISO with a colon offset",
    "2026-11-24T21:27:30-05:00", 1795573650 },
  { "ISO with a bare offset",
    "2026-11-25T18:57:00-0800", 1795661820 },
  { "ISO date alone is midnight UTC",
    "2026-11-20", 1795132800 },
  { "ISO with no zone reads as UTC",
    "2026-11-20T10:00:00", 1795168800 },
  { "prose is no date",               "yesterday", 0 },
  { "empty is no date",               "", 0 },
  { "month 13 is no date",            "2026-13-01", 0 },
  { "an unknown month name is no date",
    "Tue, 1 Foo 2026 20:00:46 +0000", 0 },
  { "a year before 1990 is an artifact, not a date",
    "1970-01-01T00:00:00Z", 0 },
};

typedef struct
{
  const char *name;
  const char *html;
  const char *url;
  time_t      want;
} page_case_t;

static const page_case_t page_cases[] = {
  { "article:published_time",
    "<head><meta property=\"article:published_time\""
    " content=\"2026-12-01T20:00:46Z\"></head>",
    "https://a.com/x", T_PUB },
  { "content before property, single quotes",
    "<meta content='2026-12-01T20:00:46+00:00' property='og:published_time'/>",
    "https://a.com/x", T_PUB },
  { "the better-ranked tag wins whatever the order",
    "<meta name=\"date\" content=\"2020-01-01\">"
    "<meta property=\"article:published_time\" content=\"2026-12-01T20:00:46Z\">",
    "https://a.com/x", T_PUB },
  { "JSON-LD when no meta names a date",
    "<script type=\"application/ld+json\">{\"@type\":\"NewsArticle\","
    "\"datePublished\" : \"2026-12-01T20:00:46Z\"}</script>",
    "https://a.com/x", T_PUB },
  { "a longer attribute ending in name is not name",
    "<meta data-name=\"date\" content=\"2020-01-01\" name=\"description\">",
    "https://a.com/x", 0 },
  { "a name that merely contains date is not date",
    "<meta name=\"update\" content=\"2020-01-01\">",
    "https://a.com/x", 0 },
  { "the URL path, slashed",
    "<html>no dates here</html>",
    "https://www.usatoday.com/story/ent/2023/11/19/porn-star-ron", 1700352000 },
  { "the URL path, dashed",
    "",
    "https://www.usnews.com/news/world/articles/2025-03-20/military", 1742428800 },
  { "markup outranks the URL",
    "<meta property=\"article:published_time\" content=\"2026-12-01T20:00:46Z\">",
    "https://a.com/2023/11/19/x", T_PUB },
  { "a page and URL with no date",
    "<html><body>words</body></html>",
    "https://a.com/story/12345", 0 },
  { "a date days ahead of now is refused",
    "<meta property=\"article:published_time\" content=\"2027-06-01\">",
    "https://a.com/x", 0 },
  { "an unterminated tag ends the scan",
    "<meta property=\"article:published_time\" content=\"2026-12-01",
    "https://a.com/x", 0 },
};

typedef struct
{
  const char *name;
  time_t      published;
  uint32_t    max_age_days;
  bool        want;
} stale_case_t;

static const stale_case_t stale_cases[] = {
  { "an unknown date is never stale",       0,                     30, false },
  { "a limit of 0 admits everything",       T_NOW - 400 * 86400,    0, false },
  { "inside the limit",                     T_NOW - 29 * 86400,    30, false },
  { "past the limit",                       T_NOW - 31 * 86400,    30, true  },
};

int
main(void)
{
  for(size_t i = 0; i < sizeof(parse_cases) / sizeof(parse_cases[0]); i++)
    test_check_sz("parse", parse_cases[i].name,
        (size_t)parse_cases[i].want,
        (size_t)acq_date_parse(parse_cases[i].in));

  for(size_t i = 0; i < sizeof(page_cases) / sizeof(page_cases[0]); i++)
  {
    const page_case_t *c = &page_cases[i];

    test_check_sz("page", c->name, (size_t)c->want,
        (size_t)acq_page_published(c->html, strlen(c->html), c->url, T_NOW));
  }

  for(size_t i = 0; i < sizeof(stale_cases) / sizeof(stale_cases[0]); i++)
  {
    const stale_case_t *c = &stale_cases[i];

    test_check_bool("stale", c->name, c->want,
        acq_is_stale(c->published, T_NOW, c->max_age_days));
  }

  return(test_report(SUITE));
}
