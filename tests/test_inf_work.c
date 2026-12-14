// botmanager — MIT
// The inference engine's worker: in order, one at a time, nothing lost.

#include "test.h"
#include "work_priv.h"

#include "alloc.h"
#include "clam.h"
#include "pool.h"
#include "task.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#define SUITE      "inf_work"
#define SENDERS    4
#define PER_SENDER 500

typedef struct
{
  uint32_t sender;
  uint32_t seq;
} piece_t;

static piece_t          pieces[SENDERS][PER_SENDER];
static uint32_t         next_seq[SENDERS];   // plain: the worker's promise
static uint32_t         ran;                 // is what makes these safe
static bool             in_order = true;
static _Atomic uint32_t inside;
static _Atomic bool     overlapped;

static void
piece_run(void *arg)
{
  const piece_t *p = arg;

  if(atomic_fetch_add(&inside, 1) != 0)
    overlapped = true;

  if(p->seq != next_seq[p->sender]++)
    in_order = false;

  ran++;
  atomic_fetch_sub(&inside, 1);
}

static void *
sender_run(void *arg)
{
  uint32_t me = *(const uint32_t *)arg;

  for(uint32_t i = 0; i < PER_SENDER; i++)
  {
    pieces[me][i] = (piece_t){ .sender = me, .seq = i };
    inf_work_submit(piece_run, &pieces[me][i]);
  }

  return(NULL);
}

// A piece that hands over another, the way a digest closes its job.
static void
piece_chain(void *arg)
{
  uint32_t *left = arg;

  if(--*left > 0)
    inf_work_submit(piece_chain, left);
}

static void
mark(void *arg)
{
  *(bool *)arg = true;
}

int
main(void)
{
  pthread_t th[SENDERS];
  uint32_t  ids[SENDERS];
  uint32_t  chain = 50;
  bool      late  = false;

  mem_init();
  clam_init();
  task_init();
  pool_init();

  for(uint32_t i = 0; i < SENDERS; i++)
  {
    ids[i] = i;
    pthread_create(&th[i], NULL, sender_run, &ids[i]);
  }

  for(uint32_t i = 0; i < SENDERS; i++)
    pthread_join(th[i], NULL);

  inf_work_submit(piece_chain, &chain);

  test_check_sz(SUITE, "stop leaves nothing waiting", 0, inf_work_stop());
  test_check_sz(SUITE, "every piece ran", SENDERS * PER_SENDER, ran);
  test_check_bool(SUITE, "each sender's pieces ran in order", true, in_order);
  test_check_bool(SUITE, "never two at once", false, overlapped);
  test_check_sz(SUITE, "a piece handed over by a piece ran", 0, chain);

  inf_work_submit(mark, &late);
  test_check_bool(SUITE, "after stop a piece runs where it is handed over",
      true, late);

  return(test_report(SUITE));
}
