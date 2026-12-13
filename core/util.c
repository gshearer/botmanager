// botmanager — MIT
// Small string, path, and time helpers shared across the daemon.
#include "util.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <time.h>
#include <unistd.h>

#include "clam.h"
#include "common.h"

// Initialization

void
util_init(void)
{
  unsigned int seed;

  if(getrandom(&seed, sizeof(seed), 0) == sizeof(seed))
  {
    srand(seed);
    clam(CLAM_INFO, "util", "PRNG seeded via getrandom()");
  }

  else
  {
    seed = (unsigned int)time(NULL) ^ (unsigned int)getpid();
    srand(seed);
    clam(CLAM_WARN, "util",
        "getrandom() unavailable, PRNG seeded from time/pid");
  }
}

// Random number generation

int
util_rand(int upper)
{
  return(rand() % upper);
}

// Formatting helpers

void
util_fmt_bytes(size_t bytes, char *buf, size_t sz)
{
  if(bytes < 1024)
    snprintf(buf, sz, "%zuB", bytes);
  else if(bytes < 1024 * 1024)
    snprintf(buf, sz, "%.1fK", (double)bytes / 1024.0);
  else if(bytes < 1024 * 1024 * 1024)
    snprintf(buf, sz, "%.1fM", (double)bytes / (1024.0 * 1024.0));
  else
    snprintf(buf, sz, "%.1fG", (double)bytes / (1024.0 * 1024.0 * 1024.0));
}

void
util_fmt_duration(time_t secs, char *buf, size_t sz)
{
  if(secs < 0)      secs = 0;

  if(secs < 60)
    snprintf(buf, sz, "%lds", (long)secs);
  else if(secs < 3600)
    snprintf(buf, sz, "%ldm%lds", (long)(secs / 60), (long)(secs % 60));
  else if(secs < 86400)
    snprintf(buf, sz, "%ldh%ldm",
        (long)(secs / 3600), (long)((secs % 3600) / 60));
  else
    snprintf(buf, sz, "%ldd%ldh",
        (long)(secs / 86400), (long)((secs % 86400) / 3600));
}

// Hashing

uint32_t
util_fnv1a(const char *s)
{
  uint32_t h = 2166136261u;

  for(; *s != '\0'; s++)
    h = (h ^ (uint8_t)*s) * 16777619u;

  return(h);
}

uint32_t
util_fnv1a_ci(const char *s)
{
  uint32_t h = 2166136261u;

  for(; *s != '\0'; s++)
    h = (h ^ (uint8_t)tolower((unsigned char)*s)) * 16777619u;

  return(h);
}

uint32_t
util_djb2(const char *s)
{
  uint32_t h = 5381;

  for(; *s != '\0'; s++)
    h = ((h << 5) + h) + (uint8_t)*s;

  return(h);
}

// Bounded string scanning

const char *
util_memstr(const char *hay, size_t haylen, const char *needle)
{
  size_t nlen = strlen(needle);

  if(nlen == 0 || nlen > haylen)
    return(NULL);

  for(size_t i = 0; i + nlen <= haylen; i++)
    if(memcmp(hay + i, needle, nlen) == 0)
      return(hay + i);

  return(NULL);
}

const char *
util_read_int(const char *p, const char *end, long *out)
{
  char *endp = NULL;
  long v = strtol(p, &endp, 10);

  if(endp == p || endp > end)
    return(NULL);

  *out = v;
  return(endp);
}

const char *
util_skip_to_value(const char *p, const char *end)
{
  while(p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r'))
    p++;

  if(p >= end || *p != ':')
    return(NULL);

  p++;

  while(p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r'))
    p++;

  return(p);
}

// Time helpers

uint64_t
util_ms_since(const struct timespec *start)
{
  struct timespec now;
  int64_t ms;

  clock_gettime(CLOCK_MONOTONIC, &now);
  ms = (int64_t)(now.tv_sec - start->tv_sec) * 1000
      + (int64_t)(now.tv_nsec - start->tv_nsec) / 1000000;

  return(ms < 0 ? 0 : (uint64_t)ms);
}

// Encoders

size_t
util_b64_encode(const void *in, size_t in_len, char *out, size_t out_cap)
{
  static const char tbl[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

  const uint8_t *p = in;
  size_t need = ((in_len + 2) / 3) * 4 + 1;
  size_t o = 0;

  if(out == NULL || out_cap < need) return(0);

  for(size_t i = 0; i < in_len; i += 3)
  {
    uint32_t v = ((uint32_t)p[i]) << 16;

    if(i + 1 < in_len) v |= ((uint32_t)p[i + 1]) << 8;
    if(i + 2 < in_len) v |= (uint32_t)p[i + 2];

    out[o++] = tbl[(v >> 18) & 0x3f];
    out[o++] = tbl[(v >> 12) & 0x3f];
    out[o++] = (i + 1 < in_len) ? tbl[(v >> 6) & 0x3f] : '=';
    out[o++] = (i + 2 < in_len) ? tbl[v & 0x3f]        : '=';
  }

  out[o] = '\0';
  return(o);
}

size_t
util_b64url_encode(const void *in, size_t in_len, char *out, size_t out_cap)
{
  size_t n = util_b64_encode(in, in_len, out, out_cap);
  size_t i;

  if(n == 0) return(0);

  for(i = 0; i < n; i++)
  {
    if(out[i] == '+')      out[i] = '-';
    else if(out[i] == '/') out[i] = '_';
  }

  // Strip RFC 4648 §5 padding — JWT b64url is unpadded.
  while(n > 0 && out[n - 1] == '=')
    out[--n] = '\0';

  return(n);
}

// Decode one RFC 4648 standard-alphabet character to its 6-bit value,
// or -1 if the character is not part of the alphabet.
static int
util_b64_val(unsigned char c)
{
  if(c >= 'A' && c <= 'Z') return(c - 'A');
  if(c >= 'a' && c <= 'z') return(c - 'a' + 26);
  if(c >= '0' && c <= '9') return(c - '0' + 52);
  if(c == '+') return(62);
  if(c == '/') return(63);
  return(-1);
}

bool
util_b64_decode(const char *in, size_t in_len, void *out, size_t out_cap,
    size_t *written)
{
  const unsigned char *p = (const unsigned char *)in;
  unsigned char       *o = (unsigned char *)out;
  uint32_t             acc = 0;
  int                  nbits = 0;
  size_t               w = 0;

  if(in == NULL || out == NULL)
    return(FAIL);

  for(size_t i = 0; i < in_len; i++)
  {
    unsigned char c = p[i];
    int           v;

    if(c == '=')                 // padding — data ends here
      break;

    if(c == ' ' || c == '\t' || c == '\n' || c == '\r')
      continue;

    v = util_b64_val(c);

    if(v < 0)
      return(FAIL);

    acc = (acc << 6) | (uint32_t)v;
    nbits += 6;

    if(nbits >= 8)
    {
      nbits -= 8;

      if(w >= out_cap)
        return(FAIL);

      o[w++] = (unsigned char)((acc >> nbits) & 0xff);
    }
  }

  if(written != NULL)
    *written = w;

  return(SUCCESS);
}

// URL helpers

// True if c is a URL-body character (non-delimiter, non-whitespace).
static bool
util_is_url_char(unsigned char c)
{
  if(c <= 0x20 || c == 0x7f) return(false);
  if(c == '<' || c == '>' || c == '"' || c == '\'') return(false);

  return(true);
}

static int
util_url_hexval(char c)
{
  if(c >= '0' && c <= '9') return(c - '0');
  if(c >= 'a' && c <= 'f') return(c - 'a' + 10);
  if(c >= 'A' && c <= 'F') return(c - 'A' + 10);

  return(-1);
}

// Lowercase ASCII compare of n bytes. Returns 0 on match.
static int
util_strncasecmp_ascii(const char *a, const char *b, size_t n)
{
  for(size_t i = 0; i < n; i++)
  {
    int ca = tolower((unsigned char)a[i]);
    int cb = tolower((unsigned char)b[i]);

    if(ca != cb) return(ca - cb);
    if(ca == '\0') return(0);
  }

  return(0);
}

// Check whether the URL body [start, end) ends in a known image
// extension, possibly followed by a `?…` query string. Returns true on
// match.
static bool
util_url_has_image_ext(const char *start, const char *end)
{
  static const char *exts[] = { "jpeg", "jpg", "png", "gif", "webp", NULL };
  const char *q = NULL;
  const char *tail;
  const char *dot;
  size_t ext_len;

  // Locate query separator (if any) so the extension test runs on the
  // path portion only.
  for(const char *p = start; p < end; p++)
    if(*p == '?')
    {
      q = p;
      break;
    }

  tail = (q != NULL) ? q : end;

  // Find last '.' in the path portion.
  dot = NULL;
  for(const char *p = tail - 1; p >= start; p--)
    if(*p == '.')
    {
      dot = p;
      break;
    }

  if(dot == NULL || dot + 1 >= tail) return(false);

  ext_len = (size_t)(tail - (dot + 1));

  for(size_t i = 0; exts[i] != NULL; i++)
  {
    if(strlen(exts[i]) != ext_len) continue;
    if(util_strncasecmp_ascii(dot + 1, exts[i], ext_len) == 0)
      return(true);
  }

  return(false);
}

// Percent-decode a query value [v, v+len) into out as a query string
// encodes it ('+' is a space). Answers true only for an http(s) URL of
// URL-body characters that fits out_cap; a malformed triplet refuses
// rather than passing through as text it might not be. out is
// unspecified on false.
static bool
util_url_decode_target(const char *v, size_t len, char *out, size_t out_cap)
{
  size_t n = 0;

  for(size_t i = 0; i < len; i++)
  {
    unsigned char c = (unsigned char)v[i];

    if(c == '%')
    {
      int hi;
      int lo;

      if(i + 2 >= len) return(false);

      hi = util_url_hexval(v[i + 1]);
      lo = util_url_hexval(v[i + 2]);

      if(hi < 0 || lo < 0) return(false);

      c  = (unsigned char)((hi << 4) | lo);
      i += 2;
    }

    else if(c == '+')
      c = ' ';

    if(!util_is_url_char(c) || n + 1 >= out_cap) return(false);

    out[n++] = (char)c;
  }

  out[n] = '\0';

  return(util_strncasecmp_ascii(out, "https://", 8) == 0
      || util_strncasecmp_ascii(out, "http://", 7) == 0);
}

// The image a viewer link [url, url+len) wraps in its `url=` query
// parameter — reddit's www.reddit.com/media?url=https%3A%2F%2Fi.redd.it
// %2F….jpeg is the page that names it, and fetching that page gets an
// 8 KiB script shell (featreq #121). True, with the decoded image URL in
// out, when the first `url=` parameter decodes to an image URL. One
// level only, and nothing here gates the host: a fetch still owes
// util_url_is_safe_https(). out is unspecified on false.
static bool
util_url_wrapped_image(const char *url, size_t len, char *out, size_t out_cap)
{
  const char *end = url + len;
  const char *q   = memchr(url, '?', len);
  const char *hash;
  const char *body;

  if(q == NULL) return(false);

  hash = memchr(q, '#', (size_t)(end - q));

  if(hash != NULL) end = hash;

  for(const char *p = q + 1; p < end; )
  {
    const char *amp  = memchr(p, '&', (size_t)(end - p));
    const char *pend = (amp != NULL) ? amp : end;

    if(pend - p > 4 && util_strncasecmp_ascii(p, "url=", 4) == 0)
    {
      if(!util_url_decode_target(p + 4, (size_t)(pend - p - 4), out,
          out_cap))
        return(false);

      body = out + ((out[4] == ':') ? 7 : 8);
      return(util_url_has_image_ext(body, body + strlen(body)));
    }

    p = pend + 1;
  }

  return(false);
}

bool
util_find_image_url(const char *text, char *out, size_t out_cap)
{
  if(text == NULL || out == NULL || out_cap == 0) return(false);

  for(const char *p = text; *p != '\0'; p++)
  {
    const char *u = p;
    const char *end;
    size_t ulen;

    // Case-insensitive "http" match.
    if(util_strncasecmp_ascii(u, "http", 4) != 0) continue;
    u += 4;

    if(*u == 's' || *u == 'S') u++;

    if(u[0] != ':' || u[1] != '/' || u[2] != '/') continue;
    u += 3;

    // Consume URL body.
    end = u;
    while(*end != '\0' && util_is_url_char((unsigned char)*end))
      end++;

    if(end == u) continue;

    if(!util_url_has_image_ext(u, end))
    {
      if(util_url_wrapped_image(p, (size_t)(end - p), out, out_cap))
        return(true);

      continue;
    }

    ulen = (size_t)(end - p);

    // Fail closed when the URL would not fit — refuse to truncate.
    if(ulen + 1 > out_cap) return(false);

    memcpy(out, p, ulen);
    out[ulen] = '\0';
    return(true);
  }

  return(false);
}

// Query-parameter name fragments that mark a value as a credential. Matched
// case-insensitively as substrings, so this stays short and still covers the
// hyphenated and prefixed spellings services actually use.
static const char *const util_secret_frags[] = {
  "key", "token", "secret", "password", "passwd", "pass",
  "auth", "signature", "sig", "crumb", "credential", "session", "cookie",
};

// Mirrors kv.h's KV_REDACTED_VALUE without depending on it — util is a leaf.
static const char util_redaction[] = "[CENSORED]";

static bool
util_param_is_secret(const char *name, size_t len)
{
  char lower[64];
  size_t i;

  if(len == 0) return(false);

  if(len >= sizeof(lower))
    len = sizeof(lower) - 1;

  for(i = 0; i < len; i++)
    lower[i] = (char)tolower((unsigned char)name[i]);

  lower[len] = '\0';

  for(i = 0; i < sizeof(util_secret_frags) / sizeof(util_secret_frags[0]); i++)
    if(strstr(lower, util_secret_frags[i]) != NULL)
      return(true);

  return(false);
}

// Append [src,src+len) to out at *pos, never exceeding cap-1. Returns false
// once the buffer is full so the caller can stop early.
static bool
util_append(char *out, size_t cap, size_t *pos, const char *src, size_t len)
{
  if(*pos + len >= cap)
  {
    size_t fit = (*pos + 1 < cap) ? cap - *pos - 1 : 0;

    memcpy(out + *pos, src, fit);
    *pos += fit;
    return(false);
  }

  memcpy(out + *pos, src, len);
  *pos += len;
  return(true);
}

const char *
util_redact_url(const char *url, char *out, size_t out_cap)
{
  const char *q;
  const char *p;
  size_t pos = 0;

  if(out == NULL || out_cap == 0) return("");

  if(url == NULL)
  {
    out[0] = '\0';
    return(out);
  }

  q = strchr(url, '?');

  if(q == NULL)
  {
    snprintf(out, out_cap, "%s", url);
    return(out);
  }

  // Scheme, host and path are never secret — copy through the '?'.
  if(!util_append(out, out_cap, &pos, url, (size_t)(q - url) + 1))
  {
    out[pos] = '\0';
    return(out);
  }

  p = q + 1;

  while(*p != '\0')
  {
    const char *amp = strchr(p, '&');
    const char *end = (amp != NULL) ? amp : p + strlen(p);
    const char *eq  = memchr(p, '=', (size_t)(end - p));
    bool ok;

    if(eq != NULL && util_param_is_secret(p, (size_t)(eq - p)))
    {
      ok = util_append(out, out_cap, &pos, p, (size_t)(eq - p) + 1)
        && util_append(out, out_cap, &pos, util_redaction,
            sizeof(util_redaction) - 1);
    }

    else
      ok = util_append(out, out_cap, &pos, p, (size_t)(end - p));

    if(!ok) break;

    if(amp == NULL) break;

    if(!util_append(out, out_cap, &pos, "&", 1)) break;

    p = amp + 1;
  }

  out[pos] = '\0';
  return(out);
}

bool
util_url_is_safe_https(const char *url)
{
  struct in_addr addr;
  char host[256];
  size_t hlen;
  const char *p;
  const char *host_start;

  if(url == NULL) return(false);

  // Scheme must be exactly https://.
  if(util_strncasecmp_ascii(url, "https://", 8) != 0) return(false);

  host_start = url + 8;

  // A bracket introduces an IP literal and may introduce nothing else
  // (RFC 3986 §3.2.2), and every literal is refused below whatever it
  // addresses — so the bracket alone is the answer, and one wrapping
  // something unparsable is refused rather than retried as a name.
  // Refusing here is also why the scan below need not know brackets
  // exist: no bracketed host reaches it.
  if(*host_start == '[') return(false);

  // Host runs until ':', '/', '?', '#', or end; that colon introduces
  // a port.
  p = host_start;
  while(*p != '\0' && *p != ':' && *p != '/' && *p != '?' && *p != '#')
    p++;

  hlen = (size_t)(p - host_start);

  if(hlen == 0 || hlen >= sizeof(host)) return(false);

  for(size_t i = 0; i < hlen; i++)
    host[i] = (char)tolower((unsigned char)host_start[i]);

  host[hlen] = '\0';

  // localhost forms — names, so no literal test below reaches them.
  if(strcmp(host, "localhost") == 0)        return(false);
  if(strncmp(host, "localhost.", 10) == 0)  return(false);

  // Every IP literal is refused, whatever it addresses. Enumerating the
  // unsafe ranges would mean enumerating their spellings too, and
  // `2130706433`, `0x7f000001`, `0177.0.0.1` and `127.1` are all
  // 127.0.0.1 wearing a different hat. inet_aton() and not inet_pton()
  // precisely because it accepts that legacy set — as does the
  // getaddrinfo() curl resolves with, while inet_pton() parses none of
  // the four, so a range test built on it would pass every one. A
  // public literal is refused with them: this gate's URLs come out of
  // chat, where a bare address is not a real image host.
  if(inet_aton(host, &addr) == 1) return(false);

  return(true);
}

// IPv4 blocks no fetch from here may reach, as (network, prefix length).
// Host order; the caller converts once.
static const struct
{
  uint32_t net;
  uint8_t  len;
} util_ip4_private[] = {
  { 0x00000000u,  8 },   // 0.0.0.0/8        "this network"
  { 0x0a000000u,  8 },   // 10.0.0.0/8       RFC 1918
  { 0x64400000u, 10 },   // 100.64.0.0/10    CGNAT
  { 0x7f000000u,  8 },   // 127.0.0.0/8      loopback
  { 0xa9fe0000u, 16 },   // 169.254.0.0/16   link-local
  { 0xac100000u, 12 },   // 172.16.0.0/12    RFC 1918
  { 0xc0000000u, 24 },   // 192.0.0.0/24     IETF protocol assignments
  { 0xc0a80000u, 16 },   // 192.168.0.0/16   RFC 1918
  { 0xc6120000u, 15 },   // 198.18.0.0/15    benchmarking
  { 0xe0000000u,  4 },   // 224.0.0.0/4      multicast
  { 0xf0000000u,  4 },   // 240.0.0.0/4      reserved + broadcast
};

static bool
util_ip4_is_public(uint32_t a)
{
  for(size_t i = 0;
      i < sizeof(util_ip4_private) / sizeof(util_ip4_private[0]); i++)
  {
    uint32_t mask = 0xffffffffu << (32 - util_ip4_private[i].len);

    if((a & mask) == util_ip4_private[i].net)
      return(false);
  }

  return(true);
}

bool
util_ip_is_public(const char *ip)
{
  struct in_addr  a4;
  struct in6_addr a6;
  const uint8_t  *b;

  if(ip == NULL)
    return(false);

  if(inet_pton(AF_INET, ip, &a4) == 1)
    return(util_ip4_is_public(ntohl(a4.s_addr)));

  if(inet_pton(AF_INET6, ip, &a6) != 1)
    return(false);

  b = a6.s6_addr;

  // ::ffff:a.b.c.d and 64:ff9b::a.b.c.d carry an IPv4 address in the
  // low four bytes, and it is that address the packets reach.
  {
    static const uint8_t mapped[12] =
        { 0,0,0,0, 0,0,0,0, 0,0,0xff,0xff };
    static const uint8_t nat64[12] =
        { 0x00,0x64,0xff,0x9b, 0,0,0,0, 0,0,0,0 };

    if(memcmp(b, mapped, 12) == 0 || memcmp(b, nat64, 12) == 0)
      return(util_ip4_is_public(((uint32_t)b[12] << 24)
          | ((uint32_t)b[13] << 16) | ((uint32_t)b[14] << 8) | b[15]));
  }

  if(IN6_IS_ADDR_UNSPECIFIED(&a6) || IN6_IS_ADDR_LOOPBACK(&a6))
    return(false);

  if((b[0] & 0xfe) == 0xfc)                    // fc00::/7  unique local
    return(false);

  if(b[0] == 0xfe && (b[1] & 0xc0) == 0x80)    // fe80::/10 link-local
    return(false);

  if(b[0] == 0xff)                             // ff00::/8  multicast
    return(false);

  return(true);
}

// URL canonicalization

// Octets that carry no structural meaning wherever they appear, so
// encoding one changes its spelling and nothing else. The gen-delims
// `:/?#[]@` and the query's `&=+` are absent on purpose: decoding one
// of those rewrites what the URL is made of, not how it is written.
static bool
util_url_octet_is_bare(unsigned char c)
{
  if((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
      || (c >= '0' && c <= '9'))
    return(true);

  if(c == '\0') return(false);

  return(strchr("-._~!$'()*,;", (char)c) != NULL);
}

// Append the authority [host, host+len) at `pos`, lowercased, minus the
// scheme's default port and minus any label spelled "m" — the mobile
// mirror convention that made en.m.wikipedia.org a second page. The
// label goes only while two survive it, so m.co keeps its host.
static size_t
util_url_canon_host(char *out, size_t pos, const char *host, size_t len,
    bool https)
{
  const char *colon;
  const char *hend;
  const char *lp;
  size_t      labels = 0;
  size_t      mobile = 0;
  bool        drop_m;
  bool        first  = true;

  colon = memchr(host, ':', len);
  hend  = (colon != NULL) ? colon : host + len;

  for(lp = host; lp < hend; )
  {
    const char *dot  = memchr(lp, '.', (size_t)(hend - lp));
    const char *lend = (dot != NULL) ? dot : hend;

    labels++;

    if(lend - lp == 1 && (*lp == 'm' || *lp == 'M')) mobile++;

    lp = lend + 1;
  }

  drop_m = (mobile > 0 && labels - mobile >= 2);

  for(lp = host; lp < hend; )
  {
    const char *dot  = memchr(lp, '.', (size_t)(hend - lp));
    const char *lend = (dot != NULL) ? dot : hend;
    size_t      llen = (size_t)(lend - lp);

    if(!(drop_m && llen == 1 && (*lp == 'm' || *lp == 'M')))
    {
      if(!first) out[pos++] = '.';

      first = false;

      for(size_t i = 0; i < llen; i++)
        out[pos++] = (char)tolower((unsigned char)lp[i]);
    }

    lp = lend + 1;
  }

  if(colon != NULL)
  {
    const char *port = colon + 1;
    size_t      plen = (size_t)((host + len) - port);
    const char *dflt = https ? "443" : "80";
    size_t      dlen = https ? 3 : 2;

    // An empty port is the default port (RFC 3986 §3.2.3).
    if(plen != 0 && !(plen == dlen && memcmp(port, dflt, dlen) == 0))
    {
      out[pos++] = ':';
      memcpy(out + pos, port, plen);
      pos += plen;
    }
  }

  return(pos);
}

// Append [p, p+len) — path and query — with its percent-encoding
// normalized. A triplet whose octet needs no encoding is decoded; the
// rest keep theirs, uppercased. Anything that is not a well-formed
// triplet is a literal '%' and copied as one.
static size_t
util_url_canon_pq(char *out, size_t pos, const char *p, size_t len)
{
  static const char hex[] = "0123456789ABCDEF";

  for(size_t i = 0; i < len; i++)
  {
    int hi;
    int lo;

    if(p[i] != '%' || i + 2 >= len)
    {
      out[pos++] = p[i];
      continue;
    }

    hi = util_url_hexval(p[i + 1]);
    lo = util_url_hexval(p[i + 2]);

    if(hi < 0 || lo < 0)
    {
      out[pos++] = p[i];
      continue;
    }

    if(util_url_octet_is_bare((unsigned char)((hi << 4) | lo)))
      out[pos++] = (char)((hi << 4) | lo);

    else
    {
      out[pos++] = '%';
      out[pos++] = hex[hi];
      out[pos++] = hex[lo];
    }

    i += 2;
  }

  return(pos);
}

const char *
util_url_canon(const char *url, char *out, size_t out_cap)
{
  const char *host;
  const char *authority_end;
  const char *frag;
  size_t      len;
  size_t      pos;
  size_t      scheme_len;
  bool        https;

  if(out == NULL || out_cap == 0) return("");

  if(url == NULL)
  {
    out[0] = '\0';
    return(out);
  }

  https      = util_strncasecmp_ascii(url, "https://", 8) == 0;
  scheme_len = https ? 8 : 0;

  if(scheme_len == 0 && util_strncasecmp_ascii(url, "http://", 7) == 0)
    scheme_len = 7;

  len = strlen(url);

  // Canonicalizing never adds more than the one byte an empty path
  // costs, so this single test up front is what makes every write
  // below fit — and a URL too long to canonicalize is stored as it
  // arrived rather than as a prefix of itself.
  if(scheme_len == 0 || out_cap < len + 2)
  {
    strlcpy(out, url, out_cap);
    return(out);
  }

  host = url + scheme_len;

  authority_end = host;
  while(*authority_end != '\0' && *authority_end != '/'
      && *authority_end != '?' && *authority_end != '#')
    authority_end++;

  // Userinfo is case-sensitive and an IP literal is bracketed rather
  // than dotted; neither shape belongs to a page this is asked to
  // name, so both keep the URL they arrived with.
  if(memchr(host, '@', (size_t)(authority_end - host)) != NULL
      || *host == '[')
  {
    strlcpy(out, url, out_cap);
    return(out);
  }

  memcpy(out, https ? "https://" : "http://", scheme_len);
  pos = scheme_len;

  pos = util_url_canon_host(out, pos, host,
      (size_t)(authority_end - host), https);

  // A fragment is resolved by the client, so two URLs differing only
  // there fetched the same bytes.
  frag = strchr(authority_end, '#');

  if(frag == NULL) frag = url + len;

  // An empty path is "/" (RFC 3986 §6.2.3), whether or not a query
  // follows it.
  if(authority_end == frag || *authority_end != '/')
    out[pos++] = '/';

  pos = util_url_canon_pq(out, pos, authority_end,
      (size_t)(frag - authority_end));

  out[pos] = '\0';
  return(out);
}

// HTML character references

// Encode a Unicode code point as UTF-8 into buf (up to 4 bytes). Returns
// the byte count, or 0 for an out-of-range point.
static size_t
util_utf8_encode(long cp, char *buf)
{
  if(cp < 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
    return(0);

  if(cp < 0x80)
  {
    buf[0] = (char)cp;
    return(1);
  }

  if(cp < 0x800)
  {
    buf[0] = (char)(0xC0 | (cp >> 6));
    buf[1] = (char)(0x80 | (cp & 0x3F));
    return(2);
  }

  if(cp < 0x10000)
  {
    buf[0] = (char)(0xE0 | (cp >> 12));
    buf[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
    buf[2] = (char)(0x80 | (cp & 0x3F));
    return(3);
  }

  buf[0] = (char)(0xF0 | (cp >> 18));
  buf[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
  buf[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
  buf[3] = (char)(0x80 | (cp & 0x3F));
  return(4);
}

size_t
util_html_entity(const char *s, size_t len, char out[4], size_t *out_len)
{
  // HTML's names for U+00A0 to U+00FF, in order.
  static const char *const latin1[] = {
    "nbsp", "iexcl", "cent", "pound", "curren", "yen", "brvbar", "sect",
    "uml", "copy", "ordf", "laquo", "not", "shy", "reg", "macr",
    "deg", "plusmn", "sup2", "sup3", "acute", "micro", "para", "middot",
    "cedil", "sup1", "ordm", "raquo", "frac14", "frac12", "frac34", "iquest",
    "Agrave", "Aacute", "Acirc", "Atilde", "Auml", "Aring", "AElig", "Ccedil",
    "Egrave", "Eacute", "Ecirc", "Euml", "Igrave", "Iacute", "Icirc", "Iuml",
    "ETH", "Ntilde", "Ograve", "Oacute", "Ocirc", "Otilde", "Ouml", "times",
    "Oslash", "Ugrave", "Uacute", "Ucirc", "Uuml", "Yacute", "THORN", "szlig",
    "agrave", "aacute", "acirc", "atilde", "auml", "aring", "aelig", "ccedil",
    "egrave", "eacute", "ecirc", "euml", "igrave", "iacute", "icirc", "iuml",
    "eth", "ntilde", "ograve", "oacute", "ocirc", "otilde", "ouml", "divide",
    "oslash", "ugrave", "uacute", "ucirc", "uuml", "yacute", "thorn", "yuml"
  };

  static const struct
  {
    const char *name;
    long        cp;
  } named[] = {
    { "amp", '&' }, { "lt", '<' }, { "gt", '>' }, { "quot", '"' },
    { "AMP", '&' }, { "LT", '<' }, { "GT", '>' }, { "QUOT", '"' },
    { "apos", '\'' }, { "hellip", 0x2026 }, { "mdash", 0x2014 },
    { "ndash", 0x2013 }, { "lsquo", 0x2018 }, { "rsquo", 0x2019 },
    { "ldquo", 0x201C }, { "rdquo", 0x201D }, { "trade", 0x2122 },
    { "bull", 0x2022 }, { "euro", 0x20AC },
  };

  char   body[12];
  size_t n  = 0;
  long   cp = 0;

  // The longest reference known here has ten bytes between '&' and ';'.
  while(n + 1 < len && n + 1 < sizeof(body) && s[n + 1] != ';'
      && s[n + 1] != '\0')
  {
    body[n] = s[n + 1];
    n++;
  }

  if(n == 0 || n + 1 >= len || s[n + 1] != ';')
    return(0);

  body[n] = '\0';

  if(body[0] == '#')
  {
    const bool  hex    = body[1] == 'x' || body[1] == 'X';
    const char *digits = body + (hex ? 2 : 1);
    char       *end;

    // strtol would take a sign or a leading space.
    if(!isxdigit((unsigned char)digits[0]))
      return(0);

    cp = strtol(digits, &end, hex ? 16 : 10);

    // The C1 controls name no character.
    if(*end != '\0' || (cp >= 0x80 && cp < 0xA0))
      return(0);
  }

  else
  {
    for(size_t i = 0; i < sizeof(named) / sizeof(named[0]); i++)
      if(strcmp(body, named[i].name) == 0)
        cp = named[i].cp;

    for(size_t i = 0; i < sizeof(latin1) / sizeof(latin1[0]); i++)
      if(strcmp(body, latin1[i]) == 0)
        cp = 0xA0 + (long)i;
  }

  // NUL, and a name this does not know.
  if(cp == 0)
    return(0);

  if(cp < 0x20 || cp == 0x7F || cp == 0xA0)
    cp = ' ';

  *out_len = util_utf8_encode(cp, out);
  return(*out_len > 0 ? n + 2 : 0);
}

// In place because a reference is never shorter than what it decodes to.
void
util_html_decode(char *s)
{
  size_t len = strlen(s);
  size_t w   = 0;

  for(size_t r = 0; r < len; )
  {
    char   glyph[4];
    size_t glen = 0;
    size_t took = s[r] == '&'
        ? util_html_entity(s + r, len - r, glyph, &glen) : 0;

    if(took == 0)
    {
      s[w++] = s[r++];
      continue;
    }

    memcpy(s + w, glyph, glen);
    w += glen;
    r += took;
  }

  s[w] = '\0';
}

// eventfd wake / drain

void
util_evfd_wake(int fd, const char *ctx)
{
  uint64_t val = 1;

  if(write(fd, &val, sizeof(val)) == (ssize_t)sizeof(val))
    return;

  clam(CLAM_WARN, ctx, "eventfd wake failed: %s", strerror(errno));
}

void
util_evfd_drain(int fd, const char *ctx)
{
  uint64_t val;

  if(read(fd, &val, sizeof(val)) == (ssize_t)sizeof(val))
    return;

  // The fd is non-blocking and the wake is level-triggered, so an empty
  // counter means a concurrent reader got there first.
  if(errno == EAGAIN || errno == EWOULDBLOCK)
    return;

  clam(CLAM_WARN, ctx, "eventfd drain failed: %s", strerror(errno));
}
