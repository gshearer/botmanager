// botmanager — MIT
// The link reader: open the page a person linked when they addressed the
// bot, and answer with what it says — or with why it would not open.

#define CHATBOT_INTERNAL
#include "link.h"

#include "identity.h"

#include "alloc.h"
#include "clam.h"
#include "curl.h"
#include "inference.h"
#include "kv.h"
#include "util.h"

#include <curl/curl.h>    // CURLE_* — what a failed transfer was
#include <ctype.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define LINK_CTX "linkread"

// Pages one bot may have on the wire at once. A person who pastes three
// links in a row is answered three times; a fourth is told it was one
// too many rather than queued behind the others.
#define LINK_MAX_INFLIGHT 3

// The turn, carried across the fetch. Everything chatbot_reply_submit
// will need to rebuild the line the person said — the method by NAME,
// since the fetch can outlast a reload of it (method.h §method_msg_t).
typedef struct
{
  // First, and linked at allocation: a bot teardown disowns this record
  // and cancels its transfer (hold.h).
  chatbot_hold_t   hold;

  chatbot_state_t *st;

  char             method_name     [METHOD_NAME_SZ];
  char             sender          [METHOD_SENDER_SZ];
  char             sender_metadata [METHOD_META_SZ];
  char             channel         [METHOD_CHANNEL_SZ];
  chat_identity_t  who;
  char             text            [METHOD_TEXT_SZ];
  bool             is_action;

  uint32_t         max_chars;       // behavior.link_read.max_chars, at the gate
  chatbot_link_t  *link;            // the answer being built; handed on
} link_ctx_t;

void
chatbot_link_free(chatbot_link_t *link)
{
  if(link == NULL)
    return;

  if(link->text != NULL)
    mem_free(link->text);

  mem_free(link);
}

// ----------------------------------------------------------------------
// Finding the link
// ----------------------------------------------------------------------

// The first http(s) URL in `text`, as a person would read it out of a
// sentence: up to the first space, less the punctuation that closes the
// sentence around it. A ')' is kept when the URL opened one —
// Wikipedia's /wiki/Mercury_(planet) — and dropped when the sentence
// did. False when there is none, or it is an image (vision's).
static bool
link_find_url(const char *text, char *out, size_t out_cap)
{
  const char *start = NULL;
  char        image[CHATBOT_LINK_URL_SZ];
  size_t      n = 0;
  int         depth = 0;

  for(const char *p = text; *p != '\0'; p++)
    if(strncasecmp(p, "http://", 7) == 0 || strncasecmp(p, "https://", 8) == 0)
    {
      start = p;
      break;
    }

  if(start == NULL)
    return(false);

  while(start[n] != '\0' && (unsigned char)start[n] > 0x20 && n + 1 < out_cap)
  {
    out[n] = start[n];
    n++;
  }

  out[n] = '\0';

  // A cut URL is a different URL; opening it would read the wrong page.
  if((unsigned char)start[n] > 0x20)
    return(false);

  for(size_t i = 0; i < n; i++)
    depth += out[i] == '(' ? 1 : out[i] == ')' ? -1 : 0;

  while(n > 0)
  {
    char c = out[n - 1];

    if(c == ')' && depth < 0)
      depth++;

    else if(strchr(".,;:!?'\"]}>", c) == NULL)
      break;

    out[--n] = '\0';
  }

  // "https://" and nothing after it is not a page.
  if(strstr(out, "://")[3] == '\0')
    return(false);

  return(!util_find_image_url(out, image, sizeof(image)));
}

// ----------------------------------------------------------------------
// What happened, in words
// ----------------------------------------------------------------------

// Every sentence below completes "you tried to open it but couldn't:"
// in [[link-failed]], and is all the model learns about the attempt. It
// says what a person at a browser would have seen, never the machinery.
static void
link_why_transport(const curl_response_t *resp, char *out, size_t cap)
{
  if(resp->refused_address)            // curl_request_set_public_only
  {
    snprintf(out, cap, "the address leads into a private network, which"
        " you are not allowed to open");
    return;
  }

  switch(resp->curl_code)
  {
    case CURLE_COULDNT_RESOLVE_HOST:
      snprintf(out, cap, "no site by that name exists");
      break;

    case CURLE_OPERATION_TIMEDOUT:
      snprintf(out, cap, "the site took too long to answer");
      break;

    case CURLE_TOO_MANY_REDIRECTS:
      snprintf(out, cap, "the site kept redirecting you in circles");
      break;

    case CURLE_WRITE_ERROR:             // core.curl.max_response_sz
      snprintf(out, cap, "the page is too big to download");
      break;

    case CURLE_PEER_FAILED_VERIFICATION:
      snprintf(out, cap, "the site's security certificate did not check"
          " out");
      break;

    // A fingerprinting WAF refuses with a reset before any status line
    // (urlgrabber's AGENTS.md has the measurement), so this is how most
    // bot walls that are not a captcha look from here.
    case CURLE_HTTP2:
    case CURLE_HTTP2_STREAM:
    case CURLE_RECV_ERROR:
    case CURLE_GOT_NOTHING:
      snprintf(out, cap, "the site hung up on you — usually how a site"
          " turns away anything it takes for a bot");
      break;

    default:
      snprintf(out, cap, "the connection failed (%s)",
          resp->error != NULL ? resp->error : "no detail");
      break;
  }
}

static void
link_why_status(long status, char *out, size_t cap)
{
  if(status == 401 || status == 403 || status == 451)
    snprintf(out, cap, "the site refused to let you in (HTTP %ld)", status);

  else if(status == 429)
    snprintf(out, cap, "the site said you were asking too often (HTTP 429)");

  else if(status == 404 || status == 410)
    snprintf(out, cap, "there is no such page (HTTP %ld)", status);

  else if(status >= 500)
    snprintf(out, cap, "the site is having trouble (HTTP %ld)", status);

  else
    snprintf(out, cap, "the site answered HTTP %ld instead of the page",
        status);
}

// Only markup and plain text are worth reading. An absent Content-Type
// gets the benefit of the doubt, as knowledge ingest's does.
static bool
link_content_is_text(const char *ct)
{
  char lower[128];

  if(ct == NULL || ct[0] == '\0')
    return(true);

  strlcpy(lower, ct, sizeof(lower));

  for(char *p = lower; *p != '\0'; p++)
    *p = (char)tolower((unsigned char)*p);

  return(strncmp(lower, "text/", 5) == 0
      || strstr(lower, "html") != NULL
      || strstr(lower, "xml")  != NULL);
}

// Read the body into the answer, or say why it cannot be read.
static void
link_read_body(link_ctx_t *ctx, const curl_response_t *resp)
{
  chatbot_link_t *link = ctx->link;
  acquire_page_t  page;
  char           *text;
  char            ct[64];

  // A captcha arrives as a 200 (reddit) as often as a 403 (Cloudflare),
  // so the body is asked before the status is.
  if(resp->body != NULL && resp->body_len > 0
      && link_content_is_text(resp->content_type))
  {
    text = mem_alloc(LINK_CTX, "text", (size_t)ctx->max_chars + 1);

    if(acquire_page_extract(resp->body, resp->body_len, &page, text,
          (size_t)ctx->max_chars + 1) == ACQUIRE_PAGE_CHALLENGE)
    {
      mem_free(text);
      snprintf(link->failure, sizeof(link->failure),
          "the site put up a %s bot check (a captcha) instead of the page",
          page.challenger);
      return;
    }

    if(resp->status < 200 || resp->status > 299)
    {
      mem_free(text);
      link_why_status(resp->status, link->failure, sizeof(link->failure));
      return;
    }

    if(page.verdict == ACQUIRE_PAGE_EMPTY)
    {
      mem_free(text);
      snprintf(link->failure, sizeof(link->failure),
          "the page shows nothing without running its scripts, which you"
          " can't do");
      return;
    }

    strlcpy(link->title,       page.title,       sizeof(link->title));
    strlcpy(link->description, page.description, sizeof(link->description));

    if(page.text_len == 0)
    {
      mem_free(text);
      return;
    }

    // Cut where the budget did, then back to a word: the model is told
    // the text stops here, and half a word reads as the page's typo.
    link->truncated = page.text_len >= ctx->max_chars;

    if(link->truncated)
    {
      char *sp = strrchr(text, ' ');

      if(sp != NULL)
        *sp = '\0';
    }

    link->text = text;
    return;
  }

  if(resp->status < 200 || resp->status > 299)
  {
    link_why_status(resp->status, link->failure, sizeof(link->failure));
    return;
  }

  if(resp->body == NULL || resp->body_len == 0)
  {
    snprintf(link->failure, sizeof(link->failure), "the page came back"
        " empty");
    return;
  }

  // Not markup. Name the type a person would recognise: "application/pdf"
  // less its parameters.
  strlcpy(ct, resp->content_type, sizeof(ct));
  ct[strcspn(ct, "; ")] = '\0';
  snprintf(link->failure, sizeof(link->failure),
      "it is a file (%s), not a web page, and you can only read pages", ct);
}

// ----------------------------------------------------------------------
// Handing the turn back
// ----------------------------------------------------------------------

// Rebuild the line the person said and submit the reply with the page —
// read or not — attached. Consumes ctx->link. Runs on the curl worker
// or, when the page never went out, on the caller's own thread.
static void
link_submit_reply(link_ctx_t *ctx)
{
  method_inst_t *method;
  method_msg_t   synth;

  // The method the line arrived on was reloaded away while the page was
  // downloading; there is nobody to answer.
  method = method_find(ctx->method_name);

  if(method == NULL)
  {
    clam(CLAM_DEBUG, LINK_CTX, "method '%s' gone; dropping the reply",
        ctx->method_name);
    chatbot_link_free(ctx->link);
    ctx->link = NULL;
    return;
  }

  memset(&synth, 0, sizeof(synth));
  method_msg_bind(&synth, method);
  synth.kind = METHOD_MSG_MESSAGE;
  strlcpy(synth.sender,   ctx->sender,          sizeof(synth.sender));
  strlcpy(synth.metadata, ctx->sender_metadata, sizeof(synth.metadata));
  strlcpy(synth.channel,  ctx->channel,         sizeof(synth.channel));
  chat_identity_apply(&ctx->who, &synth);
  strlcpy(synth.text,     ctx->text,            sizeof(synth.text));
  synth.is_action = ctx->is_action;
  synth.timestamp = time(NULL);

  // The same arguments chatbot_consider_speaking would have passed: a
  // heard line that literally addressed the bot.
  chatbot_reply_submit(ctx->st, &synth, true, true, true, false, NULL,
      NULL, NULL, ctx->link);
  ctx->link = NULL;

  method_release(method);
}

static void
link_ctx_free(link_ctx_t *ctx)
{
  chatbot_link_free(ctx->link);
  chatbot_hold_unlink(&ctx->hold);
  mem_free(ctx);
}

// Curl worker thread.
static void
link_on_fetch_done(const curl_response_t *resp)
{
  link_ctx_t *ctx;
  char        safe[CHATBOT_LINK_URL_SZ];

  if(resp == NULL || resp->user_data == NULL)
    return;

  ctx = resp->user_data;

  // The bot was torn down while the page downloaded: everything below
  // reads through ctx->st, the flight counter included.
  if(chatbot_hold_disowned(&ctx->hold))
  {
    link_ctx_free(ctx);
    return;
  }

  atomic_fetch_sub(&ctx->st->link_in_flight, 1);

  // A shutdown drain: the daemon is going away, and nobody is owed a line.
  if(resp->cancelled)
  {
    link_ctx_free(ctx);
    return;
  }

  if(resp->curl_code != CURLE_OK)
    link_why_transport(resp, ctx->link->failure, sizeof(ctx->link->failure));

  else
    link_read_body(ctx, resp);

  clam(CLAM_INFO, LINK_CTX, "%s url='%s' status=%ld curl=%d bytes=%zu%s%s",
      ctx->link->failure[0] != '\0' ? "unread" : "read",
      util_redact_url(ctx->link->url, safe, sizeof(safe)),
      resp->status, resp->curl_code, resp->body_len,
      ctx->link->failure[0] != '\0' ? " why=" : "", ctx->link->failure);

  link_submit_reply(ctx);
  link_ctx_free(ctx);
}

// ----------------------------------------------------------------------
// The gate
// ----------------------------------------------------------------------

bool
chatbot_link_maybe_submit(chatbot_state_t *st, const method_msg_t *msg)
{
  const char     *botname;
  char            url[CHATBOT_LINK_URL_SZ];
  char            safe[CHATBOT_LINK_URL_SZ];
  link_ctx_t     *ctx;
  curl_request_t *req;
  uint32_t        timeout;

  if(st == NULL || msg == NULL)
    return(false);

  botname = bot_inst_name(st->inst);

  if(botname == NULL || botname[0] == '\0'
      || kv_get_bot_uint(botname, "behavior.link_read.enabled") == 0)
    return(false);

  if(!link_find_url(msg->text, url, sizeof(url)))
    return(false);

  ctx = mem_alloc(LINK_CTX, "ctx", sizeof(*ctx));
  memset(ctx, 0, sizeof(*ctx));
  chatbot_hold_link(&ctx->hold, st, NULL);

  ctx->st = st;
  strlcpy(ctx->method_name,     msg->inst_name, sizeof(ctx->method_name));
  strlcpy(ctx->sender,          msg->sender,    sizeof(ctx->sender));
  strlcpy(ctx->sender_metadata, msg->metadata,  sizeof(ctx->sender_metadata));
  strlcpy(ctx->channel,         msg->channel,   sizeof(ctx->channel));
  chat_identity_take(&ctx->who, msg);
  strlcpy(ctx->text,            msg->text,      sizeof(ctx->text));
  ctx->is_action = msg->is_action;

  // 0 is not a budget; the declaration answers (kv.h).
  ctx->max_chars = (uint32_t)kv_get_bot_uint_or_default(botname,
      "behavior.link_read.max_chars");
  timeout = (uint32_t)kv_get_bot_uint_or_default(botname,
      "behavior.link_read.timeout_secs");

  ctx->link = mem_alloc(LINK_CTX, "link", sizeof(*ctx->link));
  memset(ctx->link, 0, sizeof(*ctx->link));
  strlcpy(ctx->link->url, url, sizeof(ctx->link->url));

  util_redact_url(url, safe, sizeof(safe));

  // Over the cap the person is still answered — knowing why there is no
  // page — rather than silently answered as though there were no link.
  if(atomic_fetch_add(&st->link_in_flight, 1) >= LINK_MAX_INFLIGHT)
  {
    atomic_fetch_sub(&st->link_in_flight, 1);
    snprintf(ctx->link->failure, sizeof(ctx->link->failure),
        "you were already reading %d other links and could not open"
        " another one yet", LINK_MAX_INFLIGHT);
    clam(CLAM_INFO, LINK_CTX, "unread url='%s' why=%s", safe,
        ctx->link->failure);
    link_submit_reply(ctx);
    link_ctx_free(ctx);
    return(true);
  }

  req = curl_request_create(CURL_METHOD_GET, url, link_on_fetch_done, ctx);

  if(req == NULL)
    goto refused;

  // The URL is a stranger's, and what it returns is read out in a
  // channel: every connection it makes, each redirect hop included, must
  // land on the public internet.
  curl_request_set_public_only(req);
  knowledge_fetch_nav_headers(req);

  if(timeout > 0)
    curl_request_set_timeout(req, timeout);

  // Named before the submit: once the transfer is on the wire the
  // completion owns ctx and may already have freed it.
  chatbot_hold_set_curl(&ctx->hold, curl_request_id(req));

  if(curl_request_submit(req) != SUCCESS)
    goto refused;

  clam(CLAM_DEBUG, LINK_CTX, "opening url='%s' for %s", safe, msg->sender);
  return(true);

refused:
  clam(CLAM_WARN, LINK_CTX, "could not put url='%s' on the wire", safe);
  atomic_fetch_sub(&st->link_in_flight, 1);
  link_ctx_free(ctx);
  return(false);
}
