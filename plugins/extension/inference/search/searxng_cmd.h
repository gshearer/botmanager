#ifndef BM_CMD_SEARXNG_H
#define BM_CMD_SEARXNG_H

// Command-surface plugin exposing /searxng <category> <query> for each
// category supported by the searxng service plugin (general, images,
// news, videos, music). Formats replies with category-appropriate
// metadata (image dimensions, video length, news publication date).

#ifdef SEARXNG_CMD_INTERNAL

#include "bot.h"
#include "clam.h"
#include "cmd.h"
#include "common.h"
#include "plugin.h"
#include "alloc.h"
#include "method.h"
#include "namespace.h"

#include "searxng_api.h"
#include "shorturl_api.h"

#define SEARXNG_CMD_CTX        "searxng"
#define SEARXNG_CMD_REPLY_SZ   640

// Per-call closure carrying the saved command context, the search
// category, and the display flags through the async sxng_search
// callback.
typedef struct
{
  cmd_ctx_t       ctx;
  method_msg_t    msg;
  sxng_category_t category;
  bool            verbose;    // -v: full metadata; default: URLs only
  bool            headlines;  // bare !news: "N. Title — source" per line
} searxng_cmd_req_t;

// A host name is at most 253 bytes on the wire; this is that plus the NUL.
#define SXNG_CMD_HOST_SZ       256

// A printed short link: "<short> [<domain>]" and the NUL.
#define SXNG_CMD_SHOWN_SZ      (SU_SHORT_URL_SZ + SXNG_CMD_HOST_SZ + 3)

static bool searxng_cmd_domain_of(const char *url, char *out, size_t cap);
static const char *searxng_cmd_printed(char *shown, size_t cap,
    const char *original, const char *shortlink);

static bool searxng_cmd_init(void);
static void searxng_cmd_deinit(void);

#endif // SEARXNG_CMD_INTERNAL

#endif // BM_CMD_SEARXNG_H
