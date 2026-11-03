// botmanager — MIT
// nylottery service plugin: the latest Powerball and Mega Millions draws from data.ny.gov
#define NYLOTTERY_INTERNAL
#include "nylottery.h"

#include "nylottery_cmd.h"

// ----------------------------------------------------------------------
// Row parsing — the trust boundary for data.ny.gov
// ----------------------------------------------------------------------

// Exactly `want` space-separated decimal balls, each in
// 1..NYLOTTERY_BALL_MAX. A sign, a stray character, one ball too many or
// too few, and the whole list is refused: a misread ball is a wrong
// number shown as a right one, and nobody can tell from the line.
static bool
nylottery_parse_balls(const char *s, uint8_t *out, size_t want)
{
  const char *p = s;
  size_t      n = 0;

  for(;;)
  {
    char          *end;
    unsigned long  v;

    while(*p == ' ')
      p++;

    if(*p == '\0')
      break;

    if(*p < '0' || *p > '9' || n == want)
      return(FAIL);

    v = strtoul(p, &end, 10);

    if(v < 1 || v > NYLOTTERY_BALL_MAX || (*end != ' ' && *end != '\0'))
      return(FAIL);

    out[n++] = (uint8_t)v;
    p        = end;
  }

  return(n == want ? SUCCESS : FAIL);
}

// Socrata's floating timestamp, "2026-11-02T00:00:00.000". Only the
// date is read; a round trip through timegm() refuses a day the
// calendar lacks and yields the weekday.
static bool
nylottery_parse_date(const char *s, nylottery_draw_t *d)
{
  unsigned  y;
  unsigned  m;
  unsigned  day;
  struct tm tm;
  struct tm chk;
  time_t    t;

  if(sscanf(s, "%4u-%2u-%2u", &y, &m, &day) != 3
      || y < 2000 || m < 1 || m > 12 || day < 1 || day > 31)
    return(FAIL);

  memset(&tm, 0, sizeof(tm));
  tm.tm_year = (int)y - 1900;
  tm.tm_mon  = (int)m - 1;
  tm.tm_mday = (int)day;
  tm.tm_hour = 12;

  t = timegm(&tm);

  if(gmtime_r(&t, &chk) == NULL || chk.tm_mday != (int)day
      || chk.tm_mon != (int)m - 1)
    return(FAIL);

  d->year  = (uint16_t)y;
  d->month = (uint8_t)m;
  d->day   = (uint8_t)day;
  d->wday  = (uint8_t)chk.tm_wday;
  return(SUCCESS);
}

// One line of play. `special_key` NULL means the game's own ball rides
// as the sixth number of `numbers_key`, which is how Powerball's dataset
// spells both the main draw and Double Play.
static bool
nylottery_parse_line(struct json_object *row, const char *numbers_key,
    const char *special_key, nylottery_line_t *line)
{
  char    buf[NYLOTTERY_FIELD_SZ];
  uint8_t balls[NYLOTTERY_WHITE_BALLS + 1];

  if(!json_get_str(row, numbers_key, buf, sizeof(buf)))
    return(FAIL);

  if(special_key == NULL)
  {
    if(nylottery_parse_balls(buf, balls, NYLOTTERY_WHITE_BALLS + 1)
        != SUCCESS)
      return(FAIL);

    memcpy(line->white, balls, NYLOTTERY_WHITE_BALLS);
    line->special = balls[NYLOTTERY_WHITE_BALLS];
    return(SUCCESS);
  }

  if(nylottery_parse_balls(buf, line->white, NYLOTTERY_WHITE_BALLS)
      != SUCCESS)
    return(FAIL);

  if(!json_get_str(row, special_key, buf, sizeof(buf)))
    return(FAIL);

  return(nylottery_parse_balls(buf, &line->special, 1));
}

// The one producer of a nylottery_draw_t. The date and the main line are
// the draw; without either the row is refused. The multiplier and
// Double Play are extras and are dropped rather than shown wrong — the
// multiplier column is legitimately empty for every Mega Millions draw
// since April 2025, and Double Play for every Powerball draw before 2021.
static bool
nylottery_parse_row(struct json_object *row, nylottery_game_t game,
    nylottery_draw_t *out)
{
  const nylottery_game_spec_t *spec = &nylottery_games[game];
  struct json_object          *mult;
  char                         buf[NYLOTTERY_FIELD_SZ];
  int32_t                      m;

  memset(out, 0, sizeof(*out));
  out->game = game;

  if(!json_object_is_type(row, json_type_object)
      || !json_get_str(row, "draw_date", buf, sizeof(buf))
      || nylottery_parse_date(buf, out) != SUCCESS
      || nylottery_parse_line(row, "winning_numbers", spec->special_key,
             &out->line) != SUCCESS)
    return(FAIL);

  // Socrata types Powerball's multiplier as a number and sends it as a
  // string; json-c's int coercion reads either, and garbage reads 0.
  if(json_object_object_get_ex(row, "multiplier", &mult))
  {
    m = json_object_get_int(mult);

    if(m >= 1 && m <= 10)
      out->multiplier = (uint8_t)m;
  }

  if(spec->double_play)
    out->has_double_play = nylottery_parse_line(row,
        "double_play_winning_numbers", NULL, &out->double_play) == SUCCESS;

  return(SUCCESS);
}

// ----------------------------------------------------------------------
// Curl completion
// ----------------------------------------------------------------------

// The newest row of a "$limit=1" query, or FAIL with the reason logged.
static bool
nylottery_read_draw(const curl_response_t *cresp, nylottery_game_t game,
    nylottery_draw_t *draw)
{
  const char         *name = nylottery_games[game].name;
  struct json_object *root;
  bool                rc   = FAIL;

  if(cresp->curl_code != 0 || cresp->status != 200)
  {
    clam(CLAM_WARN, NYLOTTERY_CTX, "%s fetch failed: http %ld (%s)", name,
        cresp->status, cresp->error != NULL ? cresp->error : "no error text");
    return(FAIL);
  }

  root = json_parse_buf(cresp->body, cresp->body_len, NYLOTTERY_CTX);

  if(root == NULL)
    return(FAIL);

  if(!json_object_is_type(root, json_type_array)
      || json_object_array_length(root) == 0)
    clam(CLAM_WARN, NYLOTTERY_CTX, "%s: no draw in the payload", name);

  else if(nylottery_parse_row(json_object_array_get_idx(root, 0), game,
               draw) != SUCCESS)
    clam(CLAM_WARN, NYLOTTERY_CTX, "%s: malformed draw row", name);

  else
    rc = SUCCESS;

  json_object_put(root);
  return(rc);
}

static void
nylottery_curl_done(const curl_response_t *cresp)
{
  nylottery_req_t  *r = (nylottery_req_t *)cresp->user_data;
  nylottery_draw_t  draw;
  bool              ok;

  ok = nylottery_read_draw(cresp, r->game, &draw) == SUCCESS;
  r->cb(r->game, ok ? &draw : NULL, r->user_data);
  mem_free(r);
}

// ----------------------------------------------------------------------
// Provider API
// ----------------------------------------------------------------------

const char *
nylottery_game_name(nylottery_game_t game)
{
  if((unsigned)game >= NYLOTTERY_GAME__COUNT)
    return("unknown game");

  return(nylottery_games[game].name);
}

async_rc_t
nylottery_latest_async(nylottery_game_t game, nylottery_done_cb_t cb,
    void *user_data)
{
  char             url[NYLOTTERY_URL_SZ];
  uint32_t         timeout;
  curl_request_t  *cr;
  nylottery_req_t *r;

  if(cb == NULL || (unsigned)game >= NYLOTTERY_GAME__COUNT)
    return(ASYNC_FAILED_UNDELIVERED);

  snprintf(url, sizeof(url), "%s/%s.json?$order=draw_date%%20DESC&$limit=1",
      kv_get_str(NYLOTTERY_KV_BASE_URL), nylottery_games[game].dataset);

  r = mem_alloc(NYLOTTERY_CTX, "request", sizeof(*r));
  r->cb        = cb;
  r->user_data = user_data;
  r->game      = game;

  cr = curl_request_create(CURL_METHOD_GET, url, nylottery_curl_done, r);

  if(cr == NULL)
  {
    mem_free(r);
    return(ASYNC_FAILED_UNDELIVERED);
  }

  timeout = (uint32_t)kv_get_uint(NYLOTTERY_KV_TIMEOUT);

  if(timeout > 0)
    curl_request_set_timeout(cr, timeout);

  curl_request_add_header(cr, "Accept: application/json");

  // A refused submit releases the request and fires nothing.
  if(curl_request_submit(cr) != SUCCESS)
  {
    mem_free(r);
    return(ASYNC_FAILED_UNDELIVERED);
  }

  clam(CLAM_DEBUG2, NYLOTTERY_CTX, "submitted %s",
      nylottery_games[game].name);
  return(ASYNC_AIRBORNE);
}

// ----------------------------------------------------------------------
// Plugin lifecycle
// ----------------------------------------------------------------------

// A plugin that cannot raise its own command surface is half-loaded,
// which is worse than absent.
static bool
nylottery_init(void)
{
  if(nylottery_cmd_register() != SUCCESS)
    return(FAIL);

  clam(CLAM_INFO, NYLOTTERY_CTX, "nylottery plugin initialized");
  return(SUCCESS);
}

static void
nylottery_deinit(void)
{
  nylottery_cmd_unregister();
  clam(CLAM_INFO, NYLOTTERY_CTX, "nylottery plugin deinitialized");
}

// The command half's upward bot_chat dependency rides on this
// descriptor. Sound only while nylottery is a dependency-graph leaf:
// nothing requires service_nylottery (PLUGIN.md §Layer Rules, Rule 1).
const plugin_desc_t bm_plugin_desc = {
  .api_version     = PLUGIN_API_VERSION,
  .name            = NYLOTTERY_CTX,
  .version         = "1.0",
  .type            = PLUGIN_SERVICE,
  .kind            = NYLOTTERY_CTX,
  .provides        = { { .name = "service_nylottery" } },
  .provides_count  = 1,
  .requires        = { { .name = "bot_chat" } },
  .requires_count  = 1,
  .kv_schema       = nylottery_kv_schema,
  .kv_schema_count = sizeof(nylottery_kv_schema)
                     / sizeof(nylottery_kv_schema[0]),
  .init            = nylottery_init,
  .deinit          = nylottery_deinit,
};
