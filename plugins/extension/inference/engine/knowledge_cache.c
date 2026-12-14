// botmanager — MIT
// The knowledge store's vectors in memory, and the cosine scan over them.

#include "knowledge_cache_priv.h"

#include "db.h"

#include <inttypes.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Vectors one SELECT fetches. As text they are eight bytes a float, so
// this is what bounds the memory a first load takes beyond the vectors.
#define KNOWLEDGE_CACHE_FETCH  512

// Independent sums in the dot product, which is what lets the compiler
// add them side by side.
#define KNOWLEDGE_DOT_LANES    16

static knowledge_cache_t *knowledge_caches = NULL;

static _Atomic size_t     knowledge_cache_rows  = 0;
static _Atomic size_t     knowledge_cache_bytes = 0;

static float *
knowledge_cache_vec(const knowledge_cache_t *c, uint32_t slot)
{
  return(c->blocks[slot / KNOWLEDGE_CACHE_BLOCK]
      + (size_t)(slot % KNOWLEDGE_CACHE_BLOCK) * c->dim);
}

static void *
knowledge_cache_grow(void *p, const char *what, size_t sz)
{
  return(p == NULL ? mem_alloc("knowledge", what, sz) : mem_realloc(p, sz));
}

void
knowledge_vec_unit(const float *in, uint32_t dim, float *out)
{
  double sum = 0.0;
  double scale;

  for(uint32_t i = 0; i < dim; i++)
    sum += (double)in[i] * (double)in[i];

  scale = sum > 0.0 ? 1.0 / sqrt(sum) : 0.0;

  for(uint32_t i = 0; i < dim; i++)
    out[i] = (float)((double)in[i] * scale);
}

static float
knowledge_dot(const float *a, const float *b, uint32_t dim)
{
  float    lane[KNOWLEDGE_DOT_LANES] = { 0 };
  float    sum = 0.0f;
  uint32_t i   = 0;

  for(; i + KNOWLEDGE_DOT_LANES <= dim; i += KNOWLEDGE_DOT_LANES)
    for(uint32_t j = 0; j < KNOWLEDGE_DOT_LANES; j++)
      lane[j] += a[i + j] * b[i + j];

  for(; i < dim; i++)
    sum += a[i] * b[i];

  for(uint32_t j = 0; j < KNOWLEDGE_DOT_LANES; j++)
    sum += lane[j];

  return(sum);
}

void
knowledge_cache_clear(knowledge_cache_t *c)
{
  for(size_t i = 0; i < c->n_blocks; i++)
    mem_free(c->blocks[i]);

  if(c->blocks != NULL)
    mem_free(c->blocks);

  if(c->spare != NULL)
    mem_free(c->spare);

  if(c->rows != NULL)
    mem_free(c->rows);

  c->blocks   = NULL;
  c->spare    = NULL;
  c->rows     = NULL;
  c->n_blocks = 0;
  c->n_spare  = 0;
  c->n        = 0;
  c->cap      = 0;
}

size_t
knowledge_cache_sync(knowledge_cache_t *c, const int64_t *ids, size_t n,
    int64_t *missing)
{
  size_t kept   = 0;
  size_t lacked = 0;
  size_t i      = 0;

  if(n == 0)
  {
    knowledge_cache_clear(c);
    return(0);
  }

  for(size_t k = 0; k < c->n; k++)
  {
    const knowledge_cache_row_t row = c->rows[k];

    while(i < n && ids[i] < row.id)
      missing[lacked++] = ids[i++];

    if(i < n && ids[i] == row.id)
    {
      c->rows[kept++] = row;
      i++;
    }

    else
      c->spare[c->n_spare++] = row.slot;
  }

  while(i < n)
    missing[lacked++] = ids[i++];

  c->n = kept;
  return(lacked);
}

void
knowledge_cache_add(knowledge_cache_t *c, int64_t id, const float *vec)
{
  uint32_t slot;
  size_t   pos;

  if(c->n == c->cap)
  {
    c->cap  = c->cap > 0 ? c->cap * 2 : KNOWLEDGE_CACHE_BLOCK;
    c->rows = knowledge_cache_grow(c->rows, "cache_rows",
        c->cap * sizeof(*c->rows));
  }

  if(c->n_spare == 0)
  {
    uint32_t first = (uint32_t)(c->n_blocks * KNOWLEDGE_CACHE_BLOCK);

    c->n_blocks++;
    c->blocks = knowledge_cache_grow(c->blocks, "cache_blocks",
        c->n_blocks * sizeof(*c->blocks));
    c->spare  = knowledge_cache_grow(c->spare, "cache_spare",
        c->n_blocks * KNOWLEDGE_CACHE_BLOCK * sizeof(*c->spare));

    c->blocks[c->n_blocks - 1] = mem_alloc("knowledge", "cache_vecs",
        (size_t)KNOWLEDGE_CACHE_BLOCK * c->dim * sizeof(float));

    for(uint32_t k = KNOWLEDGE_CACHE_BLOCK; k > 0; k--)
      c->spare[c->n_spare++] = first + k - 1;
  }

  slot = c->spare[--c->n_spare];
  knowledge_vec_unit(vec, c->dim, knowledge_cache_vec(c, slot));

  // Rows arrive in id order almost always, so this rarely moves anything.
  for(pos = c->n; pos > 0 && c->rows[pos - 1].id > id; pos--)
    c->rows[pos] = c->rows[pos - 1];

  c->rows[pos] = (knowledge_cache_row_t){ .id = id, .slot = slot };
  c->n++;
}

void
knowledge_cache_scan(const knowledge_cache_t *c, const float *unit_q,
    float weight, knowledge_rank_t *r)
{
  for(size_t i = 0; i < c->n; i++)
  {
    int64_t id    = c->rows[i].id;
    float   score = weight * knowledge_dot(unit_q,
        knowledge_cache_vec(c, c->rows[i].slot), c->dim);

    knowledge_topk_insert(r->dense, r->dense_cap, &r->n_dense, id, score);

    // The lexical candidates are a handful of ids against a corpus-wide
    // walk, so a linear probe here costs nothing measurable beside the
    // dot product that produced `score`.
    for(size_t j = 0; j < r->n_lex; j++)
      if(r->lex[j].id == id)
      {
        r->lex[j].cos = score;
        break;
      }
  }
}

// The database half

bool
knowledge_hex_to_vec(const char *cell, uint32_t dim, float *out)
{
  size_t         n_bytes = (size_t)dim * sizeof(float);
  unsigned char *bytes   = (unsigned char *)out;

  if(cell[0] != '\\' || cell[1] != 'x' || strlen(cell + 2) != n_bytes * 2)
    return(FAIL);

  cell += 2;

  for(size_t i = 0; i < n_bytes * 2; i++)
  {
    char          ch = cell[i];
    unsigned char v;

    if(ch >= '0' && ch <= '9')
      v = (unsigned char)(ch - '0');

    else if(ch >= 'a' && ch <= 'f')
      v = (unsigned char)(ch - 'a' + 10);

    else if(ch >= 'A' && ch <= 'F')
      v = (unsigned char)(ch - 'A' + 10);

    else
      return(FAIL);

    bytes[i / 2] = (i & 1) == 0 ? (unsigned char)(v << 4)
        : (unsigned char)(bytes[i / 2] | v);
  }

  return(SUCCESS);
}

// Read `n` vectors by id into the cache. One that has gone meanwhile is
// simply not added, and the next search asks again.
static void
knowledge_cache_fetch(knowledge_cache_t *c, const int64_t *ids, size_t n)
{
  size_t       cap = 128 + n * 21;         // a bigint and its comma
  char        *sql = mem_alloc("knowledge", "cache_sql", cap);
  float       *vec = mem_alloc("knowledge", "cache_vec",
      c->dim * sizeof(*vec));
  db_result_t *res = db_result_alloc();
  size_t       len;

  len = (size_t)snprintf(sql, cap, "SELECT chunk_id, vec"
      " FROM knowledge_chunk_embeddings WHERE chunk_id IN (");

  for(size_t i = 0; i < n; i++)
    len += (size_t)snprintf(sql + len, cap - len, "%s%" PRId64,
        i > 0 ? "," : "", ids[i]);

  strlcat(sql, ") ORDER BY chunk_id", cap);

  if(db_query(sql, res) == SUCCESS && res->ok)
    for(uint32_t i = 0; i < res->rows; i++)
    {
      const char *id_s  = db_result_get(res, i, 0);
      const char *vec_s = db_result_get(res, i, 1);

      if(id_s != NULL && vec_s != NULL
          && knowledge_hex_to_vec(vec_s, c->dim, vec) == SUCCESS)
        knowledge_cache_add(c, (int64_t)strtoll(id_s, NULL, 10), vec);
    }

  else
    clam(CLAM_WARN, "knowledge", "cache fetch: %s", res->error);

  db_result_free(res);
  mem_free(vec);
  mem_free(sql);
}

// Bring one corpus up to date with the database.
static void
knowledge_cache_refresh(knowledge_cache_t *c)
{
  char         dim[16];
  const char  *params[] = { c->corpus, c->model, dim };
  db_result_t *res      = db_result_alloc();
  int64_t     *ids;
  int64_t     *missing;
  size_t       had      = c->n;
  size_t       lacked;

  snprintf(dim, sizeof(dim), "%u", c->dim);

  if(db_query_params("SELECT e.chunk_id"
      " FROM knowledge_chunk_embeddings e JOIN knowledge_chunks x"
      " ON e.chunk_id = x.id"
      " WHERE x.corpus = $1::text AND e.model = $2::text AND e.dim = $3::int"
      " ORDER BY e.chunk_id", params, 3, res) != SUCCESS || !res->ok)
  {
    clam(CLAM_WARN, "knowledge", "cache refresh: %s", res->error);
    db_result_free(res);
    return;
  }

  ids     = mem_alloc("knowledge", "cache_ids",
      (res->rows + 1) * sizeof(*ids));
  missing = mem_alloc("knowledge", "cache_missing",
      (res->rows + 1) * sizeof(*missing));

  for(uint32_t i = 0; i < res->rows; i++)
    ids[i] = (int64_t)strtoll(db_result_get(res, i, 0), NULL, 10);

  lacked = knowledge_cache_sync(c, ids, res->rows, missing);
  db_result_free(res);

  if(lacked > 0 || c->n < had)
    clam(CLAM_DEBUG, "knowledge", "cache corpus=%s reads=%zu drops=%zu",
        c->corpus, lacked, had - c->n);

  for(size_t i = 0; i < lacked; i += KNOWLEDGE_CACHE_FETCH)
    knowledge_cache_fetch(c, missing + i,
        lacked - i < KNOWLEDGE_CACHE_FETCH ? lacked - i
            : KNOWLEDGE_CACHE_FETCH);

  mem_free(missing);
  mem_free(ids);
}

// The cache for a corpus, emptied first if the model has changed.
static knowledge_cache_t *
knowledge_cache_of(const char *corpus, const char *model, uint32_t dim)
{
  knowledge_cache_t *c = knowledge_caches;

  while(c != NULL && strcmp(c->corpus, corpus) != 0)
    c = c->next;

  if(c == NULL)
  {
    c = mem_alloc("knowledge", "cache", sizeof(*c));
    strlcpy(c->corpus, corpus, sizeof(c->corpus));
    c->next          = knowledge_caches;
    knowledge_caches = c;
  }

  if(c->dim != dim || strcmp(c->model, model) != 0)
  {
    knowledge_cache_clear(c);
    strlcpy(c->model, model, sizeof(c->model));
    c->dim = dim;
  }

  return(c);
}

void
knowledge_cache_search(const knowledge_corpus_weight_t *w, size_t n_w,
    const char *model, knowledge_rank_t *r)
{
  float *unit_q = mem_alloc("knowledge", "cache_query",
      r->dim * sizeof(*unit_q));
  size_t rows  = 0;
  size_t bytes = 0;

  knowledge_vec_unit(r->qvec, r->dim, unit_q);

  for(size_t i = 0; i < n_w; i++)
  {
    knowledge_cache_t *c;
    size_t             k = 0;

    // A corpus bound twice is scanned once, at its first weight.
    while(k < i && strcmp(w[k].name, w[i].name) != 0)
      k++;

    if(k < i)
      continue;

    c = knowledge_cache_of(w[i].name, model, r->dim);
    knowledge_cache_refresh(c);
    knowledge_cache_scan(c, unit_q, w[i].weight, r);
  }

  mem_free(unit_q);

  for(const knowledge_cache_t *c = knowledge_caches; c != NULL; c = c->next)
  {
    rows  += c->n;
    bytes += c->n_blocks * KNOWLEDGE_CACHE_BLOCK * c->dim * sizeof(float);
  }

  knowledge_cache_rows  = rows;
  knowledge_cache_bytes = bytes;
}

void
knowledge_cache_totals(size_t *rows, size_t *bytes)
{
  *rows  = knowledge_cache_rows;
  *bytes = knowledge_cache_bytes;
}

void
knowledge_cache_exit(void)
{
  while(knowledge_caches != NULL)
  {
    knowledge_cache_t *c = knowledge_caches;

    knowledge_caches = c->next;
    knowledge_cache_clear(c);
    mem_free(c);
  }

  knowledge_cache_rows  = 0;
  knowledge_cache_bytes = 0;
}
