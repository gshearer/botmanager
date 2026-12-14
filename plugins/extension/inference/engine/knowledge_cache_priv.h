#ifndef BM_KNOWLEDGE_CACHE_PRIV_H
#define BM_KNOWLEDGE_CACHE_PRIV_H

// Corpus vectors in memory. A search used to read every vector of its
// corpora from the database; it now asks only which ids are there, reads
// the ones it does not hold and drops the ones that are gone. That is
// right whoever wrote or deleted a row, because a chunk's vector never
// changes: its text does not, and a new embed model is a new cache.
//
// ⚠ No lock. Everything below belongs to the search worker
// (INF_WORK_SEARCH), which runs one search at a time, and to
// knowledge_exit() once that worker has stopped. Only the totals may be
// read from anywhere.

#include "knowledge_priv.h"

// Vectors to one allocation. The allocator journals every allocation and
// the whole daemon walks that journal, so tens of thousands of small ones
// would slow down everybody.
#define KNOWLEDGE_CACHE_BLOCK  512

typedef struct
{
  int64_t   id;
  uint32_t  slot;       // which vector: blocks[slot / BLOCK], slot % BLOCK
} knowledge_cache_row_t;

// One corpus under one model. Vectors are kept at unit length, so a dot
// product with a unit query is the cosine.
typedef struct knowledge_cache
{
  char                    corpus[KNOWLEDGE_CORPUS_NAME_SZ];
  char                    model [KNOWLEDGE_EMBED_MODEL_SZ];
  uint32_t                dim;

  knowledge_cache_row_t  *rows;        // ascending id
  size_t                  n;
  size_t                  cap;

  float                 **blocks;
  size_t                  n_blocks;
  uint32_t               *spare;       // unused slots, last out first
  size_t                  n_spare;

  struct knowledge_cache *next;
} knowledge_cache_t;

// Make the cache hold no id outside `ids` (ascending, distinct), and write
// the ones it lacks to `missing`, which has room for n. Returns how many.
size_t knowledge_cache_sync(knowledge_cache_t *c, const int64_t *ids,
    size_t n, int64_t *missing);

// Add one vector of c->dim floats. `id` must not be held already.
void knowledge_cache_add(knowledge_cache_t *c, int64_t id, const float *vec);

// Score every row against `unit_q` times `weight` into r->dense, and stamp
// the score onto any lexical candidate met on the way.
void knowledge_cache_scan(const knowledge_cache_t *c, const float *unit_q,
    float weight, knowledge_rank_t *r);

// Free what the cache holds, leaving it empty and usable.
void knowledge_cache_clear(knowledge_cache_t *c);

// Scale to unit length; a zero vector stays zero and scores 0.
void knowledge_vec_unit(const float *in, uint32_t dim, float *out);

// The cosine channel of one retrieval: refresh each corpus, then scan it.
void knowledge_cache_search(const knowledge_corpus_weight_t *w, size_t n_w,
    const char *model, knowledge_rank_t *r);

void knowledge_cache_totals(size_t *rows, size_t *bytes);
void knowledge_cache_exit(void);

#endif // BM_KNOWLEDGE_CACHE_PRIV_H
