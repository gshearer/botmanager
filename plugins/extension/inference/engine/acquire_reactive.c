// botmanager — MIT
// Acquisition engine: reactive pipeline (SXNG → curl → digest → ingest),
// proactive dispatcher, per-bot tick + kick-drain, digest helper.

#include "acquire_priv.h"
#include "knowledge_priv.h"
#include "llm_priv.h"
#include "work_priv.h"

#include "cmd.h"
#include "curl.h"
#include "db.h"
#include "method.h"
#include "plugin.h"
#include "namespace.h"
#include "util.h"

#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

// SXNG hookup — the searxng plugin is dlopen'd with RTLD_LOCAL so we
// cannot link against sxng_search directly. Resolve it on first use
// via plugin_dlsym and cache the function pointer; a missing plugin
// turns every reactive job into a WARN-and-skip. acquire_priv.h pulls
// in the types (sxng_result_t, sxng_response_t, sxng_done_cb_t,
// sxng_category_t) and skips both the real prototype and the
// abort-on-miss shim, so the pointer is materialised below by our own
// dlsym path.

typedef bool (*acq_sxng_search_fn_t)(const char *query,
    sxng_category_t category, size_t n_wanted,
    sxng_done_cb_t cb, void *user_data);

// Cached sxng_search pointer. Resolved on first use via plugin_dlsym;
// NULL means the plugin wasn't loaded (or isn't yet). Guarded by
// acquire_cfg_mutex — the write is rare (once per process) and the
// reads are nearly free.
static acq_sxng_search_fn_t  acquire_sxng_search = NULL;

// A6R — on-demand reactive drain delay. One second is long enough for
// a burst of matches on the same topic to coalesce into a single drain
// task, short enough that a lone chat mention produces a query within
// the same tab switch.
#define ACQUIRE_KICK_DELAY_MS  1000

// Forward declaration for the per-bot kick-drain task callback
// (referenced by acq_bot_kick_submit_deferred before its definition).
static void acq_bot_kick_drain(task_t *t);

// One-liner used in the async pipeline's log strings so a single
// `acq_reactive_*` callback can narrate either path without branching.
static inline const char *
acq_ctx_mode(const acq_job_ctx_t *ctx)
{
  return(ctx->is_proactive ? "proactive" : "reactive");
}

// Build "kw1, kw2, kw3" from a topic's keyword array.
static void
acq_build_keywords_csv(const acquire_topic_t *t, char *out, size_t out_cap)
{
  size_t w;
  if(out_cap == 0) return;
  out[0] = '\0';
  w = 0;

  for(size_t i = 0; i < t->n_keywords; i++)
  {
    const char *kw = t->keywords[i];

    int n;
    if(kw[0] == '\0')
      continue;

    n = snprintf(out + w, out_cap - w,
        "%s%s", (w == 0) ? "" : ", ", kw);

    if(n < 0 || (size_t)n >= out_cap - w)
      break;

    w += (size_t)n;
  }
}

// Does the topic already answer to this term? `topic` and every `aka`
// land in the keyword slots, so a subject that is one of them carries
// nothing the topic string does not.
static bool
acq_topic_owns_term(const acquire_topic_t *t, const char *term)
{
  for(size_t i = 0; i < t->n_keywords; i++)
  {
    if(strcasecmp(t->keywords[i], term) == 0)
      return(true);
  }

  return(false);
}

// Choose what a reactive fire actually searches for.
//
// The subject is what the speaker said near the hit; the topic string
// is what the personality declared. Prefer the subject — it is the
// reason this topic fired and the only new information in the line —
// unless it is merely one of the topic's own names, which happens
// whenever chatbot_extract_subject found no capitalised run and fell
// back to the keyword that matched.
//
// ⛔ This order is the point, not a preference. It used to be the other
// way round: `t->query` was tested first and returned, so every topic
// carrying a search string threw the extracted subject away and
// searched a static phrase. That is what made `query_template` — the
// key that existed to get the subject back — unreachable on the eight
// topics that declared one.
static void
acq_build_query(const acquire_topic_t *t, const char *subject,
    char *out, size_t out_cap)
{
  if(out_cap == 0) return;

  if(subject != NULL && subject[0] != '\0'
      && !acq_topic_owns_term(t, subject))
  {
    strlcpy(out, subject, out_cap);
    return;
  }

  strlcpy(out, t->query, out_cap);
}

// Best-effort upsert of per-(bot, topic) stats. Both reactive and
// proactive terminations call here; `is_proactive` swaps the timestamp
// column between `last_reactive` and `last_proactive`. `total_queries`
// and `total_ingested` are path-agnostic. Swallows DB errors with a
// WARN — the ingest already happened, bookkeeping is nice-to-have.
static void
acq_topic_stats_bump(const char *bot, const char *topic,
    uint32_t n_inserted, bool is_proactive)
{
  char *e_bot   = db_escape(bot);
  char *e_topic = db_escape(topic);

  const char *ts_col;
  db_result_t *res;
  char        sql[512];
  if(e_bot == NULL || e_topic == NULL)
  {
    if(e_bot)   mem_free(e_bot);
    if(e_topic) mem_free(e_topic);
    return;
  }

  ts_col = is_proactive ? "last_proactive" : "last_reactive";

  snprintf(sql, sizeof(sql),
      "INSERT INTO acquire_topic_stats"
      " (bot_name, topic_name, %s, total_queries, total_ingested)"
      " VALUES ('%s', '%s', NOW(), 1, %u)"
      " ON CONFLICT (bot_name, topic_name) DO UPDATE SET"
      "   %s             = NOW(),"
      "   total_queries  = acquire_topic_stats.total_queries + 1,"
      "   total_ingested = acquire_topic_stats.total_ingested + EXCLUDED.total_ingested",
      ts_col, e_bot, e_topic, n_inserted, ts_col);

  mem_free(e_bot);
  mem_free(e_topic);

  res = db_result_alloc();

  if(db_query(sql, res) != SUCCESS || !res->ok)
    clam(CLAM_WARN, ACQUIRE_CTX, "topic_stats upsert failed: %s",
        res->error);

  db_result_free(res);
}

// Worker half of the terminal release: write the job's stats, free it.
static void
acq_job_finish(void *arg)
{
  acq_job_ctx_t *ctx        = arg;
  uint32_t       n_inserted = ctx->n_inserted;

  // Proactive runs still UPSERT when n_inserted==0 — zero-yield runs
  // are useful feedback for the operator tuning weights/queries, and
  // total_queries is the primary "we tried" counter.
  if(n_inserted > 0 || ctx->is_proactive)
    acq_topic_stats_bump(ctx->bot_name, ctx->topic_name, n_inserted,
        ctx->is_proactive);

  clam(CLAM_DEBUG, ACQUIRE_CTX,
      "%s done bot=%s topic=%s subject='%s' inserted=%u",
      acq_ctx_mode(ctx), ctx->bot_name, ctx->topic_name, ctx->subject,
      n_inserted);

  pthread_mutex_destroy(&ctx->lock);
  mem_free(ctx);
}

// Terminal release: decrements pending_sources and, on zero, hands the
// ctx to the worker to finish. Safe to call from any thread.
void
acq_job_release_source(acq_job_ctx_t *ctx)
{
  bool last;

  pthread_mutex_lock(&ctx->lock);
  last = (--ctx->pending_sources == 0);
  pthread_mutex_unlock(&ctx->lock);

  if(last)
    inf_work_submit(INF_WORK_STORE, acq_job_finish, ctx);
}

// Per-source ctx (I1).
//
// The shared acq_job_ctx_t fans N parallel curl fetches from one
// SXNG query via pending_sources. Image extraction needs per-source
// state (the page URL plus the harvested image array) that must
// survive from the curl callback (where the raw HTML is still valid)
// into the digest callback (where the chunk id lands). We wrap the
// shared parent with a small per-source struct that owns exactly that
// state and proxies the parent's release on teardown.
//
// The source ctx is allocated in acq_reactive_take_results right before
// curl_get, carried as curl's user_data, and handed through as
// digest's user_data. acq_source_release frees the source ctx and
// propagates a single acq_job_release_source call to the parent,
// so the refcount accounting at the acq_job_ctx_t layer is
// preserved exactly.

typedef struct
{
  acq_job_ctx_t  *parent;
  char                 page_url[KNOWLEDGE_IMAGE_URL_SZ];
  acq_image_extract_t *images;      // NULL when extraction disabled / empty
  size_t               n_images;
  time_t               published;   // read off the raw page; 0 = unknown
} acq_source_ctx_t;

static void
acq_source_release(acq_source_ctx_t *src)
{
  if(src == NULL)
    return;

  if(src->parent != NULL)
    acq_job_release_source(src->parent);

  if(src->images != NULL)
    mem_free(src->images);

  mem_free(src);
}

// One search's result links, on their way to the worker.
typedef struct
{
  acq_job_ctx_t *job;
  size_t         n;
  char           url[][SXNG_RESULT_URL_SZ];
} acq_results_t;

// Forward declarations for the async pipeline.
static void acq_reactive_sxng_done(const sxng_response_t *resp);
static void acq_reactive_take_results(void *arg);
static void acq_reactive_curl_done(const curl_response_t *cresp);
static void acq_reactive_digest_done(
    const acquire_digest_response_t *resp);

// Resolve (or re-resolve) the sxng_search function pointer via the
// plugin subsystem. Returns the cached pointer.
static acq_sxng_search_fn_t
acq_sxng_resolve(void)
{
  acq_sxng_search_fn_t fn;
  union
  {
    void                 *obj;
    acq_sxng_search_fn_t  fn;
  } u;
  pthread_mutex_lock(&acquire_cfg_mutex);
  fn = acquire_sxng_search;
  pthread_mutex_unlock(&acquire_cfg_mutex);

  if(fn != NULL)
    return(fn);

  // POSIX permits round-tripping a function pointer through a void * via
  // dlsym; ISO C is stricter. The union-cast below silences -Wpedantic
  // while keeping the conversion localised and explicit.

  u.obj = plugin_dlsym_cached("searxng", "sxng_search",
      (void **)&acquire_sxng_search);
  fn = u.fn;

  pthread_mutex_lock(&acquire_cfg_mutex);
  acquire_sxng_search = fn;
  pthread_mutex_unlock(&acquire_cfg_mutex);

  return(fn);
}

// Offer the job to each source in preference order and stop at the
// first one that takes it. Only a topic that asked for it is offered
// the encyclopedia, and only a subject that resolves to an entity is
// kept by it, so the search path stays the common one.
void
acq_job_dispatch(acq_job_ctx_t *ctx)
{
  if(ctx->encyclopedic && acq_wiki_try(ctx))
    return;

  acq_reactive_start_search(ctx);
}

void
acq_reactive_start_search(acq_job_ctx_t *ctx)
{
  acq_sxng_search_fn_t sxng = acq_sxng_resolve();

  uint32_t n_wanted;
  if(sxng == NULL)
  {
    clam(CLAM_WARN, ACQUIRE_CTX,
        "%s: searxng plugin not available; dropping job"
        " bot=%s topic=%s subject='%s'",
        acq_ctx_mode(ctx), ctx->bot_name, ctx->topic_name, ctx->subject);
    pthread_mutex_destroy(&ctx->lock);
    mem_free(ctx);
    return;
  }

  pthread_mutex_lock(&acquire_cfg_mutex);
  n_wanted = acquire_cfg.max_sources_per_query;
  pthread_mutex_unlock(&acquire_cfg_mutex);

  // Per-topic override wins when nonzero; lets a personality tune
  // individual topics without having to raise the global default (which
  // would amplify traffic for every other topic on every bot). The real
  // upper bound is plugin.searxng.max_results (SXNG-side clamp).
  if(ctx->topic_max_sources > 0)
    n_wanted = ctx->topic_max_sources;

  // Ask past the sources wanted, so a result the skip predicate refuses
  // hands its slot on (acq_reactive_take_results) rather than shrinking the
  // batch. The service caps the request at its own max_results.
  n_wanted += ACQUIRE_SKIP_HEADROOM;

  pthread_mutex_lock(&acquire_stat_mutex);
  acquire_stats.total_queries++;
  pthread_mutex_unlock(&acquire_stat_mutex);

  clam(CLAM_DEBUG, ACQUIRE_CTX,
      "%s search bot=%s topic=%s subject='%s' query='%s'"
      " category=%s n=%u",
      acq_ctx_mode(ctx), ctx->bot_name, ctx->topic_name, ctx->subject,
      ctx->query, sxng_category_name(ctx->category), n_wanted);

  if(sxng(ctx->query, ctx->category, n_wanted,
      acq_reactive_sxng_done, ctx) != SUCCESS)
  {
    clam(CLAM_WARN, ACQUIRE_CTX,
        "%s: sxng_search failed to submit bot=%s topic=%s",
        acq_ctx_mode(ctx), ctx->bot_name, ctx->topic_name);
    pthread_mutex_destroy(&ctx->lock);
    mem_free(ctx);
  }
}

// curl_get callback: extract images off the raw HTML, strip + digest,
// release the per-source ctx on error. The per-source ctx wraps the
// shared acq_job_ctx_t; image state must be stashed here because
// the raw `cresp->body` is freed before the digest callback fires.
static void
acq_reactive_curl_done(const curl_response_t *cresp)
{
  acq_source_ctx_t   *src = (acq_source_ctx_t *)cresp->user_data;
  acq_job_ctx_t *ctx = src->parent;

  bool     imgs_on;
  char *stripped;
  uint32_t img_cap;
  uint32_t min_usable;
  uint32_t max_age;
  time_t   now;
  size_t   strip_len;
  acq_fetch_verdict_t verdict;

  pthread_mutex_lock(&acquire_cfg_mutex);
  imgs_on    = acquire_cfg.images_enabled;
  img_cap    = acquire_cfg.image_max_per_page;
  min_usable = acquire_cfg.page_min_usable_bytes;
  max_age    = acquire_cfg.max_age_days;
  pthread_mutex_unlock(&acquire_cfg_mutex);

  if(cresp->curl_code != 0 || cresp->status != 200
      || cresp->body == NULL || cresp->body_len == 0)
  {
    verdict = acq_fetch_verdict((long)cresp->curl_code, cresp->status, 0,
        min_usable);

    clam(CLAM_WARN, ACQUIRE_CTX,
        "%s fetch failed bot=%s topic=%s http=%ld err='%s' url='%s'",
        acq_ctx_mode(ctx), ctx->bot_name, ctx->topic_name, cresp->status,
        cresp->error != NULL ? cresp->error
            : cresp->curl_code != 0 ? "(transport)" : "-",
        src->page_url);

    if(verdict == ACQ_FETCH_UNUSABLE)
    {
      pthread_mutex_lock(&acquire_stat_mutex);
      acquire_stats.total_fetch_unusable++;
      pthread_mutex_unlock(&acquire_stat_mutex);
    }

    acq_skip_note(src->page_url, verdict, cresp->status);
    acq_source_release(src);
    return;
  }

  // The search engines in front of us carry no publication date, so the
  // page is asked, off the raw body because the stripper drops <head>.
  // A search finds a 2021 write-up as readily as this morning's; one
  // older than the corpus admits is refused before the digest is spent.
  now            = time(NULL);
  src->published = acq_page_published(cresp->body, cresp->body_len,
      src->page_url, now);

  if(acq_is_stale(src->published, now, max_age))
  {
    clam(CLAM_DEBUG, ACQUIRE_CTX,
        "%s page skipped reason=stale age=%lldd bot=%s topic=%s url='%s'",
        acq_ctx_mode(ctx), (long long)((now - src->published) / 86400),
        ctx->bot_name, ctx->topic_name, src->page_url);

    pthread_mutex_lock(&acquire_stat_mutex);
    acquire_stats.total_skip_stale++;
    pthread_mutex_unlock(&acquire_stat_mutex);

    acq_source_release(src);
    return;
  }

  // I1 — harvest images off the raw body BEFORE strip. Allocate the
  // slot array lazily to keep the no-images path allocation-free.
  if(imgs_on && img_cap > 0)
  {
    size_t cap = img_cap;

    if(cap > ACQUIRE_IMAGE_MAX_PER_PAGE_CEIL)
      cap = ACQUIRE_IMAGE_MAX_PER_PAGE_CEIL;

    src->images = mem_alloc(ACQUIRE_CTX, "extracted_images",
        sizeof(*src->images) * cap);

    src->n_images = acq_extract_images(cresp->body, cresp->body_len,
        src->page_url, src->images, cap);

    if(src->n_images == 0)
    {
      mem_free(src->images);
      src->images = NULL;
    }
  }

  // Strip to a fresh heap buffer sized to the plain-text cap.
  stripped = mem_alloc(ACQUIRE_CTX, "reactive_strip",
      ACQUIRE_REACTIVE_STRIPPED_MAX);

  strip_len = acq_strip_html(cresp->body, cresp->body_len,
      stripped, ACQUIRE_REACTIVE_STRIPPED_MAX);

  // A 200 is not a page. One that strips to almost nothing is a host
  // refusing us politely, and it counts against the host like a 403.
  verdict = acq_fetch_verdict(0, cresp->status, strip_len, min_usable);
  acq_skip_note(src->page_url, verdict, cresp->status);

  if(verdict != ACQ_FETCH_USABLE)
  {
    clam(CLAM_WARN, ACQUIRE_CTX,
        "%s page unreadable bot=%s topic=%s stripped=%zu url='%s'",
        acq_ctx_mode(ctx), ctx->bot_name, ctx->topic_name, strip_len,
        src->page_url);

    pthread_mutex_lock(&acquire_stat_mutex);
    acquire_stats.total_fetch_unusable++;
    pthread_mutex_unlock(&acquire_stat_mutex);

    mem_free(stripped);
    acq_source_release(src);
    return;
  }

  if(acquire_digest_submit(ctx->topic_name, ctx->keywords_csv,
      stripped, strip_len, acq_reactive_digest_done, src) != SUCCESS)
  {
    clam(CLAM_WARN, ACQUIRE_CTX,
        "%s digest submit failed bot=%s topic=%s",
        acq_ctx_mode(ctx), ctx->bot_name, ctx->topic_name);
    mem_free(stripped);
    acq_source_release(src);
    return;
  }

  // acquire_digest_submit copies its body internally; free the
  // stripped buffer here.
  mem_free(stripped);
}

// Is this page already in the corpus, so that reading it again would only
// reword it? Counts and logs the pages it answers true for. Synchronous, so
// it belongs on the worker.
bool
acq_page_is_stored(const char *dest_corpus, const char *bot_name,
    const char *topic_name, const char *url)
{
  char canon[KNOWLEDGE_IMAGE_URL_SZ];

  util_url_canon(url, canon, sizeof(canon));

  if(!knowledge_page_current(dest_corpus, canon, topic_name))
    return(false);

  pthread_mutex_lock(&acquire_stat_mutex);
  acquire_stats.total_skip_stored++;
  pthread_mutex_unlock(&acquire_stat_mutex);

  clam(CLAM_DEBUG, ACQUIRE_CTX, "skip bot=%s topic=%s reason=stored url='%s'",
      bot_name, topic_name, url);
  return(true);
}

// Tell the registered consumer about a new page, and free the notice.
// The callback is snapshotted under its mutex so register/unregister
// can't race with the fire, and run outside it so a slow consumer can't
// block acquire.
static void
acq_notice_fire(void *arg)
{
  acq_notice_t        *n = arg;
  acquire_ingest_cb_t  cb;
  void                *user;

  pthread_mutex_lock(&acquire_ingest_cb_mutex);
  cb   = acquire_ingest_cb;
  user = acquire_ingest_user;
  pthread_mutex_unlock(&acquire_ingest_cb_mutex);

  if(cb != NULL)
    cb(n->bot_name, n->topic_name, n->subject, &n->chunk, n->relevance,
        n->mode, user);

  mem_free(n);
}

// Shared ingest seam. Callers: the SXNG reactive/proactive chain
// (acq_reactive_digest_done) and the personality-declared feed chain
// (acq_feed_digest_done). Both land here after relevance + dest_corpus
// checks pass. Keeps knowledge_insert_chunk + image attach + embed +
// ingest callback dispatch in one place.
//
// `images` may be NULL (feed path has no per-item image extraction in
// the first cut), and so may `page_label` — see the header. `page_url`
// is the chunk's own source_url as well as
// the page context for each image, and it is what makes a corpus row
// citable and supersedable; an empty one costs both. It arrives as the
// link that was fetched and is stored canonical (util_url_canon), which
// is what makes those two properties survive a page reachable by more
// than one spelling.
//
// Returns SUCCESS iff a NEW chunk row landed, FAIL otherwise. Since
// OBS-16 a digest this corpus already holds byte-for-byte is one of the
// FAIL cases: it is neither an ingest nor an error, and the one caller
// (acq_reactive_digest_done) does the same nothing for both. The
// reactive caller uses that signal to bump its per-ctx ingest count
// only when the insert actually took effect (preserves the pre-seam
// invariant).
bool
acq_ingest_digest_result(const char *bot_name, const char *topic_name,
    const char *subject, const char *dest_corpus, bool is_proactive,
    const acquire_digest_response_t *resp,
    const acq_image_extract_t *images, size_t n_images,
    const char *page_label, const char *page_url, time_t published)
{
  const char          *mode;
  char                 canon[KNOWLEDGE_IMAGE_URL_SZ];
  char                 section[KNOWLEDGE_SECTION_SZ];
  knowledge_chunk_rc_t rc;
  int64_t              id;
  uint32_t             gone;

  mode = is_proactive ? "proactive" : "reactive";

  // What the page was fetched from is a link; what names it is the
  // canonical form of that link. Search engines answer for one page
  // with several — en.m.wikipedia.org beside en.wikipedia.org, `%27`
  // beside `'` — and each spelling was a row of its own that neither
  // the dedup key nor the supersede below could ever match. Only the
  // row's identity is canonicalized; the fetch used the URL as given.
  util_url_canon(page_url != NULL ? page_url : "", canon, sizeof(canon));

  // The heading labels the page, never the errand that reached it. A
  // caller passes a label only where it has one belonging to the page
  // itself — the feed's item title — because the heading is the other
  // half of what the supersede below matches on, and the SXNG paths'
  // `subject` is a noun phrase lifted from whichever chat line
  // triggered the fetch. One page found from three conversations wore
  // three headings and collapsed onto none of them.
  if(page_label != NULL && page_label[0] != '\0')
    snprintf(section, sizeof(section), "%s: %s", topic_name, page_label);

  else
    strlcpy(section, topic_name, sizeof(section));

  id = 0;

  // The page's URL is the chunk's provenance, and it is the axis that
  // separates a re-digest from new content: two digests of one URL are
  // the same page reworded, two digests under one section_heading with
  // different URLs are different sites. Passing NULL here left every
  // acquired row anonymous and both distinctions unmakeable.
  rc = knowledge_insert_chunk(dest_corpus, canon, section,
      resp->summary, published, &id);

  if(rc == KNOWLEDGE_CHUNK_FAILED)
  {
    clam(CLAM_WARN, ACQUIRE_CTX,
        "%s: knowledge_insert_chunk failed corpus='%s' bot=%s topic=%s",
        mode, dest_corpus, bot_name, topic_name);
    return(FAIL);
  }

  // The acquisition engine writes one chunk per page, which is the
  // invariant knowledge_page_supersede acts on; claim it before asking
  // for the collapse, so a corpus this engine has never written cannot
  // lose a row to it.
  knowledge_corpus_mark_page_chunked(dest_corpus);

  // This digest is now the corpus's answer for this page, so the
  // digests it replaces go. Runs on the duplicate path too: an
  // unchanged page still supersedes whatever older wording of itself
  // the corpus is holding, which is how a corpus that has been
  // accumulating converges instead of merely stopping.
  gone = knowledge_page_supersede(dest_corpus, canon, section, id);

  if(gone > 0)
    clam(CLAM_INFO, ACQUIRE_CTX,
        "%s superseded %u older digest%s of page '%s' (chunk=%ld)",
        mode, gone, gone == 1 ? "" : "s", canon, (long)id);

  // A digest this corpus already holds, byte for byte. Not an ingest
  // and not a failure: the images are already on the row that is
  // already there, and the volunteer consumer was told about it the
  // first time. Nothing downstream should run twice.
  if(rc != KNOWLEDGE_CHUNK_INSERTED)
  {
    knowledge_chunk_touch(id);

    if(rc == KNOWLEDGE_CHUNK_UNEMBEDDED)
      knowledge_chunk_embed(dest_corpus, id, resp->summary, NULL, NULL);

    clam(CLAM_INFO, ACQUIRE_CTX,
        "%s duplicate bot=%s topic=%s subject='%s' chunk=%ld%s",
        mode, bot_name, topic_name, subject, (long)id,
        rc == KNOWLEDGE_CHUNK_UNEMBEDDED ? " (re-embedding)" : "");
    return(FAIL);
  }

  {
    acq_notice_t *n = NULL;

    pthread_mutex_lock(&acquire_stat_mutex);
    acquire_stats.total_ingested++;
    pthread_mutex_unlock(&acquire_stat_mutex);

    clam(CLAM_INFO, ACQUIRE_CTX,
        "%s ingested bot=%s topic=%s subject='%s' chunk=%ld relevance=%u",
        mode, bot_name, topic_name, subject,
        (long)id, resp->relevance);

    // I1 — attach harvested images to the freshly-inserted chunk. Each
    // failure is logged but non-fatal: the chunk landed, which is the
    // primary objective. `subject` is the resolved subject (person /
    // thing / topic), not the keyword CSV.
    for(size_t i = 0; i < n_images; i++)
    {
      const acq_image_extract_t *img = &images[i];

      if(knowledge_insert_image(id, img->url, canon,
            img->caption, subject,
            img->width_px, img->height_px) != SUCCESS)
        clam(CLAM_DEBUG, ACQUIRE_CTX,
            "image insert failed chunk=%ld url='%s'",
            (long)id, img->url);
    }

    // V1 — notify the post-ingest consumer (chatbot volunteer module),
    // unless this replaced an older digest of the same page: an update is
    // not news, and telling it as news is how a bot repeats itself. The
    // notice waits for the vector, because the consumer compares it with
    // what it has already said; told any sooner, it finds none.
    if(gone == 0)
    {
      n = mem_alloc(ACQUIRE_CTX, "notice", sizeof(*n));
      memset(n, 0, sizeof(*n));

      strlcpy(n->bot_name,   bot_name,   sizeof(n->bot_name));
      strlcpy(n->topic_name, topic_name, sizeof(n->topic_name));
      strlcpy(n->subject,    subject,    sizeof(n->subject));
      n->relevance = resp->relevance;
      n->mode      = is_proactive
          ? ACQUIRE_INGEST_PROACTIVE : ACQUIRE_INGEST_REACTIVE;

      n->chunk.id        = id;
      n->chunk.created   = time(NULL);
      n->chunk.published = published;
      strlcpy(n->chunk.corpus, dest_corpus, sizeof(n->chunk.corpus));
      strlcpy(n->chunk.source_url, canon, sizeof(n->chunk.source_url));
      strlcpy(n->chunk.section_heading, section,
          sizeof(n->chunk.section_heading));
      strlcpy(n->chunk.text, resp->summary, sizeof(n->chunk.text));
    }

    knowledge_chunk_embed(dest_corpus, id, resp->summary,
        n != NULL ? acq_notice_fire : NULL, n);
  }

  return(SUCCESS);
}

static void
acq_reactive_digest_done(const acquire_digest_response_t *resp)
{
  acq_source_ctx_t   *src = (acq_source_ctx_t *)resp->user_data;
  acq_job_ctx_t *ctx = src->parent;

  uint32_t threshold;
  if(!resp->ok || resp->summary == NULL || resp->summary[0] == '\0')
  {
    acq_source_release(src);
    return;
  }

  pthread_mutex_lock(&acquire_cfg_mutex);
  threshold = acquire_cfg.relevance_threshold;
  pthread_mutex_unlock(&acquire_cfg_mutex);

  if(resp->relevance < threshold)
  {
    clam(CLAM_DEBUG, ACQUIRE_CTX,
        "%s relevance=%u below threshold=%u bot=%s topic=%s",
        acq_ctx_mode(ctx), resp->relevance, threshold, ctx->bot_name,
        ctx->topic_name);

    pthread_mutex_lock(&acquire_stat_mutex);
    acquire_stats.total_low_relevance++;
    pthread_mutex_unlock(&acquire_stat_mutex);

    acq_source_release(src);
    return;
  }

  if(ctx->dest_corpus[0] == '\0')
  {
    clam(CLAM_WARN, ACQUIRE_CTX,
        "%s: no dest_corpus for bot=%s; dropping ingest",
        acq_ctx_mode(ctx), ctx->bot_name);
    acq_source_release(src);
    return;
  }

  if(acq_ingest_digest_result(ctx->bot_name, ctx->topic_name, ctx->subject,
      ctx->dest_corpus, ctx->is_proactive, resp,
      src->images, src->n_images, NULL, src->page_url,
      src->published) == SUCCESS)
  {
    pthread_mutex_lock(&ctx->lock);
    ctx->n_inserted++;
    pthread_mutex_unlock(&ctx->lock);
  }

  acq_source_release(src);
}

static void
acq_reactive_sxng_done(const sxng_response_t *resp)
{
  acq_job_ctx_t *ctx = (acq_job_ctx_t *)resp->user_data;
  acq_results_t *res;

  if(!resp->ok || resp->n_results == 0)
  {
    clam(CLAM_DEBUG, ACQUIRE_CTX,
        "%s search empty bot=%s topic=%s subject='%s' err='%s'",
        acq_ctx_mode(ctx), ctx->bot_name, ctx->topic_name, ctx->subject,
        resp->error != NULL ? resp->error : "(no-results)");

    // No per-result callbacks will fire; free directly.
    pthread_mutex_destroy(&ctx->lock);
    mem_free(ctx);
    return;
  }

  res = mem_alloc(ACQUIRE_CTX, "search_results",
      sizeof(*res) + resp->n_results * sizeof(res->url[0]));
  res->job = ctx;
  res->n   = resp->n_results;

  for(size_t i = 0; i < res->n; i++)
    strlcpy(res->url[i], resp->results[i].url, sizeof(res->url[i]));

  inf_work_submit(INF_WORK_STORE, acq_reactive_take_results, res);
}

// Worker half of a search: choose the pages worth reading, fetch them.
static void
acq_reactive_take_results(void *arg)
{
  acq_results_t *res = arg;
  acq_job_ctx_t *ctx = res->job;

  uint32_t cap;
  size_t   take;
  size_t   pick[SXNG_MAX_RESULTS];
  uint64_t n_skip    = 0;
  uint64_t n_rule    = 0;
  uint64_t n_learned = 0;

  pthread_mutex_lock(&acquire_cfg_mutex);
  cap = acquire_cfg.max_sources_per_query;
  pthread_mutex_unlock(&acquire_cfg_mutex);

  // Mirror the per-topic override applied at search submit time; keeps
  // the post-result walk in sync with the requested result count.
  if(ctx->topic_max_sources > 0)
    cap = ctx->topic_max_sources;

  // Take the first `cap` results that are new to the corpus and that the
  // skip predicate lets through. The search asked for
  // ACQUIRE_SKIP_HEADROOM more than `cap`, so a skip hands its slot to
  // the next result instead of costing the job one.
  take = 0;

  for(size_t i = 0; i < res->n && i < SXNG_MAX_RESULTS
      && take < cap; i++)
  {
    const char *url = res->url[i];
    acq_skip_t  why;

    if(url[0] == '\0')
      continue;

    why = acq_skip_check(url);

    if(why == ACQ_SKIP_NONE && !acq_page_is_stored(ctx->dest_corpus,
        ctx->bot_name, ctx->topic_name, url))
    {
      pick[take++] = i;
      continue;
    }

    n_skip++;

    if(why == ACQ_SKIP_NONE)
      continue;                   // stored: counted and logged there

    if(why == ACQ_SKIP_RULE)
      n_rule++;

    else if(why == ACQ_SKIP_LEARNED)
      n_learned++;

    clam(CLAM_DEBUG, ACQUIRE_CTX,
        "%s skip bot=%s topic=%s reason=%s url='%s'",
        acq_ctx_mode(ctx), ctx->bot_name, ctx->topic_name,
        why == ACQ_SKIP_RULE ? "rule"
            : why == ACQ_SKIP_LEARNED ? "learned" : "badurl", url);
  }

  if(n_rule > 0 || n_learned > 0)
  {
    pthread_mutex_lock(&acquire_stat_mutex);
    acquire_stats.total_skip_rule    += n_rule;
    acquire_stats.total_skip_learned += n_learned;
    pthread_mutex_unlock(&acquire_stat_mutex);
  }

  // Every result was skipped: the job still ran, so it ends through the
  // one terminal release — a proactive try is counted and logged even
  // when it yields nothing.
  if(take == 0 && n_skip > 0)
  {
    pthread_mutex_lock(&ctx->lock);
    ctx->pending_sources = 1;
    pthread_mutex_unlock(&ctx->lock);
    acq_job_release_source(ctx);
    mem_free(res);
    return;
  }

  if(take == 0)
  {
    pthread_mutex_destroy(&ctx->lock);
    mem_free(ctx);
    mem_free(res);
    return;
  }

  // Reserve a refcount per source BEFORE kicking off any curl_get —
  // otherwise an early failure could drop the count to zero and free
  // the ctx before we've queued the rest.
  pthread_mutex_lock(&ctx->lock);
  ctx->pending_sources = (uint32_t)take;
  pthread_mutex_unlock(&ctx->lock);

  for(size_t k = 0; k < take; k++)
  {
    const char *url = res->url[pick[k]];

    acq_source_ctx_t *src;

    // I1 — wrap the parent ctx in a per-source ctx so curl_done and
    // digest_done can carry image-extractor state without touching
    // the shared parent's layout.
    src = mem_alloc(ACQUIRE_CTX, "reactive_source",
        sizeof(*src));

    memset(src, 0, sizeof(*src));
    src->parent = ctx;

    // sxng url buffers (2048) are larger than our page_url slot (1024);
    // bound-copy through a local so -Wformat-truncation stays silent.
    {
      size_t ulen = strnlen(url, sizeof(src->page_url) - 1);

      memcpy(src->page_url, url, ulen);
      src->page_url[ulen] = '\0';
    }

    {
      curl_request_t *cr = curl_request_create(CURL_METHOD_GET, url,
          acq_reactive_curl_done, src);

      if(cr == NULL)
      {
        clam(CLAM_WARN, ACQUIRE_CTX,
            "%s: curl_request_create failed url='%s'",
            acq_ctx_mode(ctx), url);
        mem_free(src);
        acq_job_release_source(ctx);
        continue;
      }

      // This is a page fetch like any other, and until 2026-08-31 it
      // was the only one in the tree that sent no headers at all —
      // a Chrome User-Agent off `core.curl.user_agent` with no Fetch
      // Metadata behind it, which is the shape a WAF refuses.
      knowledge_fetch_nav_headers(cr);

      (void)curl_request_set_prio(cr, CURL_PRIO_BULK);

      if(curl_request_submit(cr) != SUCCESS)
      {
        clam(CLAM_WARN, ACQUIRE_CTX,
            "%s: curl_request_submit failed url='%s'",
            acq_ctx_mode(ctx), url);
        mem_free(src);
        acq_job_release_source(ctx);
        continue;
      }
    }

  }

  // `ctx` may already be gone: each source's release counts it down.
  mem_free(res);
}

// Allocate + populate a job ctx. Takes a read-locked snapshot of the
// topic; caller holds acquire_entries_lock.
//
// Both firing paths land here on purpose. They used to keep a builder
// each, and the proactive copy silently omitted `category` — so every
// scheduled run searched SXNG_CAT_GENERAL whatever the topic declared,
// and a `"category": "news"` topic was fed encyclopedia entries and news
// front pages for as long as it ran. One builder is what stops the next
// field going the same way.
//
// `query` is the proactive picker's already-chosen text; NULL derives it
// from the topic's template against `subject`.
static acq_job_ctx_t *
acq_job_ctx_build(const acquire_bot_entry_t *e, const acquire_topic_t *t,
    const char *subject, const char *query, bool is_proactive)
{
  acq_job_ctx_t *ctx = mem_alloc(ACQUIRE_CTX,
      is_proactive ? "proactive_ctx" : "reactive_ctx", sizeof(*ctx));

  memset(ctx, 0, sizeof(*ctx));
  pthread_mutex_init(&ctx->lock, NULL);

  snprintf(ctx->bot_name,    sizeof(ctx->bot_name),    "%s", e->name);
  snprintf(ctx->topic_name,  sizeof(ctx->topic_name),  "%s", t->name);
  snprintf(ctx->subject,     sizeof(ctx->subject),     "%s", subject);
  snprintf(ctx->dest_corpus, sizeof(ctx->dest_corpus), "%s", e->dest_corpus);

  acq_build_keywords_csv(t, ctx->keywords_csv, sizeof(ctx->keywords_csv));

  if(query != NULL)
    snprintf(ctx->query, sizeof(ctx->query), "%s", query);
  else
    acq_build_query(t, subject, ctx->query, sizeof(ctx->query));

  ctx->category          = sxng_category_from_name(t->category);
  ctx->topic_max_sources = t->max_sources;
  ctx->encyclopedic      = t->encyclopedic;
  ctx->is_proactive      = is_proactive;

  return(ctx);
}

// Process exactly one dequeued reactive job. Runs on the tick thread.
// All downstream work is async; this function returns promptly.
static void
acq_reactive_process_one(acquire_bot_entry_t *e,
    const acquire_reactive_job_t *job)
{
  const acquire_topic_t *t_ref;
  uint32_t max_per_hour;
  acq_job_ctx_t    *ctx;
  pthread_mutex_lock(&acquire_stat_mutex);
  acquire_stats.total_reactive_drained++;
  pthread_mutex_unlock(&acquire_stat_mutex);

  // Snapshot everything we need from the topic registry under a read
  // lock; once we kick the async chain we release the lock cleanly.
  ctx = NULL;

  pthread_rwlock_rdlock(&acquire_entries_lock);

  t_ref = acquire_find_topic(e, job->topic_name);

  if(t_ref == NULL)
  {
    pthread_rwlock_unlock(&acquire_entries_lock);
    clam(CLAM_DEBUG, ACQUIRE_CTX,
        "reactive: topic '%s' vanished before tick bot=%s — dropping",
        job->topic_name, e->name);
    return;
  }

  // Rate-limit before building the heavy ctx.
  pthread_mutex_lock(&acquire_cfg_mutex);
  max_per_hour = acquire_cfg.max_reactive_per_hour;
  pthread_mutex_unlock(&acquire_cfg_mutex);

  if(acquire_rate_exceeded(e, t_ref->name, max_per_hour))
  {
    pthread_rwlock_unlock(&acquire_entries_lock);

    pthread_mutex_lock(&acquire_stat_mutex);
    acquire_stats.total_reactive_rate_drops++;
    pthread_mutex_unlock(&acquire_stat_mutex);

    clam(CLAM_DEBUG, ACQUIRE_CTX,
        "reactive rate-limited bot=%s topic=%s (max=%u/hour) — dropping",
        e->name, job->topic_name, max_per_hour);
    return;
  }

  ctx = acq_job_ctx_build(e, t_ref, job->subject, NULL, false);

  pthread_rwlock_unlock(&acquire_entries_lock);

  acq_job_dispatch(ctx);
}

// Proactive path (A7) — picks one topic per tick by weighted-random
// selection over `topic->proactive_weight`, then dispatches through the
// same SXNG → fetch → digest → ingest chain as reactive. Weight=0
// topics never fire. Topics without a concrete `query` string are
// skipped (proactive runs use `topic->query` verbatim — no `{subject}`
// substitution, no celeb gate).

// Weighted-random topic pick. Returns NULL if the bot has no topics,
// or if every topic has proactive_weight==0 (e.g. the bot is
// reactive-only). Caller holds acquire_entries_lock (rdlock or wrlock).
static const acquire_topic_t *
acq_proactive_pick_topic(const acquire_bot_entry_t *e, size_t *out_idx)
{
  uint32_t total;
  uint32_t roll;
  uint32_t acc;
  if(e->n_topics == 0)
    return(NULL);

  // Sum weights. Overflow is unreachable: n_topics is personality-capped
  // and weights are bounded 0..100, so the sum fits comfortably in
  // uint32_t (and even in int for util_rand).
  total = 0;

  for(size_t i = 0; i < e->n_topics; i++)
    total += e->topics[i].proactive_weight;

  if(total == 0)
    return(NULL);

  // util_rand(upper) returns [0, upper); treat the roll as a position
  // in the cumulative weight distribution.
  roll = (uint32_t)util_rand((int)total);
  acc = 0;

  for(size_t i = 0; i < e->n_topics; i++)
  {
    uint32_t w = e->topics[i].proactive_weight;

    if(w == 0)
      continue;

    acc += w;

    if(roll < acc)
    {
      if(out_idx != NULL)
        *out_idx = i;

      return(&e->topics[i]);
    }
  }

  // Unreachable unless every weight dropped to 0 between the sum and
  // the walk — treat as "skip".
  return(NULL);
}

// Fire one proactive query for an already-resolved topic. Caller holds
// acquire_entries_lock (rdlock); this function releases the lock
// unconditionally before returning.
//
// Shared between the tick dispatcher (which picks the topic via weighted
// random) and /acquire trigger (which looks the topic up by name). The
// behavior from rate-limit through async dispatch is byte-identical
// across both entry points.
//
// If out_query is non-NULL and the dispatch succeeds or is declined for
// NO_QUERY, the chosen (or attempted-but-empty) query text is copied
// into it — useful for the admin reply. `out_query_sz` is the buffer
// size; the result is always NUL-terminated.
acq_proactive_result_t
acq_proactive_fire_locked(acquire_bot_entry_t *e, size_t topic_idx,
    char *out_query, size_t out_query_sz)
{
  const acquire_topic_t *t = &e->topics[topic_idx];

  uint32_t max_per_hour;
  acq_job_ctx_t *ctx;

  if(out_query != NULL && out_query_sz > 0)
    out_query[0] = '\0';

  // Rate-limit check shares the reactive limiter — a proactive fire
  // that exceeds the hourly cap is skipped just like a reactive one.
  pthread_mutex_lock(&acquire_cfg_mutex);
  max_per_hour = acquire_cfg.max_reactive_per_hour;
  pthread_mutex_unlock(&acquire_cfg_mutex);

  if(acquire_rate_exceeded(e, t->name, max_per_hour))
  {
    pthread_rwlock_unlock(&acquire_entries_lock);
    clam(CLAM_DEBUG, ACQUIRE_CTX,
        "proactive rate-limited bot=%s topic=%s (max=%u/hour) — skipping",
        e->name, t->name, max_per_hour);
    return(ACQ_PROACTIVE_RATE_LIMITED);
  }

  // A topic with no search string cannot fire proactively. The parser
  // fills `query` from the required `topic` key, so this is a topic
  // that reached us from somewhere else.
  if(t->query[0] == '\0')
  {
    pthread_rwlock_unlock(&acquire_entries_lock);
    clam(CLAM_DEBUG, ACQUIRE_CTX,
        "proactive skip bot=%s topic=%s: no query text",
        e->name, t->name);
    return(ACQ_PROACTIVE_NO_QUERY);
  }

  // Build the ctx. Subject = topic name: a scheduled run has no chat
  // line to lift one from, and it is what any image harvested off the
  // page is filed under.
  ctx = acq_job_ctx_build(e, t, t->name, t->query, true);

  if(out_query != NULL && out_query_sz > 0)
    strlcpy(out_query, t->query, out_query_sz);

  pthread_rwlock_unlock(&acquire_entries_lock);

  clam(CLAM_DEBUG, ACQUIRE_CTX,
      "proactive fire bot=%s topic=%s query='%s'",
      ctx->bot_name, ctx->topic_name, ctx->query);

  // Spec defers the celeb gate for proactive runs (no {subject}
  // substitution, so the query text is author-controlled). Straight
  // to the source list.
  acq_job_dispatch(ctx);
  return(ACQ_PROACTIVE_OK);
}

// Per-tick proactive dispatcher. Runs inline on the tick thread;
// everything after acq_reactive_start_search is async. Thin wrapper
// around acq_proactive_fire_locked: pick a topic via weighted-random,
// then dispatch. /acquire trigger (A9) takes the name-lookup path
// but ends at the same helper.
static void
acq_proactive_process(acquire_bot_entry_t *e)
{
  size_t                  topic_idx;
  const acquire_topic_t  *t;
  pthread_rwlock_rdlock(&acquire_entries_lock);

  topic_idx = 0;
  t = acq_proactive_pick_topic(e, &topic_idx);

  if(t == NULL)
  {
    pthread_rwlock_unlock(&acquire_entries_lock);
    return;
  }

  (void)acq_proactive_fire_locked(e, topic_idx, NULL, 0);
}

// A6R — on-demand reactive drain (kick).
//
// The periodic tick still runs on its 600 s cadence as a proactive
// driver and a safety net. For latency we also kick a one-shot drain
// task whenever a chat observer enqueues a reactive job: that task
// fires after ACQUIRE_KICK_DELAY_MS and drains the per-bot ring
// through the same pipeline the periodic tick uses, without the
// proactive half. The kick is dedup'd per-bot via `e->kick_pending`
// so a burst of matches produces at most one drain in flight.

static void
acq_bot_kick_drain(task_t *t)
{
  acquire_bot_entry_t *e = (acquire_bot_entry_t *)t->data;

  // Clear the pending flag first so a fresh enqueue landing while we
  // run can schedule the next kick instead of silently coalescing
  // into a drain that's already past its ring-pop phase.
  bool active;
  bool     enabled;
  uint32_t max_reactive_per_tick;
  pthread_rwlock_wrlock(&acquire_entries_lock);
  e->kick_pending = false;
  active = e->active;
  pthread_rwlock_unlock(&acquire_entries_lock);

  pthread_mutex_lock(&acquire_cfg_mutex);
  enabled = acquire_cfg.enabled;
  max_reactive_per_tick = acquire_cfg.max_reactive_per_tick;
  pthread_mutex_unlock(&acquire_cfg_mutex);

  if(!enabled || !active)
  {
    t->state = TASK_ENDED;
    return;
  }

  for(uint32_t i = 0; i < max_reactive_per_tick; i++)
  {
    acquire_reactive_job_t job;

    if(!acquire_ring_pop(e, &job))
      break;

    acq_reactive_process_one(e, &job);
  }

  clam(CLAM_DEBUG2, ACQUIRE_CTX,
      "kick drain bot=%s (max=%u)", e->name, max_reactive_per_tick);

  t->state = TASK_ENDED;
}

void
acq_bot_kick_submit_deferred(acquire_bot_entry_t *e)
{
  bool need_submit;
  char tname[TASK_NAME_SZ];
  task_handle_t t;
  if(!acquire_ready || e == NULL)
    return;

  need_submit = false;

  pthread_rwlock_wrlock(&acquire_entries_lock);
  if(e->active && !e->kick_pending)
  {
    e->kick_pending = true;
    need_submit     = true;
  }
  pthread_rwlock_unlock(&acquire_entries_lock);

  if(!need_submit)
    return;

  pthread_mutex_lock(&acquire_stat_mutex);
  acquire_stats.total_reactive_kicks++;
  pthread_mutex_unlock(&acquire_stat_mutex);

  // TASK_NAME_SZ is small (40); clamp the bot-name slice via the
  // printf precision so truncation is explicit and the compiler's
  // -Wformat-truncation heuristic stays quiet.

  snprintf(tname, sizeof(tname), "acq:kick:%.24s", e->name);

  t = task_add_deferred(tname, TASK_ANY, 200,
      ACQUIRE_KICK_DELAY_MS, acq_bot_kick_drain, e);

  if(t == TASK_HANDLE_NONE)
  {
    // Submit failure: roll back the flag so a later enqueue can try
    // again. Rare path — task_add_deferred failures mean pool is tearing
    // down, in which case the periodic tick safety net picks up the
    // stranded ring entries on its next fire.
    pthread_rwlock_wrlock(&acquire_entries_lock);
    e->kick_pending = false;
    pthread_rwlock_unlock(&acquire_entries_lock);

    clam(CLAM_WARN, ACQUIRE_CTX,
        "kick submit failed bot=%s — falling back to periodic tick",
        e->name);
  }
}

// Per-bot periodic tick (A6 drained reactive jobs; A7 appends one
// proactive query per tick through the same async chain.)

void
acquire_bot_tick(task_t *t)
{
  acquire_bot_entry_t *e = (acquire_bot_entry_t *)t->data;

  bool     enabled;
  bool    active;
  uint32_t tick_cadence_secs;
  size_t  n_topics;
  uint32_t max_reactive_per_tick;
  pthread_mutex_lock(&acquire_cfg_mutex);
  enabled = acquire_cfg.enabled;
  tick_cadence_secs = acquire_cfg.tick_cadence_secs;
  max_reactive_per_tick = acquire_cfg.max_reactive_per_tick;
  pthread_mutex_unlock(&acquire_cfg_mutex);

  // Pick up any live changes to the cadence KV on the next fire. The
  // task subsystem reads `interval_ms` every time a periodic task
  // finishes, so mutating it here is the blessed path for runtime
  // cadence changes (no respawn needed).
  t->interval_ms = tick_cadence_secs * 1000;

  pthread_rwlock_rdlock(&acquire_entries_lock);
  active = e->active;
  n_topics = e->n_topics;
  pthread_rwlock_unlock(&acquire_entries_lock);

  if(!enabled || !active)
  {
    t->state = TASK_ENDED;
    return;
  }

  e->tick_count++;

  pthread_mutex_lock(&acquire_stat_mutex);
  acquire_stats.total_ticks++;
  pthread_mutex_unlock(&acquire_stat_mutex);

  // 1. Drain up to N reactive jobs through the full pipeline.
  for(uint32_t i = 0; i < max_reactive_per_tick; i++)
  {
    acquire_reactive_job_t job;

    if(!acquire_ring_pop(e, &job))
      break;

    acq_reactive_process_one(e, &job);
  }

  // 2. At most one proactive query per tick — weighted-random topic
  //    pick, shared rate limiter, dispatched through the same async
  //    chain as reactive. No-op for bots with zero topics or when
  //    every topic's proactive_weight is 0 (reactive-only bots).
  acq_proactive_process(e);

  // 3. At most one due personality-declared feed fetch per tick.
  //    No-op when acquire.sources_enabled=false or the bot has no
  //    feeds attached.
  acq_feeds_tick(e);

  clam(CLAM_DEBUG2, ACQUIRE_CTX,
      "tick bot=%s tick=%u topics=%zu",
      e->name, e->tick_count, n_topics);

  t->state = TASK_ENDED;
}
