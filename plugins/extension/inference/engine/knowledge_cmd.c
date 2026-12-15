// botmanager — MIT
// Knowledge subsystem admin + /show commands.

#include "knowledge_priv.h"
#include "knowledge_cache_priv.h"

#include "cmd.h"
#include "colors.h"
#include "db.h"
#include "namespace.h"
#include "method.h"
#include "util.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>

// Commands

static void
cmd_knowledge_root(const cmd_ctx_t *ctx)
{
  cmd_reply_usage(ctx, "knowledge <subcommand>");
  cmd_reply(ctx, "  ingest <corpus> <path>      — ingest a file or directory");
  cmd_reply(ctx, "  corpus upsert <name>        — create (or ensure) a named corpus");
  cmd_reply(ctx, "  corpus del <name>           — delete a corpus (cascades)");
  cmd_reply(ctx, "  corpus prune <name> <url>   — delete one source's chunks");
  cmd_reply(ctx, "  stats [<corpus>]            — subsystem or per-corpus stats");
  cmd_reply(ctx, "reads: show knowledge corpora | show knowledge corpus <name>");
}

// ---- /knowledge ingest <corpus> <path> ----

// Optional third positional: base-url. When supplied, each ingested
// file's source_url column is set to "<base-url>/<filename-stem>"
// instead of the raw on-disk path. This is how a throwaway ingest dir
// (e.g. mktemp scratch from fetch_archwiki.sh) maps onto citable public
// URLs without re-plumbing the ingest pipeline per-corpus. See
// kw_derive_source_url (knowledge_file.c) for the mapping rules.
static const cmd_arg_desc_t ad_kw_ingest[] = {
  { "corpus",   CMD_ARG_ALNUM, CMD_ARG_REQUIRED, KNOWLEDGE_CORPUS_NAME_SZ - 1, NULL },
  { "path",     CMD_ARG_NONE,  CMD_ARG_REQUIRED, 0, NULL },
  { "base-url", CMD_ARG_NONE,  CMD_ARG_OPTIONAL, 0, NULL },
};

// A path that opens with an http(s) scheme is a URL, and nothing on this
// filesystem can be one. That is the whole detection: the two forms
// cannot collide, so neither needs a flag to tell them apart.
//
// Returns the first byte of the authority so a caller needing a URL to
// carry more than its scheme can say so without spelling the two
// prefixes a second time; NULL when `s` names neither scheme.
static const char *
kw_url_authority(const char *s)
{
  if(strncasecmp(s, "http://",  7) == 0) return(s + 7);
  if(strncasecmp(s, "https://", 8) == 0) return(s + 8);
  return(NULL);
}

static bool
kw_arg_is_url(const char *s)
{
  return(kw_url_authority(s) != NULL);
}

static void
cmd_knowledge_ingest(const cmd_ctx_t *ctx)
{
  const char *corpus   = ctx->parsed->argv[0];
  const char *path     = ctx->parsed->argv[1];
  const char *base_url = (ctx->parsed->argc > 2) ? ctx->parsed->argv[2] : NULL;

  char line[256];
  knowledge_ingest_stats_t st;
  if(kw_arg_is_url(path))
  {
    if(base_url != NULL && base_url[0] != '\0')
    {
      cmd_reply(ctx, "base-url does not apply to a URL fetch —"
          " a fetched page's source_url is the URL itself");
      return;
    }

    // knowledge_fetch_start owns the upsert and every reply from here on.
    knowledge_fetch_start(ctx, corpus, path);
    return;
  }

  if(knowledge_corpus_upsert(corpus, NULL) != SUCCESS)
  {
    cmd_reply(ctx, "error: corpus upsert failed");
    return;
  }

  if(base_url != NULL && base_url[0] != '\0')
    snprintf(line, sizeof(line),
        "ingesting '%s' into corpus '%s' (base-url=%s) …",
        path, corpus, base_url);
  else
    snprintf(line, sizeof(line),
        "ingesting '%s' into corpus '%s' …", path, corpus);
  cmd_reply(ctx, line);

  if(knowledge_ingest_path(corpus, path, base_url, &st) != SUCCESS)
  {
    cmd_reply(ctx, "error: ingest failed (stat/open)");
    return;
  }

  snprintf(line, sizeof(line),
      "ingested %zu new chunk(s) from %zu file(s)"
      " (%zu skipped, %zu already present, %zu re-embedded).",
      st.chunks, st.files, st.skipped, st.duplicates, st.reembedded);
  cmd_reply(ctx, line);

  snprintf(line, sizeof(line),
      "embeds submitted: %llu; failed: %llu. "
      "(Completion is asynchronous; show knowledge tracks progress.)",
      (unsigned long long)st.embed_ok,
      (unsigned long long)st.embed_fail);
  cmd_reply(ctx, line);

  // An abort makes the two lines above a prefix of the corpus rather
  // than the corpus, and the chunks it already inserted carry no
  // vector. Say both — the re-run that repairs them is the same
  // command, because since OBS-16 ingest is a resume.
  if(st.aborted)
  {
    cmd_reply(ctx,
        "ABORTED: the embed engine stopped taking work (see the curl"
        " submit_wait warning), so the walk stopped early.");

    snprintf(line, sizeof(line),
        "%llu chunk(s) are stored WITHOUT an embedding and are invisible"
        " to retrieval.",
        (unsigned long long)st.embed_fail);
    cmd_reply(ctx, line);

    cmd_reply(ctx,
        "Fix the engine, then run the same command again: ingest is"
        " idempotent, so a re-run skips what is already stored and"
        " embeds only the chunks that still have no vector.");
  }
}

// ---- /knowledge corpus <container> + /knowledge corpus {upsert,del} ----

static void
cmd_knowledge_corpus_root(const cmd_ctx_t *ctx)
{
  cmd_reply_usage(ctx, "knowledge corpus <subcommand>");
  cmd_reply(ctx, "  upsert <name>       — create a named corpus (idempotent)");
  cmd_reply(ctx, "  del    <name>       — delete a corpus (cascades)");
  cmd_reply(ctx, "  prune  <name> <url> — delete the chunks one source left behind");
}

static const cmd_arg_desc_t ad_kw_corpus_upsert[] = {
  { "name", CMD_ARG_ALNUM, CMD_ARG_REQUIRED, KNOWLEDGE_CORPUS_NAME_SZ - 1, NULL },
};

static void
cmd_knowledge_corpus_upsert(const cmd_ctx_t *ctx)
{
  const char *name = ctx->parsed->argv[0];
  if(knowledge_corpus_upsert(name, NULL) != SUCCESS)
  {
    cmd_reply(ctx, "error: corpus upsert failed");
    return;
  }
  cmd_reply(ctx, "ok.");
}

static const cmd_arg_desc_t ad_kw_corpus_del[] = {
  { "name", CMD_ARG_ALNUM, CMD_ARG_REQUIRED, KNOWLEDGE_CORPUS_NAME_SZ - 1, NULL },
};

static void
cmd_knowledge_corpus_del(const cmd_ctx_t *ctx)
{
  const char *name = ctx->parsed->argv[0];
  if(knowledge_corpus_delete(name) != SUCCESS)
  {
    cmd_reply(ctx, "error: corpus not found or delete failed");
    return;
  }
  cmd_reply(ctx, "deleted.");
}

static const cmd_arg_desc_t ad_kw_corpus_prune[] = {
  { "corpus", CMD_ARG_ALNUM, CMD_ARG_REQUIRED, KNOWLEDGE_CORPUS_NAME_SZ - 1, NULL },
  { "url",    CMD_ARG_NONE,  CMD_ARG_REQUIRED, 0, NULL },
};

static void
cmd_knowledge_corpus_prune(const cmd_ctx_t *ctx)
{
  const char *corpus = ctx->parsed->argv[0];
  const char *url    = ctx->parsed->argv[1];

  // util_url_canon() will not run at all unless the buffer holds the
  // input plus two, and the parser caps an argument at CMD_ARG_SZ - 1.
  char canon[CMD_ARG_SZ + 2];
  char line[512];
  const char *authority;
  uint32_t removed;

  // A prune names a site. Refusing a bare scheme is the whole guard
  // the prefix match needs — anything shorter than a host is the
  // corpus, and /knowledge corpus del already spells that.
  authority = kw_url_authority(url);

  if(authority == NULL || authority[0] == '\0')
  {
    cmd_reply(ctx, "error: url must be an http(s) URL naming at least a host");
    return;
  }

  // Match the rows as they were written: the acquire seam stores
  // source_url through util_url_canon(), so a pasted URL goes through
  // the same door before it is compared.
  util_url_canon(url, canon, sizeof(canon));

  if(knowledge_corpus_prune(corpus, canon, &removed) != SUCCESS)
  {
    cmd_reply(ctx, "error: prune failed");
    return;
  }

  if(removed == 0)
  {
    snprintf(line, sizeof(line),
        "no chunks in '%s' start with %s — check the corpus name, and"
        " that the prefix names the site rather than the feed.",
        corpus, canon);
    cmd_reply(ctx, line);
    return;
  }

  snprintf(line, sizeof(line),
      "pruned %u chunk(s) from '%s' under %s.", removed, corpus, canon);
  cmd_reply(ctx, line);
}

// ---- /knowledge stats [<corpus>] ----

static const cmd_arg_desc_t ad_kw_stats[] = {
  { "corpus", CMD_ARG_ALNUM, CMD_ARG_OPTIONAL, KNOWLEDGE_CORPUS_NAME_SZ - 1, NULL },
};

typedef struct
{
  const cmd_ctx_t *ctx;
  const char      *filter;    // NULL = all corpora
  uint32_t         matched;
} kw_stats_iter_t;

static void
kw_stats_cb(const char *name, const char *description,
    int64_t chunk_count, time_t last_ingested, void *user)
{
  kw_stats_iter_t *s = user;

  char tbuf[32];
  char line[512];
  if(s->filter != NULL && strcmp(s->filter, name) != 0)
    return;

  if(last_ingested > 0)
  {
    struct tm tm;
    gmtime_r(&last_ingested, &tm);
    strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M", &tm);
  }

  else
    snprintf(tbuf, sizeof(tbuf), "never");

  snprintf(line, sizeof(line),
      "  " CLR_BOLD "%-24s" CLR_RESET " chunks=%-6" PRId64 " last=%s  %s",
      name, chunk_count, tbuf, description);
  cmd_reply(s->ctx, line);
  s->matched++;
}

static void
cmd_knowledge_stats(const cmd_ctx_t *ctx)
{
  const char *filter = (ctx->parsed != NULL && ctx->parsed->argc > 0
      && ctx->parsed->argv[0][0] != '\0') ? ctx->parsed->argv[0] : NULL;

  kw_stats_iter_t s = { .ctx = ctx, .filter = filter, .matched = 0 };
  knowledge_stats_t g;
  char line[256];
  knowledge_corpus_iterate(kw_stats_cb, &s);

  if(s.matched == 0)
  {
    if(filter != NULL)
      cmd_reply(ctx, "no such corpus");
    else
      cmd_reply(ctx, "  (no corpora)");
    return;
  }

  knowledge_get_stats(&g);

  snprintf(line, sizeof(line),
      "total: corpora=%llu chunks=%llu embeddings=%llu images=%llu",
      (unsigned long long)g.total_corpora,
      (unsigned long long)g.total_chunks,
      (unsigned long long)g.total_embeds,
      (unsigned long long)g.total_images);
  cmd_reply(ctx, line);
}

// ---- /show knowledge root + corpora + corpus <name> ----

static void
cmd_show_knowledge(const cmd_ctx_t *ctx)
{
  knowledge_stats_t g;
  knowledge_cfg_t cfg;
  char effective_model[KNOWLEDGE_EMBED_MODEL_SZ];
  char line[256];
  char max_ctx[16];
  size_t held;
  size_t held_bytes;
  knowledge_get_stats(&g);

  knowledge_cfg_snapshot(&cfg);

  // 0 is a value, not an unset: the reply pipeline reads it as "no
  // separate cap" and the prompt buffer is then the only bound.
  if(cfg.rag_max_context_chars == 0)
    strlcpy(max_ctx, "uncapped", sizeof(max_ctx));

  else
    snprintf(max_ctx, sizeof(max_ctx), "%u", cfg.rag_max_context_chars);

  knowledge_effective_embed_model(effective_model, sizeof(effective_model));

  snprintf(line, sizeof(line),
      "knowledge: corpora=%llu chunks=%llu embeddings=%llu images=%llu",
      (unsigned long long)g.total_corpora,
      (unsigned long long)g.total_chunks,
      (unsigned long long)g.total_embeds,
      (unsigned long long)g.total_images);
  cmd_reply(ctx, line);

  snprintf(line, sizeof(line),
      "  enabled=%s embed_model='%s'%s top_k=%u lexical_k=%u"
      " max_ctx_chars=%s chunk_max=%u",
      cfg.enabled ? "yes" : "no",
      effective_model,
      cfg.embed_model[0] != '\0' ? "" : " (inherited)",
      cfg.rag_top_k, cfg.rag_lexical_k,
      max_ctx, cfg.chunk_max_chars);
  cmd_reply(ctx, line);

  // Filled by searches, so empty until the first one after a start.
  knowledge_cache_totals(&held, &held_bytes);
  snprintf(line, sizeof(line), "  in memory: %zu vectors, %zu MB", held,
      held_bytes / (1024 * 1024));
  cmd_reply(ctx, line);
}

typedef struct
{
  const cmd_ctx_t *ctx;
  uint32_t         count;
} kw_list_iter_t;

static void
kw_list_cb(const char *name, const char *description,
    int64_t chunk_count, time_t last_ingested, void *user)
{
  kw_list_iter_t *s = user;
  char tbuf[32];

  char line[512];
  if(last_ingested > 0)
  {
    struct tm tm;
    gmtime_r(&last_ingested, &tm);
    strftime(tbuf, sizeof(tbuf), "%Y-%m-%d", &tm);
  }

  else
    snprintf(tbuf, sizeof(tbuf), "—");

  snprintf(line, sizeof(line),
      "  " CLR_BOLD "%-24s" CLR_RESET " chunks=%-6" PRId64 " %s  %s",
      name, chunk_count, tbuf, description);
  cmd_reply(s->ctx, line);
  s->count++;
}

static void
cmd_show_knowledge_corpora(const cmd_ctx_t *ctx)
{
  kw_list_iter_t s = { .ctx = ctx, .count = 0 };
  knowledge_corpus_iterate(kw_list_cb, &s);
  if(s.count == 0)
    cmd_reply(ctx, "  (no corpora)");
  else
  {
    char foot[64];
    snprintf(foot, sizeof(foot), "%u corpus%s",
        s.count, s.count == 1 ? "" : "es");
    cmd_reply(ctx, foot);
  }
}

static const cmd_arg_desc_t ad_kw_corpus_show[] = {
  { "name", CMD_ARG_ALNUM, CMD_ARG_REQUIRED, KNOWLEDGE_CORPUS_NAME_SZ - 1, NULL },
};

static void
cmd_show_knowledge_corpus(const cmd_ctx_t *ctx)
{
  const char *name = ctx->parsed->argv[0];

  char *e_name = db_escape(name);
  char sql[512];
  db_result_t *res;
  char header[128];
  bool ok;
  if(e_name == NULL)
  {
    cmd_reply(ctx, "error: escape failed");
    return;
  }

  snprintf(sql, sizeof(sql),
      "SELECT id, COALESCE(section_heading, ''),"
      " COALESCE(source_url, ''), SUBSTRING(text FROM 1 FOR 160)"
      " FROM knowledge_chunks WHERE corpus = '%s'"
      " ORDER BY id DESC LIMIT 20",
      e_name);
  mem_free(e_name);

  res = db_result_alloc();
  ok = (db_query(sql, res) == SUCCESS) && res->ok;

  if(!ok)
  {
    cmd_reply(ctx, "error: query failed");
    db_result_free(res);
    return;
  }

  if(res->rows == 0)
  {
    cmd_reply(ctx, "  (no chunks — unknown or empty corpus)");
    db_result_free(res);
    return;
  }

  snprintf(header, sizeof(header),
      CLR_BOLD "corpus: %s" CLR_RESET " (the %u most recent chunks)",
      name, res->rows);
  cmd_reply(ctx, header);

  for(uint32_t i = 0; i < res->rows; i++)
  {
    const char *id   = db_result_get(res, i, 0);
    const char *sec  = db_result_get(res, i, 1);
    const char *url  = db_result_get(res, i, 2);
    const char *prev = db_result_get(res, i, 3);

    char line[512];
    snprintf(line, sizeof(line),
        "  #%-6s [%s] %s  — %s",
        id  ? id  : "?",
        sec ? sec : "",
        url ? url : "",
        prev ? prev : "");
    cmd_reply(ctx, line);
  }

  db_result_free(res);
}

// Registration

static const cmd_decl_t knowledge_decl = {
  .module      = "knowledge",
  .name        = "knowledge",
  .usage       = "knowledge",
  .description = "Knowledge corpus administration",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_PRIVATE,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_knowledge_root,
};

static const cmd_decl_t knowledge_ingest_decl = {
  .module      = "knowledge",
  .name        = "ingest",
  .usage       = "knowledge ingest <corpus> <path|url> [base-url]",
  .description = "Ingest a file, directory or URL into a corpus",
  .help_long   =
      "Split text into chunks and store them, with embeddings, in <corpus>\n"
      "for the bots to retrieve from. The corpus is created on first use.\n"
      "Private messages and the console only.\n"
      "\n"
      "  <path>      one file, or every .md, .markdown and .txt file at the\n"
      "              top of a directory (not its subdirectories)\n"
      "  <url>       an http:// or https:// page, fetched and stored as its\n"
      "              plain text, word for word, with its title as heading\n"
      "  [base-url]  files only: each chunk is cited as <base-url>/<file\n"
      "              name without extension> instead of its local path\n"
      "\n"
      "Ingest resumes rather than duplicates: running it again stores only\n"
      "what is new and embeds any chunk still missing one. Embedding runs in\n"
      "the background (show knowledge tracks it), and a URL's reply arrives\n"
      "when the fetch finishes. Arguments over 255 bytes are cut short.\n"
      "\n"
      "Examples:\n"
      "  knowledge ingest archwiki /srv/archwiki https://wiki.archlinux.org/title\n"
      "  knowledge ingest notes https://example.com/release-notes",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_PRIVATE,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_knowledge_ingest,
  .parent_path = "knowledge",
  .abbrev      = "i",
  .arg_desc    = ad_kw_ingest,
  .arg_count   = (uint8_t)(sizeof(ad_kw_ingest) / sizeof(ad_kw_ingest[0])),
};

static const cmd_decl_t knowledge_corpus_decl = {
  .module      = "knowledge",
  .name        = "corpus",
  .usage       = "knowledge corpus",
  .description = "Create, delete or prune a corpus",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_PRIVATE,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_knowledge_corpus_root,
  .parent_path = "knowledge",
};

static const cmd_decl_t knowledge_corpus_upsert_decl = {
  .module      = "knowledge",
  .name        = "upsert",
  .usage       = "knowledge corpus upsert <name>",
  .description = "Create a named corpus, or confirm it exists",
  .help_long   =
      "Create an empty corpus so a bot can be bound to it before anything\n"
      "is ingested. Running it on a corpus that exists changes nothing.\n"
      "Corpus names are letters, digits and underscores. Private messages\n"
      "and the console only.\n"
      "\n"
      "Example:\n"
      "  knowledge corpus upsert hedgehogg_acquired",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_PRIVATE,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_knowledge_corpus_upsert,
  .parent_path = "knowledge/corpus",
  .abbrev      = "u",
  .arg_desc    = ad_kw_corpus_upsert,
  .arg_count   = (uint8_t)(sizeof(ad_kw_corpus_upsert)
                 / sizeof(ad_kw_corpus_upsert[0])),
};

static const cmd_decl_t knowledge_corpus_del_decl = {
  .module      = "knowledge",
  .name        = "del",
  .usage       = "knowledge corpus del <name>",
  .description = "Delete a corpus and all its chunks and embeddings",
  .help_long   =
      "Delete <name> and everything stored in it: chunks, embeddings and\n"
      "images. There is no undo. Private messages and the console only.\n"
      "\n"
      "Example:\n"
      "  knowledge corpus del scratch",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_PRIVATE,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_knowledge_corpus_del,
  .parent_path = "knowledge/corpus",
  .abbrev      = "d",
  .arg_desc    = ad_kw_corpus_del,
  .arg_count   = (uint8_t)(sizeof(ad_kw_corpus_del)
                 / sizeof(ad_kw_corpus_del[0])),
};

static const cmd_decl_t knowledge_corpus_prune_decl = {
  .module      = "knowledge",
  .name        = "prune",
  .usage       = "knowledge corpus prune <corpus> <url>",
  .description = "Delete the chunks one source left behind in a corpus",
  .help_long   =
      "Delete every chunk of <corpus> whose source link starts with <url>,\n"
      "with its embeddings and images, and keep the corpus itself. Use it\n"
      "when a source stops being refreshed: its old pages otherwise stay\n"
      "in the corpus and keep being retrieved.\n"
      "\n"
      "The match is a prefix, and a feed's articles are stored under their\n"
      "own links rather than the feed's, so name the site, not the feed.\n"
      "<url> must name at least a host. It is normalised the way stored\n"
      "links are, and the reply shows the prefix actually used. Private\n"
      "messages and the console only.\n"
      "\n"
      "Example:\n"
      "  knowledge corpus prune hedgehogg_acquired https://www.coindesk.com/",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_PRIVATE,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_knowledge_corpus_prune,
  .parent_path = "knowledge/corpus",
  .abbrev      = "p",
  .arg_desc    = ad_kw_corpus_prune,
  .arg_count   = (uint8_t)(sizeof(ad_kw_corpus_prune)
                 / sizeof(ad_kw_corpus_prune[0])),
};

static const cmd_decl_t knowledge_stats_decl = {
  .module      = "knowledge",
  .name        = "stats",
  .usage       = "knowledge stats [<corpus>]",
  .description = "Show per-corpus or subsystem-wide statistics",
  .help_long   =
      "List each corpus with its chunk count, last ingest time (UTC) and\n"
      "description, then the totals. Name a <corpus> to list only that one.\n"
      "\n"
      "Examples:\n"
      "  knowledge stats\n"
      "  knowledge stats archwiki",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_knowledge_stats,
  .parent_path = "knowledge",
  .abbrev      = "s",
  .arg_desc    = ad_kw_stats,
  .arg_count   = (uint8_t)(sizeof(ad_kw_stats) / sizeof(ad_kw_stats[0])),
};

static const cmd_decl_t show_knowledge_decl = {
  .module      = "knowledge",
  .name        = "knowledge",
  .usage       = "show knowledge",
  .description = "Show knowledge subsystem state",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_show_knowledge,
  .parent_path = "show",
  .abbrev      = "kw",
};

static const cmd_decl_t show_knowledge_corpora_decl = {
  .module      = "knowledge",
  .name        = "corpora",
  .usage       = "show knowledge corpora",
  .description = "List all ingested corpora",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_show_knowledge_corpora,
  .parent_path = "show/knowledge",
};

static const cmd_decl_t show_knowledge_corpus_decl = {
  .module      = "knowledge",
  .name        = "corpus",
  .usage       = "show knowledge corpus <name>",
  .description = "Preview the 20 most recently ingested chunks of a corpus",
  .help_long   =
      "The newest 20 chunks of <name>: id, section heading, source link and\n"
      "the opening of the text.\n"
      "\n"
      "Example:\n"
      "  show knowledge corpus archwiki",
  .group       = NAMESPACE_GROUP_ADMIN,
  .level       = 100,
  .scope       = CMD_SCOPE_ANY,
  .methods     = METHOD_T_ANY,
  .cb          = cmd_show_knowledge_corpus,
  .parent_path = "show/knowledge",
  .abbrev      = "c",
  .arg_desc    = ad_kw_corpus_show,
  .arg_count   = (uint8_t)(sizeof(ad_kw_corpus_show)
                 / sizeof(ad_kw_corpus_show[0])),
};

void
knowledge_register_commands(void)
{
  // /knowledge root (container).
  cmd_register(&knowledge_decl);

  // /knowledge ingest <corpus> <path> [base-url]
  cmd_register(&knowledge_ingest_decl);

  // /knowledge corpus (container) + /knowledge corpus {upsert,del,prune}
  cmd_register(&knowledge_corpus_decl);
  cmd_register(&knowledge_corpus_upsert_decl);
  cmd_register(&knowledge_corpus_del_decl);
  cmd_register(&knowledge_corpus_prune_decl);

  // /knowledge stats [<corpus>]
  cmd_register(&knowledge_stats_decl);

  // /show knowledge — subsystem state. Shares the "knowledge" name
  // with the /knowledge root above; tree position (parent "show" vs
  // parent NULL) keeps them distinct at dispatch time.
  cmd_register(&show_knowledge_decl);

  // /show knowledge corpora — list all corpora.
  cmd_register(&show_knowledge_corpora_decl);

  // /show knowledge corpus <name> — preview recent chunks. Same name
  // as /knowledge corpus above; parent path disambiguates.
  cmd_register(&show_knowledge_corpus_decl);
}
