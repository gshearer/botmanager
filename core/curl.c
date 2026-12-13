// botmanager — MIT
// libcurl multi-handle wrapper and HTTP request helpers.
#define CURL_INTERNAL
#include "curl.h"

#include <arpa/inet.h>
#include <inttypes.h>

// Submit-queue priority helpers

// Map a curl_prio_t value to its sub-queue index. Index 0 drains
// first; higher indices drain later. The defensive default keeps the
// drain loop safe even if a request somehow carries an unknown enum
// value — the public setter is the gate that rejects unknowns.
static uint32_t
curl_prio_to_idx(curl_prio_t p)
{
  switch(p)
  {
    case CURL_PRIO_TRANSACTIONAL: return(0);
    case CURL_PRIO_NORMAL:        return(1);
    case CURL_PRIO_BULK:          return(2);
    default:                      return(1);
  }
}

// Hash of a URL's authority. Two hosts that collide share a cap, which
// costs a wait and nothing else.
static uint32_t
curl_host_key(const char *url)
{
  const char *host = strstr(url, "://");
  char        authority[256];

  host = host != NULL ? host + 3 : url;
  snprintf(authority, sizeof(authority), "%.*s",
      (int)strcspn(host, "/?#"), host);

  return(util_fnv1a_ci(authority));
}

// Is this request's host already running all the transfers it may? Multi
// loop only: it reads the in-flight list, which no other thread writes.
static bool
curl_host_full(const curl_request_t *req)
{
  uint32_t cap = curl_cfg.max_host_conns;
  uint32_t n   = 0;

  for(const curl_request_t *a = curl_active_head; a != NULL; a = a->next)
    if(a->host_key == req->host_key)
      n++;

  return(cap != 0 && n >= cap);
}

// Are core.curl.max_active transfers already running? Multi loop only: no
// other thread writes the in-flight counters.
static bool
curl_at_capacity(void)
{
  uint32_t total = 0;

  for(uint32_t i = 0; i < CURL_PRIO__COUNT; i++)
    total += curl_active_qs[i];

  return(total >= curl_cfg.max_active);
}

// Has the submit queue no room for this request? Must be called with
// curl_submit_mutex held. TRANSACTIONAL always has room: a backlog of other
// work must not refuse an order, and the exchange limiter bounds how many
// of those there are.
static bool
curl_queue_full(const curl_request_t *req)
{
  return(req->prio != CURL_PRIO_TRANSACTIONAL
      && curl_submit_total >= curl_cfg.max_queued);
}

// Pop the first request that may start now, highest priority first and
// in order within one. Must be called with curl_submit_mutex held, on the
// multi loop. Returns NULL when nothing may.
//
// A request whose host is full stays here. libcurl would take it and hold
// it for a free connection, but it runs CONNECTTIMEOUT over that wait, so
// the ninth slow request to one host failed after ten seconds without
// having been sent. TRANSACTIONAL is never held: an order goes to libcurl
// at once, which can put it on an HTTP/2 connection already open.
static curl_request_t *
curl_submit_pop_ready(void)
{
  const bool full = curl_at_capacity();

  for(uint32_t i = 0; i < CURL_PRIO__COUNT; i++)
  {
    curl_submit_q_t *q    = &curl_submit_qs[i];
    curl_request_t  *prev = NULL;

    for(curl_request_t *r = q->head; r != NULL; prev = r, r = r->next)
    {
      if(r->prio != CURL_PRIO_TRANSACTIONAL && (full || curl_host_full(r)))
        continue;

      if(prev == NULL)
        q->head = r->next;

      else
        prev->next = r->next;

      if(q->tail == r)
        q->tail = prev;

      q->count--;
      curl_submit_total--;

      r->next = NULL;
      return(r);
    }
  }

  return(NULL);
}

// Request freelist helpers

static curl_request_t *
curl_req_alloc(void)
{
  curl_request_t *req = NULL;
  uint64_t        id;

  pthread_mutex_lock(&curl_req_mutex);

  if(curl_req_free != NULL)
  {
    req = curl_req_free;
    curl_req_free = req->next;
  }

  id = ++curl_req_next_id;

  pthread_mutex_unlock(&curl_req_mutex);

  if(req == NULL)
    req = mem_alloc("curl", "request", sizeof(*req));

  memset(req, 0, sizeof(*req));
  req->id = id;

  return(req);
}

// Release a request: free owned memory and return to the freelist.
// req: request to release (must not be NULL)
static void
curl_request_release(curl_request_t *req)
{
  curl_hdr_t *hdr;

  // Free heap-allocated fields.
  if(req->req_body != NULL)
  {
    mem_free(req->req_body);
    req->req_body = NULL;
  }

  if(req->resp_body != NULL)
  {
    mem_free(req->resp_body);
    req->resp_body = NULL;
  }

  // Free custom header list.
  hdr = req->headers;
  while(hdr != NULL)
  {
    curl_hdr_t *next = hdr->next;

    mem_free(hdr->value);
    mem_free(hdr);
    hdr = next;
  }

  // Free curl_slist (built at submit time).
  if(req->curl_headers != NULL)
  {
    curl_slist_free_all(req->curl_headers);
    req->curl_headers = NULL;
  }

  req->headers      = NULL;
  req->easy         = NULL;
  req->resp_body_len = 0;
  req->resp_body_cap = 0;

  // Return to freelist.
  pthread_mutex_lock(&curl_req_mutex);
  req->next = curl_req_free;
  curl_req_free = req;
  pthread_mutex_unlock(&curl_req_mutex);
}

// Header callback for libcurl. Captures ETag, Last-Modified and
// Set-Cookie unconditionally, plus whatever names the submitter asked
// for through curl_request_capture_header. libcurl delivers each
// header line including the trailing CRLF; the match is
// case-insensitive, the value is copied into the fixed request buffer
// (bounded, NUL-terminated, CRLF-trimmed).
//
// Set-Cookie is handled differently from the other two: it may appear
// many times in one response, so each line contributes its cookie-pair
// (everything before the first ';' -- attributes are never sent back)
// to a "a=1; b=2" accumulation that a caller can hand straight to
// curl_request_add_header as a Cookie: header. Once the buffer is full
// further pairs are dropped rather than truncated mid-pair.
static size_t
curl_header_cb(char *buf, size_t size, size_t nitems, void *userdata)
{
  curl_request_t *req;
  size_t total;

  req   = (curl_request_t *)userdata;
  total = size * nitems;

  // Ignore empty lines, status lines, and anything short of "X: v".
  if(total < 4)
    return(total);

  // Match header name prefix case-insensitively; locate the colon and
  // skip linear whitespace after it.
  {
    size_t name_len;
    char  *dst;
    size_t dst_cap;
    size_t  i;
    size_t  vstart;
    size_t  vend;
    uint8_t slot;
    bool    cookie = false;

    if(strncasecmp(buf, "ETag:", 5) == 0)
    {
      name_len = 5;
      dst      = req->resp_etag;
      dst_cap  = sizeof(req->resp_etag);
    }

    else if(strncasecmp(buf, "Last-Modified:", 14) == 0)
    {
      name_len = 14;
      dst      = req->resp_last_modified;
      dst_cap  = sizeof(req->resp_last_modified);
    }

    else if(strncasecmp(buf, "Set-Cookie:", 11) == 0)
    {
      name_len = 11;
      dst      = req->resp_set_cookie;
      dst_cap  = sizeof(req->resp_set_cookie);
      cookie   = true;
    }

    // Not one of the three: fall through to the submitter's capture
    // set. A name matches when the line opens with it and the very
    // next byte is the colon — a prefix match would let "X-Utt-Seq"
    // swallow "X-Utt-Seq-Whatever".
    else
    {
      for(slot = 0; slot < req->capture_count; slot++)
      {
        size_t nlen = strnlen(req->captures[slot].name, CURL_CAPTURE_NAME_SZ);

        if(total > nlen && buf[nlen] == ':'
            && strncasecmp(buf, req->captures[slot].name, nlen) == 0)
          break;
      }

      if(slot == req->capture_count)
        return(total);

      name_len = strnlen(req->captures[slot].name, CURL_CAPTURE_NAME_SZ) + 1;
      dst      = req->captures[slot].value;
      dst_cap  = CURL_CAPTURE_VALUE_SZ;
    }

    // Skip leading whitespace after the colon.
    vstart = name_len;

    while(vstart < total && (buf[vstart] == ' ' || buf[vstart] == '\t'))
      vstart++;

    // Trim trailing CRLF + any trailing whitespace.
    vend = total;

    while(vend > vstart
        && (buf[vend - 1] == '\r' || buf[vend - 1] == '\n'
            || buf[vend - 1] == ' ' || buf[vend - 1] == '\t'))
      vend--;

    // Keep the cookie-pair only: everything from the first ';' on is
    // attributes we would never echo back.
    if(cookie)
    {
      size_t semi = vstart;

      while(semi < vend && buf[semi] != ';')
        semi++;

      vend = semi;

      while(vend > vstart && (buf[vend - 1] == ' ' || buf[vend - 1] == '\t'))
        vend--;
    }

    if(vend <= vstart)
      return(total);

    i = vend - vstart;

    // Repeating header: append "; pair", or drop it whole if it no
    // longer fits. Never a partial pair.
    if(cookie)
    {
      size_t have = strnlen(dst, dst_cap);
      size_t sep  = have > 0 ? 2 : 0;

      if(have + sep + i >= dst_cap)
        return(total);

      if(sep > 0)
        memcpy(dst + have, "; ", sep);

      memcpy(dst + have + sep, buf + vstart, i);
      dst[have + sep + i] = '\0';

      return(total);
    }

    if(i >= dst_cap)
      i = dst_cap - 1;

    memcpy(dst, buf + vstart, i);
    dst[i] = '\0';
  }

  return(total);
}

// Write callback for libcurl (accumulates response body)

// libcurl write callback: accumulates response body into req->resp_body.
// Enforces max_response_sz; returns 0 to abort if exceeded.
static size_t
curl_write_cb(char *ptr, size_t size, size_t nmemb, void *userdata)
{
  curl_request_t *req;
  size_t bytes;
  size_t needed;

  req = (curl_request_t *)userdata;
  bytes = size * nmemb;

  if(bytes == 0)
    return(0);

  // Deliver to streaming chunk callback before accumulation so the
  // callback sees the new bytes independent of the response buffer.
  if(req->chunk_cb != NULL)
  {
    curl_response_t partial;

    memset(&partial, 0, sizeof(partial));
    partial.request   = req;
    partial.status    = 0;   // not final yet
    partial.curl_code = 0;
    partial.error     = NULL;
    partial.user_data = req->cb_data;

    if(req->accumulate && req->resp_body != NULL)
    {
      partial.body     = req->resp_body;
      partial.body_len = req->resp_body_len;
    }

    if(req->easy != NULL)
    {
      char *ct = NULL;

      curl_easy_getinfo(req->easy, CURLINFO_CONTENT_TYPE, &ct);
      partial.content_type = ct;
    }

    req->chunk_cb(&partial, ptr, bytes, req->chunk_user);
  }

  // When accumulation is disabled, skip buffering and the size cap
  // entirely — chunk_cb is the sole data sink.
  if(!req->accumulate)
    return(bytes);

  // Enforce max response size.
  if(req->resp_body_len + bytes > curl_cfg.max_response_sz)
  {
    clam(CLAM_WARN, "curl", "%s: response exceeds max_response_sz (%u)",
        req->url, curl_cfg.max_response_sz);
    return(0);   // returning 0 aborts the transfer
  }

  // Grow buffer if needed (always keep room for NUL terminator).
  needed = req->resp_body_len + bytes + 1;
  if(needed > req->resp_body_cap)
  {
    size_t newcap;

    newcap = req->resp_body_cap;
    if(newcap == 0)
      newcap = CURL_RESP_INIT_CAP;

    while(newcap < needed)
      newcap *= 2;

    if(newcap > curl_cfg.max_response_sz + 1)
      newcap = curl_cfg.max_response_sz + 1;

    req->resp_body = mem_realloc(req->resp_body, newcap);
    req->resp_body_cap = newcap;
  }

  memcpy(req->resp_body + req->resp_body_len, ptr, bytes);
  req->resp_body_len += bytes;
  req->resp_body[req->resp_body_len] = '\0';

  return(bytes);
}

// Public request API

// Create a new HTTP request in CURL_REQ_CREATED state.
curl_request_t *
curl_request_create(curl_method_t method, const char *url,
    curl_done_cb_t cb, void *user_data)
{
  curl_request_t *req;

  if(url == NULL || cb == NULL)
    return(NULL);

  req = curl_req_alloc();
  req->method     = method;
  req->state      = CURL_REQ_CREATED;
  req->prio       = CURL_PRIO_NORMAL;
  req->cb         = cb;
  req->cb_data    = user_data;
  req->chunk_cb   = NULL;
  req->chunk_user = NULL;
  req->accumulate = true;
  req->follow_redirects = true;

  snprintf(req->url, sizeof(req->url), "%s", url);
  req->host_key = curl_host_key(req->url);

  {
    char safe[CURL_URL_SZ];

    clam(CLAM_DEBUG5, "curl", "create: %s",
        util_redact_url(url, safe, sizeof(safe)));
  }

  return(req);
}

// Attach a request body and optional Content-Type. Must be called
// before curl_request_submit(). Body data is copied internally.
// req: request handle (must be in CREATED state)
bool
curl_request_set_body(curl_request_t *req, const char *content_type,
    const char *body, size_t body_len)
{
  if(req == NULL || req->state != CURL_REQ_CREATED)
    return(FAIL);

  if(body != NULL && body_len > 0)
  {
    req->req_body = mem_alloc("curl", "req_body", body_len);
    memcpy(req->req_body, body, body_len);
    req->req_body_len = body_len;
  }

  if(content_type != NULL)
    snprintf(req->content_type, sizeof(req->content_type), "%s", content_type);

  return(SUCCESS);
}

// Prepend a custom header to the request's header list.
// May be called multiple times before submit.
// req: request handle (must be in CREATED state)
bool
curl_request_add_header(curl_request_t *req, const char *header)
{
  curl_hdr_t *hdr;

  if(req == NULL || header == NULL || req->state != CURL_REQ_CREATED)
    return(FAIL);

  hdr = mem_alloc("curl", "header", sizeof(*hdr));
  hdr->value = mem_strdup("curl", "hdr_val", header);
  hdr->next  = req->headers;
  req->headers = hdr;

  return(SUCCESS);
}

// Ask the transfer to retain one more response header for the
// completion callback. Registering the same name twice is idempotent
// rather than an error — it costs no slot and lets a caller assemble
// its capture list from several places without bookkeeping.
// req: request handle (must be in CREATED state)
bool
curl_request_capture_header(curl_request_t *req, const char *name)
{
  size_t nlen;

  if(req == NULL || name == NULL || req->state != CURL_REQ_CREATED)
    return(FAIL);

  nlen = strnlen(name, CURL_CAPTURE_NAME_SZ);

  // A colon in the name would never match: curl_header_cb splices one
  // in itself. Refuse rather than capture a header that cannot fire.
  if(nlen == 0 || nlen >= CURL_CAPTURE_NAME_SZ
      || memchr(name, ':', nlen) != NULL)
    return(FAIL);

  for(uint8_t i = 0; i < req->capture_count; i++)
    if(strncasecmp(req->captures[i].name, name, CURL_CAPTURE_NAME_SZ) == 0)
      return(SUCCESS);

  if(req->capture_count >= CURL_CAPTURE_MAX)
    return(FAIL);

  // The request came off the freelist zeroed, so the value buffer is
  // already the empty string that means "the server never sent it".
  memcpy(req->captures[req->capture_count].name, name, nlen + 1);
  req->capture_count++;

  return(SUCCESS);
}

// Read back a header captured by curl_request_capture_header. Safe on
// any response, including one whose request never asked for captures.
const char *
curl_response_header(const curl_response_t *resp, const char *name)
{
  const curl_request_t *req;

  if(resp == NULL || resp->request == NULL || name == NULL)
    return(NULL);

  req = resp->request;

  for(uint8_t i = 0; i < req->capture_count; i++)
    if(strncasecmp(req->captures[i].name, name, CURL_CAPTURE_NAME_SZ) == 0)
      return(req->captures[i].value[0] != '\0'
          ? req->captures[i].value : NULL);

  return(NULL);
}

// Set a per-request timeout, overriding the global KV default.
// req: request handle (must be in CREATED state)
bool
curl_request_set_timeout(curl_request_t *req, uint32_t timeout_secs)
{
  if(req == NULL || req->state != CURL_REQ_CREATED)
    return(FAIL);

  req->timeout_secs = timeout_secs;

  return(SUCCESS);
}

// Set a per-request idle timeout: abandon the transfer when it makes no
// progress for this long. Distinct from the total-transfer bound above.
// req: request handle (must be in CREATED state)
bool
curl_request_set_idle_timeout(curl_request_t *req, uint32_t idle_secs)
{
  if(req == NULL || req->state != CURL_REQ_CREATED)
    return(FAIL);

  req->idle_secs = idle_secs;

  return(SUCCESS);
}

// Set a per-request User-Agent, overriding the global KV default.
// req: request handle (must be in CREATED state)
bool
curl_request_set_user_agent(curl_request_t *req, const char *ua)
{
  if(req == NULL || req->state != CURL_REQ_CREATED)
    return(FAIL);

  if(ua != NULL)
    snprintf(req->user_agent, sizeof(req->user_agent), "%s", ua);
  else
    req->user_agent[0] = '\0';

  return(SUCCESS);
}

// Attach a streaming chunk callback. The done callback still fires at
// transfer end with final status; when accumulate is false, the done
// callback's body will be NULL and body_len 0.
// req: request handle (must be in CREATED state)
bool
curl_request_set_chunk_cb(curl_request_t *req,
    curl_chunk_cb_t cb, void *user_data)
{
  if(req == NULL || req->state != CURL_REQ_CREATED)
    return(FAIL);

  req->chunk_cb   = cb;
  req->chunk_user = user_data;

  return(SUCCESS);
}

// Toggle response body accumulation. Default true. Set false to skip
// growing resp_body; the chunk callback becomes the sole data sink and
// the max_response_sz cap no longer applies.
// req: request handle (must be in CREATED state)
bool
curl_request_set_accumulate(curl_request_t *req, bool accumulate)
{
  if(req == NULL || req->state != CURL_REQ_CREATED)
    return(FAIL);

  req->accumulate = accumulate;

  return(SUCCESS);
}

// Toggle following of HTTP Location: redirects. Default true.
// req: request handle (must be in CREATED state)
bool
curl_request_set_follow_redirects(curl_request_t *req, bool follow)
{
  if(req == NULL || req->state != CURL_REQ_CREATED)
    return(FAIL);

  req->follow_redirects = follow;

  return(SUCCESS);
}

// Refuse every connection that is not to a public address.
// req: request handle (must be in CREATED state)
bool
curl_request_set_public_only(curl_request_t *req)
{
  if(req == NULL || req->state != CURL_REQ_CREATED)
    return(FAIL);

  req->public_only = true;

  return(SUCCESS);
}

// Is this our own web server's HTTP port? From inside the LAN its public
// names resolve to a private address (split-horizon DNS), so without
// this a public-only request could not open a link to our own sites.
static bool
curl_is_web_server(const char *ip, int port)
{
  uint32_t       allowed = curl_cfg.web_server;
  struct in_addr a;

  if(allowed == 0 || ip == NULL || (port != 80 && port != 443))
    return(false);

  return(inet_pton(AF_INET, ip, &a) == 1 && ntohl(a.s_addr) == allowed);
}

// CURLOPT_PREREQFUNCTION: runs once a connection is up and before the
// request goes out on it — for every hop, and for a reused connection
// too — with the address it reached. That is after DNS, which is the
// point: a URL-shaped gate cannot see where a name points.
static int
curl_prereq_public_cb(void *clientp, char *conn_primary_ip,
    char *conn_local_ip, int conn_primary_port, int conn_local_port)
{
  curl_request_t *req = clientp;

  (void)conn_local_ip;
  (void)conn_local_port;

  if(util_ip_is_public(conn_primary_ip)
      || curl_is_web_server(conn_primary_ip, conn_primary_port))
    return(CURL_PREREQFUNC_OK);

  req->refused_address = true;

  clam(CLAM_WARN, "curl",
      "request %" PRIu64 " refused: connected to non-public %s:%d",
      req->id, conn_primary_ip != NULL ? conn_primary_ip : "(none)",
      conn_primary_port);

  return(CURL_PREREQFUNC_ABORT);
}

// Set the request's submit-queue priority. CREATED-state only; rejects
// any value not one of the named curl_prio_t constants so the drain
// loop never has to handle stray bytes.
// req: request handle (must be in CREATED state)
bool
curl_request_set_prio(curl_request_t *req, curl_prio_t prio)
{
  if(req == NULL || req->state != CURL_REQ_CREATED)
    return(FAIL);

  if(prio != CURL_PRIO_TRANSACTIONAL &&
     prio != CURL_PRIO_NORMAL &&
     prio != CURL_PRIO_BULK)
    return(FAIL);

  req->prio = prio;

  return(SUCCESS);
}

// Submit a request for async execution. Thread-safe. Ownership of
// req transfers to the curl subsystem; caller must not use it after.
// returns: SUCCESS or FAIL (not ready, queue full, or invalid state)
// req: request handle (must be in CREATED state)
bool
curl_request_submit(curl_request_t *req)
{
  if(req == NULL || req->state != CURL_REQ_CREATED)
    return(FAIL);

  if(!curl_ready)
  {
    clam(CLAM_WARN, "curl", "submit rejected: subsystem not ready");
    curl_request_release(req);
    return(FAIL);
  }

  if(curl_shutting_down)
  {
    clam(CLAM_WARN, "curl", "submit rejected: shutdown drain in progress");
    curl_request_release(req);
    return(FAIL);
  }

  pthread_mutex_lock(&curl_submit_mutex);

  if(curl_queue_full(req))
  {
    curl_submit_rejected++;
    pthread_mutex_unlock(&curl_submit_mutex);
    clam(CLAM_WARN, "curl", "submit rejected: queue full (%u)",
        curl_cfg.max_queued);
    curl_request_release(req);
    return(FAIL);
  }

  req->state = CURL_REQ_QUEUED;
  req->next  = NULL;

  {
    curl_submit_q_t *q = &curl_submit_qs[curl_prio_to_idx(req->prio)];

    if(q->tail != NULL)
      q->tail->next = req;
    else
      q->head = req;

    q->tail = req;
    q->count++;
    curl_submit_total++;

    if(curl_submit_total > curl_queued_peak)
      curl_queued_peak = curl_submit_total;
  }

  pthread_mutex_unlock(&curl_submit_mutex);

  // Wake the multi loop.
  util_evfd_wake(curl_wake_fd, "curl");

  return(SUCCESS);
}

uint64_t
curl_request_id(const curl_request_t *req)
{
  return(req != NULL ? req->id : 0);
}

bool
curl_request_abandon(curl_request_t *req)
{
  if(req == NULL || req->state != CURL_REQ_CREATED)
    return(FAIL);

  curl_request_release(req);

  return(SUCCESS);
}

// Flag the request in `list` (chained through ->next) carrying `id`.
// Caller holds whichever lock guards that list.
static bool
curl_flag_cancel(curl_request_t *list, uint64_t id)
{
  for(curl_request_t *p = list; p != NULL; p = p->next)
  {
    if(p->id != id)
      continue;

    p->cancel_requested = true;
    return(true);
  }

  return(false);
}

bool
curl_request_cancel(uint64_t id)
{
  bool found = false;

  if(id == 0)
    return(FAIL);

  pthread_mutex_lock(&curl_submit_mutex);

  for(uint32_t i = 0; i < CURL_PRIO__COUNT && !found; i++)
    found = curl_flag_cancel(curl_submit_qs[i].head, id);

  pthread_mutex_unlock(&curl_submit_mutex);

  if(!found)
  {
    pthread_mutex_lock(&curl_active_mutex);
    found = curl_flag_cancel(curl_active_head, id);
    pthread_mutex_unlock(&curl_active_mutex);
  }

  if(!found)
    return(FAIL);

  // The same wake the submit path uses: the sweep runs at the top of
  // the next iteration rather than whenever the poll happens to expire.
  util_evfd_wake(curl_wake_fd, "curl");

  return(SUCCESS);
}

// Convenience functions

// Backpressure variant of curl_request_submit. When the submit queue
// is full, waits on curl_slot_cond instead of returning FAIL. The
// drain thread broadcasts this condition when it clears the queue, so
// waiters wake naturally without polling and without generating the
// "queue full" WARN that the fast-fail path emits on every rejection.
//
// The wait is bounded because nothing else bounds it. The queue only
// drains as the endpoints ahead of it answer, and one that accepts a
// connection and never replies holds its slot for the request's whole
// timeout (llm's embed default is 300 s) — so an unbounded wait here
// is a thread parked for as long as the sickest peer decides, on a
// pool worker, with no way to call it back. The caller's bound is the
// only thing that ends it, which is why the deadline runs on
// CLOCK_MONOTONIC and why the expiry is worth a WARN.
//
// Spurious wakeups are handled by the while-loop.
//
// Does not call curl_request_submit (which would log the WARN on
// every transient queue-full condition). Duplicates the enqueue path
// instead — ~15 lines of acceptable duplication for clean semantics.
bool
curl_request_submit_wait(curl_request_t *req, uint32_t wait_ms)
{
  struct timespec deadline;
  bool            expired = false;

  if(req == NULL || req->state != CURL_REQ_CREATED)
    return(FAIL);

  clock_gettime(CLOCK_MONOTONIC, &deadline);

  deadline.tv_sec  += (time_t)(wait_ms / 1000U);
  deadline.tv_nsec += (long)(wait_ms % 1000U) * 1000000L;

  if(deadline.tv_nsec >= 1000000000L)
  {
    deadline.tv_sec  += 1;
    deadline.tv_nsec -= 1000000000L;
  }

  pthread_mutex_lock(&curl_submit_mutex);

  while(curl_ready && !curl_shutting_down && curl_queue_full(req))
  {
    if(pthread_cond_timedwait(&curl_slot_cond, &curl_submit_mutex,
        &deadline) == ETIMEDOUT)
    {
      expired = true;
      break;
    }
  }

  if(expired)
  {
    uint32_t queued = curl_submit_total;

    pthread_mutex_unlock(&curl_submit_mutex);

    clam(CLAM_WARN, "curl",
        "submit_wait: no queue slot within %u ms (%u queued, cap %u);"
        " the endpoints ahead of it are not draining",
        wait_ms, queued, curl_cfg.max_queued);

    curl_request_release(req);
    return(FAIL);
  }

  if(!curl_ready || curl_shutting_down)
  {
    pthread_mutex_unlock(&curl_submit_mutex);
    curl_request_release(req);
    return(FAIL);
  }

  req->state = CURL_REQ_QUEUED;
  req->next  = NULL;

  {
    curl_submit_q_t *q = &curl_submit_qs[curl_prio_to_idx(req->prio)];

    if(q->tail != NULL)
      q->tail->next = req;
    else
      q->head = req;

    q->tail = req;
    q->count++;
    curl_submit_total++;

    if(curl_submit_total > curl_queued_peak)
      curl_queued_peak = curl_submit_total;
  }

  pthread_mutex_unlock(&curl_submit_mutex);

  // Wake the multi loop (same as curl_request_submit).
  util_evfd_wake(curl_wake_fd, "curl");

  return(SUCCESS);
}

bool
curl_get(const char *url, curl_done_cb_t cb, void *user_data)
{
  curl_request_t *req;

  req = curl_request_create(CURL_METHOD_GET, url, cb, user_data);
  if(req == NULL)
    return(FAIL);

  return(curl_request_submit(req));
}

bool
curl_post(const char *url, const char *content_type,
    const char *body, size_t body_len,
    curl_done_cb_t cb, void *user_data)
{
  curl_request_t *req;

  req = curl_request_create(CURL_METHOD_POST, url, cb, user_data);
  if(req == NULL)
    return(FAIL);

  if(curl_request_set_body(req, content_type, body, body_len) != SUCCESS)
  {
    curl_request_release(req);
    return(FAIL);
  }

  return(curl_request_submit(req));
}

// Multi-loop internals

// Finish a completed transfer: build response, invoke callback, release.
static void
curl_finish_request(curl_request_t *req, CURLcode result)
{
  curl_response_t resp;

  memset(&resp, 0, sizeof(resp));
  resp.request   = req;
  resp.curl_code = (int)result;
  // The public-only guard aborts through a callback too, and it is a
  // refusal, not a cancellation: nobody is waiting to throw it away.
  resp.refused_address = req->refused_address;
  resp.cancelled = (result == CURLE_ABORTED_BY_CALLBACK
      && !req->refused_address);
  resp.user_data = req->cb_data;

  if(result == CURLE_OK)
  {
    char *ct = NULL;
    curl_off_t dl = 0, ul = 0;
    curl_off_t time_us = 0;

    curl_easy_getinfo(req->easy, CURLINFO_RESPONSE_CODE, &resp.status);

    curl_easy_getinfo(req->easy, CURLINFO_CONTENT_TYPE, &ct);
    resp.content_type = ct;

    // Conditional-GET headers captured during transfer. Empty buffer
    // means "not present"; surface NULL so callers can cheaply test
    // for presence.
    resp.etag = req->resp_etag[0]
        ? req->resp_etag : NULL;
    resp.last_modified = req->resp_last_modified[0]
        ? req->resp_last_modified : NULL;
    resp.set_cookie = req->resp_set_cookie[0]
        ? req->resp_set_cookie : NULL;

    // Byte counters.
    curl_easy_getinfo(req->easy, CURLINFO_SIZE_DOWNLOAD_T, &dl);
    curl_easy_getinfo(req->easy, CURLINFO_SIZE_UPLOAD_T, &ul);
    curl_stat_in  += (uint64_t)dl;
    curl_stat_out += (uint64_t)ul;

    // Response time.
    curl_easy_getinfo(req->easy, CURLINFO_TOTAL_TIME_T, &time_us);
    curl_stat_time_ms += (uint64_t)(time_us / 1000);
  }

  else
  {
    char safe[CURL_URL_SZ];

    resp.error = req->curl_errbuf[0] ? req->curl_errbuf
        : curl_easy_strerror(result);
    curl_stat_errors++;

    clam(CLAM_WARN, "curl", "%s %s: %s",
        curl_method_name(req->method),
        util_redact_url(req->url, safe, sizeof(safe)),
        resp.error);
  }

  if(req->accumulate)
  {
    resp.body     = req->resp_body ? req->resp_body : "";
    resp.body_len = req->resp_body_len;
  }

  else
  {
    resp.body     = NULL;
    resp.body_len = 0;
  }

  curl_stat_total++;

  // Invoke the caller's completion callback.
  req->state = CURL_REQ_DONE;
  req->cb(&resp);

  // Clean up the easy handle.
  curl_multi_remove_handle(curl_multi_handle, req->easy);
  curl_easy_cleanup(req->easy);
  req->easy = NULL;

  curl_active_qs[curl_prio_to_idx(req->prio)]--;

  // Unlink from the in-flight list. The drain enumerates this list to
  // cancel non-TRANSACTIONAL handles, so it must stay accurate for
  // every active request — natural completions included.
  pthread_mutex_lock(&curl_active_mutex);

  if(curl_active_head == req)
    curl_active_head = req->next;

  else
  {
    for(curl_request_t *p = curl_active_head; p != NULL; p = p->next)
    {
      if(p->next == req)
      {
        p->next = req->next;
        break;
      }
    }
  }

  req->next = NULL;
  pthread_mutex_unlock(&curl_active_mutex);

  curl_request_release(req);
}

// Cancel a queued-but-never-active request: fire the caller's callback
// with the supplied CURLcode (always CURLE_ABORTED_BY_CALLBACK today)
// and release. No easy handle to clean up — the request never made it
// into curl_multi.
static void
curl_finish_cancelled(curl_request_t *req)
{
  curl_response_t resp;

  memset(&resp, 0, sizeof(resp));
  resp.request   = req;
  resp.curl_code = (int)CURLE_ABORTED_BY_CALLBACK;
  resp.cancelled = true;
  resp.user_data = req->cb_data;
  resp.error     = curl_easy_strerror(CURLE_ABORTED_BY_CALLBACK);
  resp.body      = NULL;
  resp.body_len  = 0;

  curl_stat_total++;
  curl_stat_errors++;

  req->state = CURL_REQ_DONE;
  req->cb(&resp);

  curl_request_release(req);
}

// Drain the submit queue: pop pending requests highest-priority-first
// and add them to the multi handle. Stops when nothing queued may start.
// Holds curl_submit_mutex between pops; releases it during per-request
// setup so submitters on other threads aren't blocked behind the
// multi-handle prep.
static void
curl_drain_queue(void)
{
  pthread_mutex_lock(&curl_submit_mutex);

  for(;;)
  {
    curl_request_t *req;
    CURL           *easy;
    uint32_t        timeout;
    CURLMcode       mc;

    req = curl_submit_pop_ready();
    if(req == NULL)
      break;

    // Copied while the lock keeps curl_load_config() from rewriting it.
    if(req->user_agent[0] == '\0')
      strlcpy(req->user_agent, curl_cfg.user_agent, sizeof(req->user_agent));

    pthread_mutex_unlock(&curl_submit_mutex);

    // Allocate response buffer (skipped when streaming without accumulation).
    if(req->accumulate)
    {
      req->resp_body = mem_alloc("curl", "resp_body", CURL_RESP_INIT_CAP);
      req->resp_body[0]  = '\0';
      req->resp_body_len = 0;
      req->resp_body_cap = CURL_RESP_INIT_CAP;
    }

    // Create easy handle.
    easy = curl_easy_init();
    if(easy == NULL)
    {
      char safe[CURL_URL_SZ];

      clam(CLAM_WARN, "curl", "curl_easy_init failed for %s",
          util_redact_url(req->url, safe, sizeof(safe)));
      curl_request_release(req);
      pthread_mutex_lock(&curl_submit_mutex);
      continue;
    }

    req->easy = easy;

    // URL.
    curl_easy_setopt(easy, CURLOPT_URL, req->url);

    // Method.
    switch(req->method)
    {
      case CURL_METHOD_GET:
        break;   // GET is the default
      case CURL_METHOD_POST:
        curl_easy_setopt(easy, CURLOPT_POST, 1L);
        break;
      case CURL_METHOD_PUT:
        curl_easy_setopt(easy, CURLOPT_CUSTOMREQUEST, "PUT");
        break;
      case CURL_METHOD_DELETE:
        curl_easy_setopt(easy, CURLOPT_CUSTOMREQUEST, "DELETE");
        break;
      case CURL_METHOD_PATCH:
        curl_easy_setopt(easy, CURLOPT_CUSTOMREQUEST, "PATCH");
        break;
    }

    // Request body.
    if(req->req_body != NULL && req->req_body_len > 0)
    {
      curl_easy_setopt(easy, CURLOPT_POSTFIELDS, req->req_body);
      curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE,
          (curl_off_t)req->req_body_len);
    }

    // Build curl_slist from custom headers.
    req->curl_headers = NULL;

    if(req->content_type[0] != '\0')
    {
      char ct_header[CURL_CT_SZ + 16];

      snprintf(ct_header, sizeof(ct_header), "Content-Type: %s",
          req->content_type);
      req->curl_headers = curl_slist_append(req->curl_headers, ct_header);
    }

    for(curl_hdr_t *h = req->headers; h != NULL; h = h->next)
      req->curl_headers = curl_slist_append(req->curl_headers, h->value);

    if(req->curl_headers != NULL)
      curl_easy_setopt(easy, CURLOPT_HTTPHEADER, req->curl_headers);

    // Timeouts.
    timeout = req->timeout_secs > 0
        ? req->timeout_secs : curl_cfg.timeout;

    curl_easy_setopt(easy, CURLOPT_TIMEOUT, (long)timeout);
    curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT,
        (long)curl_cfg.connect_timeout);

    // The stall detector, when the caller asked for one. LOW_SPEED_LIMIT is
    // bytes per second and 1 is the smallest bound that still means "any
    // progress at all", so the pair reads as: abandon this transfer after
    // idle_secs of moving less than one byte a second.
    if(req->idle_secs > 0)
    {
      curl_easy_setopt(easy, CURLOPT_LOW_SPEED_LIMIT, 1L);
      curl_easy_setopt(easy, CURLOPT_LOW_SPEED_TIME, (long)req->idle_secs);
    }
    curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION,
        req->follow_redirects ? 1L : 0L);

    if(req->public_only)
    {
      curl_easy_setopt(easy, CURLOPT_PREREQFUNCTION, curl_prereq_public_cb);
      curl_easy_setopt(easy, CURLOPT_PREREQDATA, req);
    }

    // Write callback.
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, req);

    // Header callback — captures ETag + Last-Modified (conditional-GET
    // support on the next fetch) and Set-Cookie (session bootstrap)
    // into req's fixed buffers.
    curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, curl_header_cb);
    curl_easy_setopt(easy, CURLOPT_HEADERDATA, req);

    // Error buffer.
    req->curl_errbuf[0] = '\0';
    curl_easy_setopt(easy, CURLOPT_ERRORBUFFER, req->curl_errbuf);

    // Cap redirects regardless of whether following is enabled
    // (CURLOPT_FOLLOWLOCATION is set above based on req->follow_redirects).
    curl_easy_setopt(easy, CURLOPT_MAXREDIRS, 10L);

    // Accept compressed responses.
    curl_easy_setopt(easy, CURLOPT_ACCEPT_ENCODING, "");

    // Associate request with easy handle.
    curl_easy_setopt(easy, CURLOPT_PRIVATE, req);

    // Verbose logging.
    if(curl_cfg.verbose)
      curl_easy_setopt(easy, CURLOPT_VERBOSE, 1L);

    curl_easy_setopt(easy, CURLOPT_USERAGENT, req->user_agent);

    // Add to multi handle.
    mc = curl_multi_add_handle(curl_multi_handle, easy);
    if(mc != CURLM_OK)
    {
      clam(CLAM_WARN, "curl", "multi_add_handle failed: %s",
          curl_multi_strerror(mc));
      curl_easy_cleanup(easy);
      req->easy = NULL;
      curl_request_release(req);
      pthread_mutex_lock(&curl_submit_mutex);
      continue;
    }

    req->state = CURL_REQ_ACTIVE;
    curl_active_qs[curl_prio_to_idx(req->prio)]++;

    // Push onto the in-flight list. The shutdown drain walks this list
    // to cancel non-TRANSACTIONAL handles, and curl_finish_request
    // unlinks on completion.
    pthread_mutex_lock(&curl_active_mutex);
    req->next = curl_active_head;
    curl_active_head = req;
    pthread_mutex_unlock(&curl_active_mutex);

    {
      uint32_t total = 0;
      char safe[CURL_URL_SZ];

      for(uint32_t i = 0; i < CURL_PRIO__COUNT; i++)
        total += curl_active_qs[i];

      if(total > curl_active_peak)
        curl_active_peak = total;

      clam(CLAM_DEBUG2, "curl", "%s %s (active: %u)",
          curl_method_name(req->method),
          util_redact_url(req->url, safe, sizeof(safe)), total);
    }

    pthread_mutex_lock(&curl_submit_mutex);
  }

  // Wake any blocking submitters: pops above dropped curl_submit_total
  // by however many requests we dispatched. Broadcast (not signal) so
  // every waiter re-checks under the mutex.
  pthread_cond_broadcast(&curl_slot_cond);
  pthread_mutex_unlock(&curl_submit_mutex);

  // Consume the eventfd so it doesn't keep firing.
  util_evfd_drain(curl_wake_fd, "curl");
}

// Wall-clock millisecond reader used by the shutdown drain to enforce
// CURL_DRAIN_DEADLINE_MS without coupling to the per-plugin clocks.
static uint64_t
curl_now_ms(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return((uint64_t)ts.tv_sec * 1000ULL +
         (uint64_t)ts.tv_nsec / 1000000ULL);
}

// Run the shutdown drain. Invoked once per multi-loop lifetime, on the
// multi-loop thread, when curl_drain_initiated becomes true.
//
// Sequence:
//   1. Splice every non-TRANSACTIONAL queued sub-queue onto a cancel
//      list and fire CURLE_ABORTED_BY_CALLBACK callbacks for each.
//   2. Walk the in-flight list; cancel every non-TRANSACTIONAL handle
//      via curl_finish_request (which removes it from the multi handle
//      and fires the callback).
//   3. Pump curl_multi_poll/perform/info_read until in-flight
//      TRANSACTIONAL drains, capped at CURL_DRAIN_DEADLINE_MS.
//   4. Force-cancel any remaining TRANSACTIONAL with a CLAM_WARN.
//   5. Set curl_drain_complete and wake curl_begin_shutdown.
//
// Queued TRANSACTIONAL requests stay on their sub-queue and are picked
// up by curl_drain_queue on the next loop iteration so they have a
// chance to complete before pool_shutting_down hits.
static void
curl_run_shutdown_drain(void)
{
  curl_request_t *cancel_list = NULL;

  // 1. Splice non-TRANSACTIONAL queued requests off every sub-queue.
  pthread_mutex_lock(&curl_submit_mutex);

  for(uint32_t i = 0; i < CURL_PRIO__COUNT; i++)
  {
    curl_submit_q_t *q = &curl_submit_qs[i];

    if(q->head == NULL)
      continue;

    // The first sub-queue index is TRANSACTIONAL by curl_prio_to_idx
    // construction; skip it. Defensive: also check the head's prio.
    if(q->head->prio == CURL_PRIO_TRANSACTIONAL)
      continue;

    q->tail->next = cancel_list;
    cancel_list = q->head;

    curl_submit_total -= q->count;
    q->head = q->tail = NULL;
    q->count = 0;
  }

  // Wake any submit-wait waiters so they observe curl_shutting_down
  // and exit cleanly instead of blocking on curl_slot_cond.
  pthread_cond_broadcast(&curl_slot_cond);
  pthread_mutex_unlock(&curl_submit_mutex);

  while(cancel_list != NULL)
  {
    curl_request_t *next = cancel_list->next;
    cancel_list->next = NULL;
    curl_finish_cancelled(cancel_list);
    cancel_list = next;
  }

  // 2. Cancel in-flight non-TRANSACTIONAL. curl_finish_request unlinks
  // each request from curl_active_head and zeroes its next pointer, so
  // we cache the next pointer before the call.
  {
    curl_request_t *p = curl_active_head;

    while(p != NULL)
    {
      curl_request_t *next = p->next;

      if(p->prio != CURL_PRIO_TRANSACTIONAL)
        curl_finish_request(p, CURLE_ABORTED_BY_CALLBACK);

      p = next;
    }
  }

  // 3. Pump the loop until TRANSACTIONAL drains or the deadline fires.
  {
    uint64_t deadline = curl_now_ms() + CURL_DRAIN_DEADLINE_MS;
    uint32_t t_idx    = curl_prio_to_idx(CURL_PRIO_TRANSACTIONAL);

    while(curl_active_qs[t_idx] > 0)
    {
      uint64_t now = curl_now_ms();
      int      poll_ms;
      int      numfds = 0, running = 0, msgs_left;
      CURLMsg *msg;

      if(now >= deadline)
        break;

      poll_ms = (int)(deadline - now);
      if(poll_ms > 200) poll_ms = 200;  // bound so we re-check often

      curl_multi_poll(curl_multi_handle, NULL, 0, poll_ms, &numfds);
      curl_multi_perform(curl_multi_handle, &running);

      while((msg = curl_multi_info_read(curl_multi_handle, &msgs_left))
          != NULL)
      {
        curl_request_t *req = NULL;

        if(msg->msg != CURLMSG_DONE)
          continue;

        curl_easy_getinfo(msg->easy_handle, CURLINFO_PRIVATE, &req);

        if(req != NULL)
          curl_finish_request(req, msg->data.result);
      }
    }

    // 4. Force-cancel any remaining TRANSACTIONAL.
    if(curl_active_qs[t_idx] > 0)
    {
      clam(CLAM_WARN, "curl",
          "shutdown drain deadline (%u ms) exceeded; "
          "force-cancelling %u TRANSACTIONAL request(s)",
          (unsigned)CURL_DRAIN_DEADLINE_MS,
          (unsigned)curl_active_qs[t_idx]);

      while(curl_active_head != NULL)
        curl_finish_request(curl_active_head, CURLE_ABORTED_BY_CALLBACK);
    }
  }

  // 5. Signal the waiter.
  pthread_mutex_lock(&curl_submit_mutex);
  curl_drain_complete = true;
  pthread_cond_broadcast(&curl_drain_cond);
  pthread_mutex_unlock(&curl_submit_mutex);
}

// Act on every request curl_request_cancel has flagged. Runs on the
// multi-loop thread — the only one allowed to touch an easy handle or
// to fire a completion callback. A flagged request that finished
// naturally in the meantime is simply no longer here; the flag dies
// with the struct.
static void
curl_sweep_cancelled(void)
{
  curl_request_t *cancel_list = NULL;
  curl_request_t *p;
  curl_request_t *next;

  // Queued: unlink from whichever sub-queue holds them and rebuild that
  // queue's tail on the way past. Delivery happens below, outside the
  // lock — a completion callback is free to submit again.
  pthread_mutex_lock(&curl_submit_mutex);

  for(uint32_t i = 0; i < CURL_PRIO__COUNT; i++)
  {
    curl_submit_q_t  *q  = &curl_submit_qs[i];
    curl_request_t  **pp = &q->head;

    q->tail = NULL;

    while(*pp != NULL)
    {
      curl_request_t *r = *pp;

      if(!r->cancel_requested)
      {
        q->tail = r;
        pp = &r->next;
        continue;
      }

      *pp = r->next;
      q->count--;
      curl_submit_total--;
      r->next     = cancel_list;
      cancel_list = r;
    }
  }

  if(cancel_list != NULL)
    pthread_cond_broadcast(&curl_slot_cond);

  pthread_mutex_unlock(&curl_submit_mutex);

  while(cancel_list != NULL)
  {
    next = cancel_list->next;
    cancel_list->next = NULL;
    curl_finish_cancelled(cancel_list);
    cancel_list = next;
  }

  // In-flight: curl_finish_request unlinks each one and zeroes its next
  // pointer, so cache the successor before the call. This thread is the
  // list's only writer, so its own traversal needs no lock.
  for(p = curl_active_head; p != NULL; p = next)
  {
    next = p->next;

    if(p->cancel_requested)
      curl_finish_request(p, CURLE_ABORTED_BY_CALLBACK);
  }
}

static void
curl_multi_loop(task_t *t)
{
  struct curl_waitfd extra;

  curl_multi_handle = curl_multi_init();

  if(curl_multi_handle == NULL)
  {
    clam(CLAM_FATAL, "curl", "curl_multi_init failed");
    t->state = TASK_FATAL;
    return;
  }

  // Apply multi options.
  curl_multi_setopt(curl_multi_handle, CURLMOPT_MAX_TOTAL_CONNECTIONS,
      (long)curl_cfg.max_conns);
  curl_multi_setopt(curl_multi_handle, CURLMOPT_MAX_HOST_CONNECTIONS,
      (long)curl_cfg.max_host_conns);

  // Set up the wake eventfd as an extra poll fd.
  curl_wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);

  if(curl_wake_fd < 0)
  {
    clam(CLAM_FATAL, "curl", "eventfd failed: %s", strerror(errno));
    curl_multi_cleanup(curl_multi_handle);
    curl_multi_handle = NULL;
    t->state = TASK_FATAL;
    return;
  }

  extra.fd      = curl_wake_fd;
  extra.events  = CURL_WAIT_POLLIN;
  extra.revents = 0;

  while(!pool_shutting_down())
  {
    int numfds = 0;
    int running = 0;
    int msgs_left;
    CURLMsg *msg;

    // 0. Run the shutdown drain once if curl_begin_shutdown has been
    // called. The drain pumps its own multi_poll/perform/info_read
    // loop, so by the time it returns curl_active_qs is settled and
    // the surrounding loop can resume normally for any straggler
    // queued TRANSACTIONAL traffic until pool_shutting_down hits.
    if(curl_drain_initiated && !curl_drain_complete)
      curl_run_shutdown_drain();

    // 0b. Apply any connection-limit change a `set kv` left for us.
    if(curl_conn_opts_dirty)
    {
      curl_conn_opts_dirty = false;

      curl_multi_setopt(curl_multi_handle, CURLMOPT_MAX_TOTAL_CONNECTIONS,
          (long)curl_cfg.max_conns);
      curl_multi_setopt(curl_multi_handle, CURLMOPT_MAX_HOST_CONNECTIONS,
          (long)curl_cfg.max_host_conns);
    }

    // 0c. Retire anything a caller cancelled since the last pass. Ahead
    // of the drain so a request cancelled while still queued never
    // reaches the wire at all.
    curl_sweep_cancelled();

    // 1. Drain any newly submitted requests into multi.
    curl_drain_queue();

    // 2. Wait for activity.
    curl_multi_poll(curl_multi_handle, &extra, 1,
        (int)curl_cfg.poll_timeout, &numfds);

    // 3. Drive all transfers forward.
    curl_multi_perform(curl_multi_handle, &running);

    // 4. Check for completed transfers.
    while((msg = curl_multi_info_read(curl_multi_handle, &msgs_left))
        != NULL)
    {
      curl_request_t *req = NULL;

      if(msg->msg != CURLMSG_DONE)
        continue;

      curl_easy_getinfo(msg->easy_handle, CURLINFO_PRIVATE, &req);

      if(req != NULL)
        curl_finish_request(req, msg->data.result);
    }
  }

  // Shutdown: cancel all active transfers.
  {
    CURLMsg *msg;
    int msgs_left;

    // Remove any remaining active handles.
    while((msg = curl_multi_info_read(curl_multi_handle, &msgs_left))
        != NULL)
    {
      if(msg->msg == CURLMSG_DONE)
      {
        curl_request_t *req = NULL;

        curl_easy_getinfo(msg->easy_handle, CURLINFO_PRIVATE, &req);

        if(req != NULL)
          curl_finish_request(req, msg->data.result);
      }
    }
  }

  // Drain remaining submit queue without executing. Walk every
  // sub-queue, splice into a single chain, then release outside the
  // lock so callers blocked on curl_slot_cond wake quickly.
  {
    curl_request_t *head = NULL;

    pthread_mutex_lock(&curl_submit_mutex);

    for(uint32_t i = 0; i < CURL_PRIO__COUNT; i++)
    {
      curl_submit_q_t *q = &curl_submit_qs[i];

      if(q->head == NULL)
        continue;

      // Splice this sub-queue's chain onto the front of `head`. The
      // ordering here doesn't matter — we're shutting down.
      q->tail->next = head;
      head = q->head;

      q->head  = NULL;
      q->tail  = NULL;
      q->count = 0;
    }

    curl_submit_total = 0;

    pthread_mutex_unlock(&curl_submit_mutex);

    while(head != NULL)
    {
      curl_request_t *next = head->next;

      curl_request_release(head);
      head = next;
    }
  }

  close(curl_wake_fd);
  curl_wake_fd = -1;

  curl_multi_cleanup(curl_multi_handle);
  curl_multi_handle = NULL;

  t->state = TASK_ENDED;
}

// KV configuration

static void
curl_kv_changed(const char *key, void *data)
{
  (void)key;
  (void)data;
  curl_load_config();
}

// Register all core.curl.* KV keys with their default values.
static void
curl_register_kv(void)
{
  kv_register("core.curl.timeout",         KV_UINT32, "30",
      curl_kv_changed, NULL, "HTTP request timeout in seconds");
  kv_register("core.curl.connect_timeout", KV_UINT32, "10",
      curl_kv_changed, NULL, "HTTP connect timeout in seconds");
  kv_register("core.curl.max_active",      KV_UINT32, "32",
      curl_kv_changed, NULL, "Maximum concurrent HTTP transfers"
      " (exchange orders are exempt)");
  kv_register("core.curl.max_queued",      KV_UINT32, "256",
      curl_kv_changed, NULL, "Maximum queued HTTP requests"
      " (exchange orders are exempt)");
  kv_register("core.curl.max_response_sz", KV_UINT32, "4194304",
      curl_kv_changed, NULL, "Maximum HTTP response body size in bytes");
  kv_register("core.curl.poll_timeout",    KV_UINT32, "500",
      curl_kv_changed, NULL, "Curl multi poll timeout in milliseconds");
  kv_register("core.curl.max_conns",       KV_UINT32, "64",
      curl_kv_changed, NULL, "Maximum total connections in the pool");
  kv_register("core.curl.max_host_conns",  KV_UINT32, "8",
      curl_kv_changed, NULL, "Most requests one host runs at once; the rest wait"
      " in the submit queue, where no timeout runs (0 = no limit)");
  kv_register("core.curl.verbose",         KV_BOOL, "false",
      curl_kv_changed, NULL, "Enable curl verbose debug output (true/false)");
  kv_register("core.curl.user_agent",      KV_STR,    CURL_DEF_USER_AGENT,
      curl_kv_changed, NULL, "HTTP User-Agent header string");
  kv_register("core.curl.web_server",      KV_STR,    "",
      curl_kv_changed, NULL,
      "IPv4 address of our own web server: the one private address a link"
      " posted in chat may reach, on ports 80 and 443 (empty = none)");
}

// The address in core.curl.web_server, host order. Anything that does not
// parse is 0, no exception at all: a typo must not open the LAN.
static uint32_t
curl_web_server_parse(const char *s)
{
  struct in_addr a;

  if(s == NULL || s[0] == '\0')
    return(0);

  if(inet_pton(AF_INET, s, &a) != 1)
  {
    clam(CLAM_WARN, "curl",
        "core.curl.web_server '%s' is not an IPv4 address; ignored", s);
    return(0);
  }

  return(ntohl(a.s_addr));
}

// Load all curl config values from KV into curl_cfg.
// Also applies connection pool settings to the multi handle if running.
static void
curl_load_config(void)
{
  const char *ua;

  curl_cfg.timeout         = (uint32_t)kv_get_uint("core.curl.timeout");
  curl_cfg.connect_timeout = (uint32_t)kv_get_uint("core.curl.connect_timeout");
  curl_cfg.max_active      = (uint32_t)kv_get_uint("core.curl.max_active");
  curl_cfg.max_queued      = (uint32_t)kv_get_uint("core.curl.max_queued");
  curl_cfg.max_response_sz = (uint32_t)kv_get_uint("core.curl.max_response_sz");
  curl_cfg.poll_timeout    = (uint32_t)kv_get_uint("core.curl.poll_timeout");
  curl_cfg.max_conns       = (uint32_t)kv_get_uint("core.curl.max_conns");
  curl_cfg.max_host_conns  = (uint32_t)kv_get_uint("core.curl.max_host_conns");
  curl_cfg.verbose         = (uint32_t)kv_get_uint("core.curl.verbose");
  curl_cfg.web_server      =
      curl_web_server_parse(kv_get_str("core.curl.web_server"));

  ua = kv_get_str("core.curl.user_agent");

  if(ua == NULL || ua[0] == '\0')
    ua = CURL_DEF_USER_AGENT;

  pthread_mutex_lock(&curl_submit_mutex);
  strlcpy(curl_cfg.user_agent, ua, sizeof(curl_cfg.user_agent));
  pthread_mutex_unlock(&curl_submit_mutex);

  // Hand the connection limits to the loop that owns the multi handle
  // rather than setting them from this thread.
  curl_conn_opts_dirty = true;
}

// Statistics and utility

void
curl_get_stats(curl_stats_t *out)
{
  memset(out, 0, sizeof(*out));

  {
    uint32_t total = 0;
    for(uint32_t i = 0; i < CURL_PRIO__COUNT; i++)
      total += curl_active_qs[i];
    out->active = total;
  }
  out->active_peak      = curl_active_peak;
  out->max_active       = curl_cfg.max_active;
  out->max_queued       = curl_cfg.max_queued;
  out->total_requests   = curl_stat_total;
  out->total_errors     = curl_stat_errors;
  out->bytes_in         = curl_stat_in;
  out->bytes_out        = curl_stat_out;
  out->total_response_ms = curl_stat_time_ms;

  pthread_mutex_lock(&curl_submit_mutex);
  out->queued           = curl_submit_total;
  out->queued_peak      = curl_queued_peak;
  out->submit_rejected  = curl_submit_rejected;
  pthread_mutex_unlock(&curl_submit_mutex);
}

// Copy one request into the caller-visible snapshot. Caller holds the
// lock guarding whichever list `r` is on.
static void
curl_iter_fill(const curl_request_t *r, bool in_flight,
    curl_iter_req_t *out)
{
  out->url          = r->url;
  out->method       = r->method;
  out->elapsed_secs = 0;
  out->in_flight    = in_flight;
  out->delivering   = (r->state == CURL_REQ_DONE);
  out->cb           = r->cb;
  out->cb_data      = r->cb_data;
  out->chunk_cb     = r->chunk_cb;
  out->chunk_user   = r->chunk_user;
}

// Iterate every request the subsystem currently retains: first the
// in-flight list (state CURL_REQ_ACTIVE, owned by the multi handle),
// then the queued ones, walking every priority sub-queue in drain order
// (TRANSACTIONAL first, BULK last) so the queued portion reflects what
// would dispatch next. Use curl_get_stats() for aggregate counts.
// cb: iteration callback (must be fast — a list lock is held)
void
curl_iterate_active(curl_iter_cb_t cb, void *data)
{
  curl_iter_req_t snap;

  if(cb == NULL)
    return;

  pthread_mutex_lock(&curl_active_mutex);

  for(curl_request_t *r = curl_active_head; r != NULL; r = r->next)
  {
    curl_iter_fill(r, true, &snap);
    cb(&snap, data);
  }

  pthread_mutex_unlock(&curl_active_mutex);

  // Separate lock, taken sequentially — the two are never nested.
  pthread_mutex_lock(&curl_submit_mutex);

  for(uint32_t i = 0; i < CURL_PRIO__COUNT; i++)
  {
    for(curl_request_t *r = curl_submit_qs[i].head; r != NULL; r = r->next)
    {
      curl_iter_fill(r, false, &snap);
      cb(&snap, data);
    }
  }

  pthread_mutex_unlock(&curl_submit_mutex);
}

const char *
curl_method_name(curl_method_t method)
{
  switch(method)
  {
    case CURL_METHOD_GET:    return("GET");
    case CURL_METHOD_POST:   return("POST");
    case CURL_METHOD_PUT:    return("PUT");
    case CURL_METHOD_DELETE: return("DELETE");
    case CURL_METHOD_PATCH:  return("PATCH");
    default:                 return("UNKNOWN");
  }
}

// Lifecycle

// Initialize the curl subsystem: global libcurl init, mutexes,
// default config, and spawn the multi-loop persist task.
// Must be called after pool_init(). No-op if already initialized.
void
curl_init(void)
{
  if(curl_ready)
    return;

  // Global libcurl init (must be called before any curl handle).
  curl_global_init(CURL_GLOBAL_DEFAULT);

  pthread_mutex_init(&curl_submit_mutex, NULL);
  pthread_mutex_init(&curl_req_mutex, NULL);
  pthread_cond_init(&curl_drain_cond, NULL);

  // curl_slot_cond alone runs on CLOCK_MONOTONIC: a submit_wait
  // caller's deadline is the only bound on its wait, so the wall clock
  // moving must not be able to lengthen it.
  {
    pthread_condattr_t attr;

    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&curl_slot_cond, &attr);
    pthread_condattr_destroy(&attr);
  }

  // Set defaults before KV may be available.
  curl_cfg.timeout         = CURL_DEF_TIMEOUT;
  curl_cfg.connect_timeout = CURL_DEF_CONNECT_TIMEOUT;
  curl_cfg.max_active      = CURL_DEF_MAX_ACTIVE;
  curl_cfg.max_queued      = CURL_DEF_MAX_QUEUED;
  curl_cfg.max_response_sz = CURL_DEF_MAX_RESP_SZ;
  curl_cfg.poll_timeout    = CURL_DEF_POLL_TIMEOUT;
  curl_cfg.max_conns       = CURL_DEF_MAX_CONNS;
  curl_cfg.max_host_conns  = CURL_DEF_MAX_HOST_CONNS;
  curl_cfg.verbose         = CURL_DEF_VERBOSE;

  // Spawn the multi-loop persist task.
  curl_task = task_add_persist("curl_multi", 50, curl_multi_loop, NULL);

  if(curl_task == TASK_HANDLE_NONE)
  {
    clam(CLAM_FATAL, "curl", "failed to spawn curl multi task");
    return;
  }

  curl_ready = true;

  clam(CLAM_INFO, "curl", "curl service initialized (libcurl %s)",
      curl_version());
}

// Register KV configuration keys and load their values.
// Must be called after kv_init() and plugin_init_all().
void
curl_register_config(void)
{
  curl_register_kv();
  curl_load_config();
}

// Initiate shutdown drain. Must run BEFORE pool_exit (the multi worker
// thread does the drain work, and pool_exit will join it). After this
// call returns, any in-flight non-TRANSACTIONAL request has already
// fired its completion callback with CURLE_ABORTED_BY_CALLBACK, so
// plugin destroy hooks that wait on those callbacks (e.g. the
// whenmoon downloader's per-page completion callback decrementing
// in_flight_count) can complete instead of deadlocking against a
// torn-down curl thread. Idempotent.
void
curl_begin_shutdown(void)
{
  if(!curl_ready)
    return;

  pthread_mutex_lock(&curl_submit_mutex);

  if(curl_drain_initiated)
  {
    pthread_mutex_unlock(&curl_submit_mutex);
    return;
  }

  // Refuse new submits before the multi loop sees the drain trigger
  // so any thread mid-submit observes the shutdown synchronously.
  curl_shutting_down   = true;
  curl_drain_initiated = true;

  // Wake submit-wait waiters so they exit instead of blocking forever
  // on curl_slot_cond once the drain starts cancelling traffic.
  pthread_cond_broadcast(&curl_slot_cond);
  pthread_mutex_unlock(&curl_submit_mutex);

  // Wake the multi loop so it picks up curl_drain_initiated this turn
  // rather than after the next poll timeout.
  if(curl_wake_fd >= 0)
    util_evfd_wake(curl_wake_fd, "curl");

  // Wait for the multi loop to finish the drain. The drain itself is
  // bounded by CURL_DRAIN_DEADLINE_MS for in-flight TRANSACTIONAL
  // requests; everything else completes synchronously inside the
  // drain. Add a one-second cushion for scheduling jitter and the
  // poll-timeout-rounded check intervals.
  pthread_mutex_lock(&curl_submit_mutex);
  {
    struct timespec deadline;

    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += (CURL_DRAIN_DEADLINE_MS / 1000) + 1;

    while(!curl_drain_complete)
    {
      int rc = pthread_cond_timedwait(&curl_drain_cond,
          &curl_submit_mutex, &deadline);

      if(rc == ETIMEDOUT)
      {
        clam(CLAM_WARN, "curl",
            "curl_begin_shutdown: drain didn't complete within "
            "deadline; proceeding anyway");
        break;
      }
    }
  }
  pthread_mutex_unlock(&curl_submit_mutex);
}

// Shut down the curl subsystem: drain the request freelist,
// destroy mutexes, and call curl_global_cleanup().
// The multi worker thread must already be joined via pool_exit().
void
curl_exit(void)
{
  if(!curl_ready)
    return;

  curl_ready = false;

  // Wake any threads waiting in curl_request_submit_wait so they
  // notice the shutdown and exit cleanly instead of sleeping through
  // it forever.
  pthread_mutex_lock(&curl_submit_mutex);
  pthread_cond_broadcast(&curl_slot_cond);
  pthread_mutex_unlock(&curl_submit_mutex);

  // Free request freelist.
  pthread_mutex_lock(&curl_req_mutex);

  while(curl_req_free != NULL)
  {
    curl_request_t *req = curl_req_free;
    curl_req_free = req->next;
    mem_free(req);
  }

  pthread_mutex_unlock(&curl_req_mutex);

  pthread_cond_destroy(&curl_slot_cond);
  pthread_cond_destroy(&curl_drain_cond);
  pthread_mutex_destroy(&curl_submit_mutex);
  pthread_mutex_destroy(&curl_req_mutex);

  curl_global_cleanup();

  clam(CLAM_INFO, "curl", "curl service shut down");
}
