// botmanager — MIT
// searxng command-surface plugin: a public search interface over the
// searxng service plugin. Exposes one top-level command per SearXNG
// category, each usable by anyone in channels or private messages:
//
//   !searxng / !search / !s   general web search
//   !news    / !n             news / current events
//   !image   / !i             image search
//   !video   / !v             video search
//   !music                    music / audio search
//
// Every command accepts an optional "-n <count>" prefix to request a
// specific number of results (clamped to plugin.searxng.max_results);
// with no -n the count comes from bot.<name>.searxng.results, and from
// plugin.searxng_cmd.results where that bot has not been given one.
// Results are formatted with category-appropriate metadata (image
// dimensions, video length, news publication date).
//
// !news alone — with no query — is the one exception to "a search needs
// words": it runs the standing plugin.searxng.news_query and prints
// plugin.searxng.news_headlines stories as bare headlines.
//
// Every link printed here is offered to the shortener first (su_shorten), so
// a result URL long enough to overrun the reply line arrives as a 31-byte
// redirect instead. That happens at THIS layer and not in the searxng service,
// because the same results also feed the acquisition engine, which files the
// URL as knowledge_chunks.source_url and cites it into the model's prompt — a
// corpus of opaque redirects would outlive whatever made them resolvable.
// A redirect hides where it leads, so a printed short link is tagged with
// the target's registrable domain: "<short> [bbc.co.uk]".
#define SEARXNG_CMD_INTERNAL
#include "searxng_cmd.h"

#include "bot.h"        // bot_inst_name, bot_kv_contributor_register
#include "kv.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <libpsl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ------------------------------------------------------------------ //
// How many results a bare search returns                              //
// ------------------------------------------------------------------ //
//
// Three tiers, narrowest first: an explicit -n, then this bot, then the
// plugin. One row is the operator's ruling — an IRC user asking a
// question expects an answer, not a page of them.
//
// The count lives here and not in the searxng service because it is a
// property of the CALL SITE: the service's other consumer is the
// acquisition engine, which sizes its own traffic per topic, and a
// number held down there reached across the boundary to overrule it.

// The bare per-bot suffix. Spelled once; the accessors compose the key.
#define SEARXNG_BKV_RESULTS  "searxng.results"

static const plugin_kv_entry_t searxng_cmd_kv_schema[] = {
  { "plugin.searxng_cmd.results", KV_UINT32, "1",
    "Results a bare search returns, for bots that set no count of their own" },
};

// Stable per-plugin address; register and unregister match on it.
static const char searxng_cmd_kv_cookie;

// Fires once per bot, and again for every existing bot when this plugin
// reloads, so the key re-attaches itself. Self-contained by contract
// (include/bot.h): kv_register and nothing that retakes the bot lock.
static void
searxng_cmd_kv_bot_cb(const char *botname, void *user)
{
  char key[KV_KEY_SZ];

  (void)user;

  snprintf(key, sizeof(key), "bot.%s." SEARXNG_BKV_RESULTS, botname);
  kv_register(key, KV_UINT32, "0", NULL, NULL,
      "Results a bare search returns for this bot (0 inherits the plugin tier)");
}

// Forward declarations for cmd_register binding.
static void searxng_cmd_general(const cmd_ctx_t *ctx);
static void searxng_cmd_images (const cmd_ctx_t *ctx);
static void searxng_cmd_news   (const cmd_ctx_t *ctx);
static void searxng_cmd_videos (const cmd_ctx_t *ctx);
static void searxng_cmd_music  (const cmd_ctx_t *ctx);

// Every link one page can print. Slot i is result i's own link; slot
// SXNG_MAX_RESULTS + i is the direct image a verbose !image prints beneath it,
// which is a different URL and earns its own short form.
//
// Sized from the same constant that bounds the service's own results array, so
// no count coming back from it can overrun this one and there is nothing to
// range-check at the top of the loop.
#define SXNG_CMD_LINKS_MAX      (SXNG_MAX_RESULTS * 2)

// Per-line body cap for %.*s slots. Sized to leave room for the
// widest leading label we emit ("   img: ", 8 bytes) plus the
// terminating NUL — safe for the bare "   " indent used by the URL
// and snippet lines as well.
#define SXNG_CMD_LINE_BODY      ((int)(SEARXNG_CMD_REPLY_SZ - 16))

// Headline-mode line budget: the link gets half the reply buffer, the
// headline the rest less the " — " joiner and the NUL, so the two
// precisions provably fit together. Both halves are far wider than an
// IRC line survives anyway.
#define SXNG_CMD_HEADLINE_TAIL  ((int)(SEARXNG_CMD_REPLY_SZ / 2))
#define SXNG_CMD_HEADLINE_HEAD  \
    ((int)(SEARXNG_CMD_REPLY_SZ - SXNG_CMD_HEADLINE_TAIL - 4))

// Append a single result row's category-specific extras as separate
// reply lines. Skips empty fields silently.
//
// Every field is printed through a precision taken from its own declaration,
// because `extras` is a UNION: the object size the compiler can prove for
// `music.author` is the whole union — 2048 bytes, the size of `image.src` —
// not the 128 that member actually holds. A bare %s there is an unbounded read
// as far as the type system is concerned, and -Wformat-truncation says so. `img_link` is the form the direct
// image is printed in — short if it was minted, the original if not — and is
// meaningful only for an image result.
static void
searxng_cmd_emit_extras(cmd_ctx_t *ctx, const sxng_result_t *rr,
    const char *img_link)
{
  char line[SEARXNG_CMD_REPLY_SZ];

  switch(rr->category)
  {
    case SXNG_CAT_IMAGES:
      if(rr->extras.image.src[0] != '\0')
      {
        snprintf(line, sizeof(line), "   img: %.*s",
            SXNG_CMD_LINE_BODY, img_link);
        cmd_reply(ctx, line);
      }

      if(rr->extras.image.resolution[0] != '\0')
      {
        snprintf(line, sizeof(line), "   resolution: %s",
            rr->extras.image.resolution);
        cmd_reply(ctx, line);
      }
      break;

    case SXNG_CAT_NEWS:
      if(rr->extras.news.published[0] != '\0'
          || rr->extras.news.source[0] != '\0')
      {
        snprintf(line, sizeof(line), "   %.*s%s%.*s",
            (int)sizeof(rr->extras.news.source) - 1,
            rr->extras.news.source[0]    != '\0'
                ? rr->extras.news.source : "",
            (rr->extras.news.source[0]    != '\0'
              && rr->extras.news.published[0] != '\0')
                ? " — " : "",
            (int)sizeof(rr->extras.news.published) - 1,
            rr->extras.news.published[0] != '\0'
                ? rr->extras.news.published : "");
        cmd_reply(ctx, line);
      }
      break;

    case SXNG_CAT_VIDEOS:
      if(rr->extras.video.author[0] != '\0'
          || rr->extras.video.length[0] != '\0'
          || rr->extras.video.published[0] != '\0')
      {
        snprintf(line, sizeof(line), "   %.*s%s%.*s%s%.*s",
            (int)sizeof(rr->extras.video.author) - 1,
            rr->extras.video.author[0]    != '\0'
                ? rr->extras.video.author : "",
            (rr->extras.video.author[0] != '\0'
              && rr->extras.video.length[0] != '\0')
                ? " · " : "",
            (int)sizeof(rr->extras.video.length) - 1,
            rr->extras.video.length[0]    != '\0'
                ? rr->extras.video.length : "",
            (rr->extras.video.length[0] != '\0'
              && rr->extras.video.published[0] != '\0')
                ? " · " : "",
            (int)sizeof(rr->extras.video.published) - 1,
            rr->extras.video.published[0] != '\0'
                ? rr->extras.video.published : "");
        cmd_reply(ctx, line);
      }
      break;

    case SXNG_CAT_MUSIC:
      if(rr->extras.music.author[0] != '\0'
          || rr->extras.music.published[0] != '\0')
      {
        snprintf(line, sizeof(line), "   %.*s%s%.*s",
            (int)sizeof(rr->extras.music.author) - 1,
            rr->extras.music.author[0]    != '\0'
                ? rr->extras.music.author : "",
            (rr->extras.music.author[0] != '\0'
              && rr->extras.music.published[0] != '\0')
                ? " — " : "",
            (int)sizeof(rr->extras.music.published) - 1,
            rr->extras.music.published[0] != '\0'
                ? rr->extras.music.published : "");
        cmd_reply(ctx, line);
      }
      break;

    case SXNG_CAT_GENERAL:
    case SXNG_CAT__COUNT:
      break;
  }
}

// The link this result is rendered as. Every mode prints the page URL but
// one: a concise !image prints the direct image, because SearXNG's `url`
// for an image result is the page hosting it rather than the picture.
static const char *
searxng_cmd_result_link(const searxng_cmd_req_t *r, const sxng_result_t *rr)
{
  if(!r->verbose && rr->category == SXNG_CAT_IMAGES
      && rr->extras.image.src[0] != '\0')
    return(rr->extras.image.src);

  return(rr->url);
}

// The site a link leads to, as the registrable domain a reader recognises —
// "bbc.co.uk", not "news.bbc.co.uk". The public suffix list decides where that
// boundary falls, because no rule about dots can (foo.github.io is its own
// site). An IP literal is kept whole, since the list would cut 1.2.3.4 to
// "3.4", and so is a host the list cannot place. False when the host cannot
// be read whole: half a domain is worse than none.
static bool
searxng_cmd_domain_of(const char *url, char *out, size_t cap)
{
  const char     *p = strstr(url, "://");
  const char     *end;
  const char     *stop;
  const char     *reg;
  char            host[SXNG_CMD_HOST_SZ];
  size_t          n;
  struct in_addr  v4;

  if(p == NULL)
    return(false);

  p  += 3;
  end = p + strcspn(p, "/?#");

  // Userinfo ends at the LAST '@' of the authority.
  for(const char *q = p; q < end; q++)
    if(*q == '@')
      p = q + 1;

  if(*p == '[')                                    // IPv6 literal, kept whole
  {
    if((stop = memchr(p, ']', (size_t)(end - p))) == NULL)
      return(false);

    stop++;
  }

  else if((stop = memchr(p, ':', (size_t)(end - p))) == NULL)
    stop = end;                                    // no port

  n = (size_t)(stop - p);

  if(n > 0 && p[n - 1] == '.')                     // FQDN root dot
    n--;

  if(n == 0 || n >= sizeof(host))
    return(false);

  for(size_t i = 0; i < n; i++)
    host[i] = (char)tolower((unsigned char)p[i]);

  host[n] = '\0';

  reg = NULL;

  if(host[0] != '[' && inet_pton(AF_INET, host, &v4) != 1)
    reg = psl_registrable_domain(psl_builtin(), host);

  return(strlcpy(out, reg != NULL ? reg : host, cap) < cap);
}

// The form a link is printed in. su_shorten leaves a slot empty for anything
// it declined or could not mint, and that is not an error: shortening is
// decoration, so the original is simply printed instead. A short link hides
// where it goes, so it carries the target's domain in brackets — an original
// already shows its own. The result is `shown` or `original`; `shown` is
// overwritten by the next call.
static const char *
searxng_cmd_printed(char *shown, size_t cap, const char *original,
    const char *shortlink)
{
  char domain[SXNG_CMD_HOST_SZ];

  if(shortlink[0] == '\0')
    return(original);

  if(!searxng_cmd_domain_of(original, domain, sizeof(domain)))
    return(shortlink);

  // Precisions from the declarations: the slot is a row of a 2-D array the
  // compiler sizes as the whole array once this is inlined.
  snprintf(shown, cap, "%.*s [%.*s]", SU_SHORT_URL_SZ - 1, shortlink,
      SXNG_CMD_HOST_SZ - 1, domain);
  return(shown);
}

// Offer a URL we just printed to whoever grabs titles (today: urlgrabber),
// as a single log line. The contract — context, payload shape, and why a
// clam event rather than a call — is documented in CLAM.md and in
// plugins/feature/urlgrabber/urlgrabber.h; the short version is that the
// layer rule forbids an extension from depending on a feature, and an
// offer is a candidate rather than an order: the far side still applies
// its own opt-in, media and private-host filters.
static void
searxng_cmd_offer_url(const cmd_ctx_t *ctx, const char *url)
{
  const char *bot;
  char        payload[CLAM_MSG_SZ];

  // A search answered in private has no room to annotate. The offer is
  // made from the async completion, so the instance is named rather
  // than dereferenced — msg->inst expired with the dispatching turn
  // (method.h §method_msg_t).
  if(ctx->bot == NULL || ctx->msg == NULL || ctx->msg->channel[0] == '\0'
      || ctx->msg->inst_name[0] == '\0')
    return;

  bot = bot_inst_name(ctx->bot);

  if(bot == NULL)
    return;

  // clam truncates at CLAM_MSG_SZ without saying so, and half a URL is
  // worse than no URL — decline to offer one that would not survive.
  if(snprintf(payload, sizeof(payload), "%s %s %s %s",
      bot, ctx->msg->inst_name, ctx->msg->channel, url) >= (int)sizeof(payload))
    return;

  clam(CLAM_INFO, "url_offer", "%s", payload);
}

// Async completion: format and free the per-request closure.
static void
searxng_cmd_done(const sxng_response_t *resp)
{
  searxng_cmd_req_t *r = (searxng_cmd_req_t *)resp->user_data;
  cmd_ctx_t          ctx = r->ctx;
  char               line[SEARXNG_CMD_REPLY_SZ];
  const char        *link[SXNG_CMD_LINKS_MAX];
  char               shortlink[SXNG_CMD_LINKS_MAX][SU_SHORT_URL_SZ];
  char               shown[SXNG_CMD_SHOWN_SZ];

  ctx.msg = &r->msg;

  if(!resp->ok)
  {
    snprintf(line, sizeof(line), "searxng error: %s",
        resp->error != NULL ? resp->error : "unknown");
    cmd_reply(&ctx, line);
    mem_free(r);
    return;
  }

  if(resp->n_results == 0)
  {
    snprintf(line, sizeof(line), "searxng %s: no results",
        sxng_category_name(resp->category));
    cmd_reply(&ctx, line);
    mem_free(r);
    return;
  }

  // Collect every link the page will print, then mint them all before a single
  // line goes out: a reply that showed the first result long before the last
  // would be worse than the wait, and the mint is a LAN round trip per link.
  for(size_t i = 0; i < resp->n_results; i++)
  {
    const sxng_result_t *rr = &resp->results[i];

    link[i] = searxng_cmd_result_link(r, rr);

    // The direct image is a second URL, and only a verbose !image prints it.
    link[SXNG_MAX_RESULTS + i] =
        (r->verbose && rr->category == SXNG_CAT_IMAGES
            && rr->extras.image.src[0] != '\0')
                ? rr->extras.image.src : NULL;
  }

  for(size_t i = resp->n_results; i < SXNG_MAX_RESULTS; i++)
    link[i] = link[SXNG_MAX_RESULTS + i] = NULL;

  su_shorten(link, SXNG_CMD_LINKS_MAX, shortlink);

  for(size_t i = 0; i < resp->n_results; i++)
  {
    const sxng_result_t *rr = &resp->results[i];

    // Headline mode (a bare !news): one line per story — the headline,
    // then the article link last so a client renders it clickable. The
    // two precisions are sized to fit one reply buffer between them, so
    // a long headline can never crowd the link off the end. "-v" opts
    // back into the full verbose rendering below.
    if(r->headlines && !r->verbose)
    {
      snprintf(line, sizeof(line), "%.*s — %.*s",
          SXNG_CMD_HEADLINE_HEAD,
          rr->title[0] != '\0' ? rr->title : "(untitled)",
          SXNG_CMD_HEADLINE_TAIL,
          searxng_cmd_printed(shown, sizeof(shown), link[i], shortlink[i]));
      cmd_reply(&ctx, line);
      continue;
    }

    // Default (concise) mode: just the URL, one per line. For image
    // results the SearXNG `url` field is the web page hosting the image,
    // not the image itself — prefer the direct `img_src` link so !image
    // returns something viewable. Fall back to the page URL if a result
    // carries no img_src.
    if(!r->verbose)
    {
      snprintf(line, sizeof(line), "%.*s", SXNG_CMD_LINE_BODY,
          searxng_cmd_printed(shown, sizeof(shown), link[i], shortlink[i]));
      cmd_reply(&ctx, line);
      continue;
    }

    // Verbose mode: numbered title, URL, snippet, category extras.
    snprintf(line, sizeof(line), "%zu. %s", i + 1,
        rr->title[0] != '\0' ? rr->title : "(untitled)");
    cmd_reply(&ctx, line);

    snprintf(line, sizeof(line), "   %.*s",
        SXNG_CMD_LINE_BODY,
        searxng_cmd_printed(shown, sizeof(shown), link[i], shortlink[i]));
    cmd_reply(&ctx, line);

    if(rr->snippet[0] != '\0')
    {
      snprintf(line, sizeof(line), "   %.*s",
          SXNG_CMD_LINE_BODY, rr->snippet);
      cmd_reply(&ctx, line);
    }

    searxng_cmd_emit_extras(&ctx, rr,
        searxng_cmd_printed(shown, sizeof(shown), rr->extras.image.src,
            shortlink[SXNG_MAX_RESULTS + i]));
  }

  // A lone result is the one case worth a fetched title: the room is
  // looking at a single link and nothing else. Two or more and a title per
  // line would bury the results it set out to annotate, so a multi-result
  // search offers nothing at all.
  if(resp->n_results == 1)
    searxng_cmd_offer_url(&ctx, searxng_cmd_result_link(r, &resp->results[0]));

  mem_free(r);
}

// Append one whitespace-separated token to the query buffer, inserting a
// single space before every token but the first. Silently drops tokens
// that would overflow the buffer — a truncated query is preferable to a
// clobbered stack.
static void
searxng_cmd_query_append(char *query, size_t cap, size_t *len,
    const char *tok)
{
  int wrote;

  if(*len >= cap)
    return;

  wrote = snprintf(query + *len, cap - *len, "%s%s",
      *len > 0 ? " " : "", tok);

  if(wrote > 0)
    *len += (size_t)wrote < cap - *len ? (size_t)wrote : cap - *len - 1;
}

// Parse the optional leading flags out of a raw argument string, writing
// the residual query (flags removed) into `query`. Two flags are
// recognised, each consumed on its first occurrence anywhere in the token
// stream:
//   -n <count>  request a specific result count -> *count, *have_count
//   -v          verbose display                 -> *verbose
// A "-n" whose successor is not a base-10 number is treated as two
// ordinary query words, so a literal search for "-n foo" still works.
static void
searxng_cmd_parse_flags(const char *args, char *query, size_t cap,
    uint32_t *count, bool *have_count, bool *verbose)
{
  char   scratch[METHOD_TEXT_SZ];
  char  *save;
  size_t qlen;

  snprintf(scratch, sizeof(scratch), "%s", args);
  query[0]    = '\0';
  qlen        = 0;
  *have_count = false;
  *verbose    = false;

  for(char *tok = strtok_r(scratch, " \t", &save); tok != NULL;
      tok = strtok_r(NULL, " \t", &save))
  {
    if(!*verbose && strcmp(tok, "-v") == 0)
    {
      *verbose = true;
      continue;
    }

    if(!*have_count && strcmp(tok, "-n") == 0)
    {
      char *num = strtok_r(NULL, " \t", &save);
      char *end;
      unsigned long v;

      if(num == NULL)
        continue;                   // trailing "-n" with no value: drop

      v = strtoul(num, &end, 10);

      if(end != num && *end == '\0')
      {
        *count      = (uint32_t)v;
        *have_count = true;
        continue;
      }

      // Not a number — keep both tokens as literal query words.
      searxng_cmd_query_append(query, cap, &qlen, tok);
      searxng_cmd_query_append(query, cap, &qlen, num);
      continue;
    }

    searxng_cmd_query_append(query, cap, &qlen, tok);
  }
}

// Submit one search at the given category. Parses the optional -n flag,
// resolves the requested result count against the bot and plugin tiers,
// and owns the per-call closure allocation; on submit failure the closure
// is freed in-line and an error reply is emitted. The async path always
// frees on its own.
static void
searxng_cmd_dispatch(const cmd_ctx_t *ctx, sxng_category_t category)
{
  searxng_cmd_req_t *r;
  char               query[METHOD_TEXT_SZ];
  uint32_t           n_wanted;
  bool               have_n;
  bool               verbose;
  bool               headlines;

  query[0]  = '\0';
  n_wanted  = 0;
  have_n    = false;
  verbose   = false;
  headlines = false;

  if(ctx->args != NULL && ctx->args[0] != '\0')
    searxng_cmd_parse_flags(ctx->args, query, sizeof(query),
        &n_wanted, &have_n, &verbose);

  // A word-less !news is not a usage error — it is headline mode, which
  // stands in the configured standing query and a headline-sized count.
  // Every other category still needs something to search for.
  if(query[0] == '\0')
  {
    const char *standing;

    if(category != SXNG_CAT_NEWS)
    {
      cmd_reply(ctx, "Usage: [-v] [-n <count>] <query>");
      return;
    }

    standing = kv_get_str("plugin.searxng.news_query");

    if(standing == NULL || standing[0] == '\0')
    {
      cmd_reply(ctx, "news: plugin.searxng.news_query is not set");
      return;
    }

    headlines = true;
    snprintf(query, sizeof(query), "%s", standing);

    if(!have_n || n_wanted == 0)
    {
      n_wanted = (uint32_t)kv_get_uint("plugin.searxng.news_headlines");
      have_n   = n_wanted > 0;
    }
  }

  // No -n (or "-n 0") falls through the tiers: this bot first, the plugin
  // behind it. A session with no bot — botmanctl, cmd_dispatch_as — reads
  // 0 for the bot tier by contract and lands on the plugin one. The
  // service honours whatever comes out of here, up to max_results.
  if(!have_n || n_wanted == 0)
  {
    const char *bot_name = (ctx->bot != NULL) ? bot_inst_name(ctx->bot) : NULL;

    n_wanted = (uint32_t)kv_get_bot_uint(bot_name, SEARXNG_BKV_RESULTS);

    if(n_wanted == 0)
      n_wanted = (uint32_t)kv_get_uint_or_default("plugin.searxng_cmd.results");
  }

  r = mem_alloc(SEARXNG_CMD_CTX, "req", sizeof(*r));
  memset(r, 0, sizeof(*r));
  r->ctx       = *ctx;
  r->category  = category;
  r->verbose   = verbose;
  r->headlines = headlines;

  if(ctx->msg != NULL)
    r->msg = *ctx->msg;

  r->ctx.msg      = &r->msg;
  r->ctx.args     = NULL;
  r->ctx.username = NULL;
  r->ctx.parsed   = NULL;
  r->ctx.data     = NULL;

  if(sxng_search(query, category, n_wanted, searxng_cmd_done, r) != SUCCESS)
  {
    cmd_reply(ctx, "searxng: failed to submit query "
        "(check plugin.searxng.endpoint)");
    mem_free(r);
  }
}

// Command callbacks. Each top-level command binds to one category; the
// namesake "searxng" and its "search"/"s" aliases all perform a general
// web search.

static void searxng_cmd_general(const cmd_ctx_t *ctx)
{ searxng_cmd_dispatch(ctx, SXNG_CAT_GENERAL); }

static void searxng_cmd_images(const cmd_ctx_t *ctx)
{ searxng_cmd_dispatch(ctx, SXNG_CAT_IMAGES); }

static void searxng_cmd_news(const cmd_ctx_t *ctx)
{ searxng_cmd_dispatch(ctx, SXNG_CAT_NEWS); }

static void searxng_cmd_videos(const cmd_ctx_t *ctx)
{ searxng_cmd_dispatch(ctx, SXNG_CAT_VIDEOS); }

static void searxng_cmd_music(const cmd_ctx_t *ctx)
{ searxng_cmd_dispatch(ctx, SXNG_CAT_MUSIC); }

// Plugin lifecycle

// One public, top-level search command. `abbrev` may be NULL for the
// namesake and the aliasless "music" command. All entries share the same
// permission profile: the "everyone" group at level 0, usable in both
// channels and private messages (CMD_SCOPE_ANY).
typedef struct
{
  const char *name;
  const char *abbrev;
  const char *usage;
  const char *desc;
  cmd_cb_t    cb;
} searxng_cmd_entry_t;

static const searxng_cmd_entry_t searxng_cmd_table[] = {
  { SEARXNG_CMD_CTX, NULL, "searxng [-v] [-n <count>] <query>",
    "Web search via SearXNG", searxng_cmd_general },
  { "search", "s", "search [-v] [-n <count>] <query>",
    "Web search via SearXNG", searxng_cmd_general },
  { "news", "n", "news [-v] [-n <count>] [query]",
    "News search via SearXNG; no query prints the headlines",
    searxng_cmd_news },
  { "image", "i", "image [-v] [-n <count>] <query>",
    "Image search via SearXNG", searxng_cmd_images },
  { "video", "v", "video [-v] [-n <count>] <query>",
    "Video search via SearXNG", searxng_cmd_videos },
  { "music", NULL, "music [-v] [-n <count>] <query>",
    "Music / audio search via SearXNG", searxng_cmd_music },
};

#define SEARXNG_CMD_TABLE_N \
    (sizeof(searxng_cmd_table) / sizeof(searxng_cmd_table[0]))

static const char searxng_cmd_help[] =
    "Search the web through the bot's SearXNG search engine and print\n"
    "the result links.\n"
    "\n"
    "  search <query>   web search (also: s, searxng)\n"
    "  news [query]     news and current events (also: n)\n"
    "  image <query>    image search (also: i)\n"
    "  video <query>    video search (also: v)\n"
    "  music <query>    music and audio search\n"
    "  -n <count>       how many results to print\n"
    "  -v               verbose: numbered title, link, snippet and details\n"
    "\n"
    "The flags may appear anywhere in the line. Without -v each result is\n"
    "one link per line; long links are shortened and show their site in\n"
    "brackets. An image search links the picture itself.\n"
    "\n"
    "Without -n the count comes from bot.<name>.searxng.results, or from\n"
    "plugin.searxng_cmd.results (1) for a bot that has none; -n is capped\n"
    "at plugin.searxng.max_results.\n"
    "\n"
    "news with no query prints the current headlines, one story and link\n"
    "per line, from the standing search in plugin.searxng.news_query\n"
    "(plugin.searxng.news_headlines of them). -n and -v still apply.\n"
    "\n"
    "Examples:\n"
    "  s dua lipa\n"
    "  news\n"
    "  n -n 5 ai legislation\n"
    "  i -v aurora borealis\n"
    "  music aphex twin selected ambient";

static void
searxng_cmd_unregister_all(void)
{
  // Every entry registers at root (parent_path NULL), so the entry name
  // is also its unregister path.
  for(size_t i = 0; i < SEARXNG_CMD_TABLE_N; i++)
    cmd_unregister_path(searxng_cmd_table[i].name);
}

static bool
searxng_cmd_init(void)
{
  for(size_t i = 0; i < SEARXNG_CMD_TABLE_N; i++)
  {
    const searxng_cmd_entry_t *e = &searxng_cmd_table[i];
    const cmd_decl_t decl = {
      .module      = SEARXNG_CMD_CTX,
      .name        = e->name,
      .usage       = e->usage,
      .description = e->desc,
      .help_long   = searxng_cmd_help,
      .group       = NAMESPACE_GROUP_EVERYONE,
      .scope       = CMD_SCOPE_ANY,
      .methods     = METHOD_T_ANY,
      .cb          = e->cb,
      .abbrev      = e->abbrev,
    };

    if(cmd_register(&decl) != SUCCESS)
    {
      searxng_cmd_unregister_all();
      return(FAIL);
    }
  }

  bot_kv_contributor_register(searxng_cmd_kv_bot_cb, NULL,
      (void *)&searxng_cmd_kv_cookie);

  clam(CLAM_INFO, SEARXNG_CMD_CTX,
      "searxng command plugin initialized");
  return(SUCCESS);
}

static void
searxng_cmd_deinit(void)
{
  bot_kv_contributor_unregister((void *)&searxng_cmd_kv_cookie);
  searxng_cmd_unregister_all();
  clam(CLAM_INFO, SEARXNG_CMD_CTX,
      "searxng command plugin deinitialized");
}

const plugin_desc_t bm_plugin_desc = {
  .api_version     = PLUGIN_API_VERSION,
  .name            = "searxng_cmd",
  .version         = "1.0",
  .type            = PLUGIN_MISC,
  .kind            = "searxng_cmd",
  .provides        = { { .name = "cmd_searxng" } },
  .provides_count  = 1,
  .requires        = {
    { .name = "bot_chat" },
    { .name = "service_searxng" },
    { .name = "service_shorturl" },
  },
  .requires_count  = 3,
  .kv_schema       = searxng_cmd_kv_schema,
  .kv_schema_count = sizeof(searxng_cmd_kv_schema)
                     / sizeof(searxng_cmd_kv_schema[0]),
  .init            = searxng_cmd_init,
  .start           = NULL,
  .stop            = NULL,
  .deinit          = searxng_cmd_deinit,
  .ext             = NULL,
};
