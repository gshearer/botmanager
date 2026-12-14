// botmanager — MIT
// The inference engine's workers: in order, one at a time, nothing lost.

#include "test.h"
#include "work_priv.h"

#include "alloc.h"
#include "clam.h"
#include "pool.h"
#include "task.h"

#include <pthread.h>
#include <semaphore.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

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
static bool             lanes_apart;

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
    inf_work_submit(INF_WORK_STORE, piece_run, &pieces[me][i]);
  }

  return(NULL);
}

// A piece that hands over another, the way a digest closes its job.
static void
piece_chain(void *arg)
{
  uint32_t *left = arg;

  if(--*left > 0)
    inf_work_submit(INF_WORK_STORE, piece_chain, left);
}

// Holds its lane until the other one has run something.
static void
wait_for_search(void *arg)
{
  struct timespec deadline;

  clock_gettime(CLOCK_REALTIME, &deadline);
  deadline.tv_sec += 5;
  lanes_apart = sem_timedwait((sem_t *)arg, &deadline) == 0;
}

static void
search_run(void *arg)
{
  sem_post((sem_t *)arg);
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
  sem_t     searched;

  mem_init();
  clam_init();
  task_init();
  pool_init();

  sem_init(&searched, 0, 0);
  inf_work_submit(INF_WORK_STORE, wait_for_search, &searched);
  inf_work_submit(INF_WORK_SEARCH, search_run, &searched);

  for(uint32_t i = 0; i < SENDERS; i++)
  {
    ids[i] = i;
    pthread_create(&th[i], NULL, sender_run, &ids[i]);
  }

  for(uint32_t i = 0; i < SENDERS; i++)
    pthread_join(th[i], NULL);

  inf_work_submit(INF_WORK_STORE, piece_chain, &chain);

  test_check_sz(SUITE, "stop leaves nothing waiting", 0, inf_work_stop());
  test_check_sz(SUITE, "every piece ran", SENDERS * PER_SENDER, ran);
  test_check_bool(SUITE, "each sender's pieces ran in order", true, in_order);
  test_check_bool(SUITE, "never two at once", false, overlapped);
  test_check_bool(SUITE, "a busy lane does not hold up the other", true,
      lanes_apart);
  test_check_sz(SUITE, "a piece handed over by a piece ran", 0, chain);

  inf_work_submit(INF_WORK_STORE, mark, &late);
  test_check_bool(SUITE, "after stop a piece runs where it is handed over",
      true, late);

  return(test_report(SUITE));
}
