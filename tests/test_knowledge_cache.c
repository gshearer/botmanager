// botmanager — MIT
// Corpus vectors in memory: what a refresh keeps, drops and asks for, and
// whether each id still answers with its own vector afterwards.

#include "test.h"
#include "knowledge_cache_priv.h"

#include <math.h>
#include <string.h>

#define SUITE "knowledge_cache"
#define DIM   37               // not a multiple of the dot product's lanes
#define MANY  1500             // crosses blocks

// A vector only `id` has.
static void
vec_of(int64_t id, float *out)
{
  for(uint32_t i = 0; i < DIM; i++)
    out[i] = (float)sin((double)id * 1.7 + (double)i * (1.0 + (double)id / 97.0));
}

// Refresh to `ids`, reading what is missing the way the database half does.
// Returns how many were read.
static size_t
refresh(knowledge_cache_t *c, const int64_t *ids, size_t n)
{
  int64_t missing[MANY];
  size_t  m = knowledge_cache_sync(c, ids, n, missing);
  float   v[DIM];

  for(size_t i = 0; i < m; i++)
  {
    vec_of(missing[i], v);
    knowledge_cache_add(c, missing[i], v);
  }

  return(m);
}

// Does the cache hold exactly `ids`, in order, each under its own vector?
static bool
holds(const knowledge_cache_t *c, const int64_t *ids, size_t n)
{
  if(c->n != n)
    return(false);

  for(size_t i = 0; i < n; i++)
  {
    knowledge_rank_t r = { .dim = DIM, .dense_cap = 1 };
    float            v[DIM];
    float            unit[DIM];

    if(c->rows[i].id != ids[i])
      return(false);

    vec_of(ids[i], v);
    knowledge_vec_unit(v, DIM, unit);
    knowledge_cache_scan(c, unit, 1.0f, &r);

    if(r.n_dense != 1 || r.dense[0].id != ids[i]
        || fabsf(r.dense[0].score - 1.0f) > 1e-5f)
      return(false);
  }

  return(true);
}

static void
case_refresh(void)
{
  static int64_t    ids[MANY];
  knowledge_cache_t c = { .dim = DIM };
  size_t            n = 0;
  size_t            blocks;

  for(int64_t id = 1; id <= MANY; id++)
    ids[n++] = id;

  test_check_sz(SUITE, "a first refresh reads every row", MANY,
      refresh(&c, ids, n));
  test_check_bool(SUITE, "and files each under its id", true,
      holds(&c, ids, n));
  test_check_sz(SUITE, "an unchanged corpus reads nothing", 0,
      refresh(&c, ids, n));

  // Every third row goes; the rest keep their vectors.
  n = 0;

  for(int64_t id = 1; id <= MANY; id++)
    if(id % 3 != 0)
      ids[n++] = id;

  test_check_sz(SUITE, "deleted rows read nothing", 0, refresh(&c, ids, n));
  test_check_bool(SUITE, "and are gone", true, holds(&c, ids, n));

  // A late vector for an old id, and new ids, land in the freed slots.
  blocks = c.n_blocks;
  n      = 0;

  for(int64_t id = 1; id <= MANY; id++)
    if(id % 3 != 0 || id % 2 == 0)
      ids[n++] = id;

  ids[n++] = MANY + 7;
  test_check_sz(SUITE, "only what is new is read", MANY / 6 + 1,
      refresh(&c, ids, n));
  test_check_bool(SUITE, "an id between two others is filed there", true,
      holds(&c, ids, n));
  test_check_sz(SUITE, "freed room is used again", blocks, c.n_blocks);

  refresh(&c, ids, 0);
  test_check_bool(SUITE, "an emptied corpus holds no memory", true,
      c.n == 0 && c.blocks == NULL && c.rows == NULL);

  test_check_sz(SUITE, "and can be filled again", 2, refresh(&c, ids, 2));
  test_check_bool(SUITE, "correctly", true, holds(&c, ids, 2));
  knowledge_cache_clear(&c);
}

static void
case_score(void)
{
  knowledge_cache_t c    = { .dim = DIM };
  knowledge_rank_t  r    = { .dim = DIM, .dense_cap = 3 };
  int64_t           id   = 5;
  float             q[DIM];
  float             unit[DIM];
  float             v[DIM];
  float             zero[DIM] = { 0 };
  double            dot = 0.0, nq = 0.0, nv = 0.0;

  vec_of(5, v);
  vec_of(6, q);

  for(uint32_t i = 0; i < DIM; i++)
  {
    q[i] *= 9.0f;
    dot  += (double)q[i] * v[i];
    nq   += (double)q[i] * q[i];
    nv   += (double)v[i] * v[i];
  }

  refresh(&c, &id, 1);
  knowledge_cache_add(&c, 8, zero);

  r.lex[0].id = 5;
  r.n_lex     = 1;

  knowledge_vec_unit(q, DIM, unit);
  knowledge_cache_scan(&c, unit, 0.4f, &r);

  test_check_bool(SUITE, "a score is the cosine times the weight", true,
      r.n_dense == 2 && fabs((double)r.lex[0].cos
          - 0.4 * dot / sqrt(nq * nv)) < 1e-6);
  test_check_bool(SUITE, "a zero vector scores zero", true,
      (r.dense[0].id == 8 ? r.dense[0].score : r.dense[1].score) == 0.0f);
  knowledge_cache_clear(&c);
}

static void
case_hex(void)
{
  float v[2];

  test_check_bool(SUITE, "a cell reads as little-endian floats", true,
      knowledge_hex_to_vec("\\x0000803f000000C0", 2, v) == SUCCESS
          && v[0] == 1.0f && v[1] == -2.0f);
  test_check_bool(SUITE, "a short cell is refused", true,
      knowledge_hex_to_vec("\\x0000803f", 2, v) == FAIL);
  test_check_bool(SUITE, "and one that is not hex", true,
      knowledge_hex_to_vec("\\x0000803f0000zzC0", 2, v) == FAIL);
}

int
main(void)
{
  mem_init();

  case_refresh();
  case_score();
  case_hex();

  return(test_report(SUITE));
}
