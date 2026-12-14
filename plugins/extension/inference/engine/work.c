// botmanager — MIT
// The engine's workers: work a completion callback must not wait on.

#define INF_WORK_INTERNAL
#include "work_priv.h"

#include "alloc.h"
#include "clam.h"

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <time.h>

// Never destroyed: a late completion may still take the lock after stop.
static pthread_mutex_t  inf_work_mutex   = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t   inf_work_cond    = PTHREAD_COND_INITIALIZER;
static bool             inf_work_stopped = false;
static inf_work_queue_t inf_work_queues[INF_WORK__COUNT] = {
  [INF_WORK_STORE]  = { .name = "inference_store"  },
  [INF_WORK_SEARCH] = { .name = "inference_search" },
};

void
inf_work_submit(inf_work_lane_t lane, inf_work_fn_t fn, void *arg)
{
  inf_work_queue_t *q = &inf_work_queues[lane];
  inf_work_t       *w = mem_alloc("inference", "work", sizeof(*w));
  bool              start;

  w->fn   = fn;
  w->arg  = arg;
  w->next = NULL;

  pthread_mutex_lock(&inf_work_mutex);

  if(inf_work_stopped)
  {
    pthread_mutex_unlock(&inf_work_mutex);
    mem_free(w);
    fn(arg);
    return;
  }

  if(q->tail != NULL)
    q->tail->next = w;

  else
    q->head = w;

  q->tail = w;
  q->waiting++;

  start      = !q->running;
  q->running = true;
  pthread_mutex_unlock(&inf_work_mutex);

  if(start)
    task_add(q->name, TASK_THREAD, 100, inf_work_run, q);
}

static void
inf_work_run(task_t *t)
{
  inf_work_queue_t *q = t->data;

  t->state = TASK_ENDED;

  for(;;)
  {
    inf_work_t *w;

    pthread_mutex_lock(&inf_work_mutex);
    w = q->head;

    if(w == NULL)
    {
      q->running = false;
      pthread_cond_broadcast(&inf_work_cond);
      pthread_mutex_unlock(&inf_work_mutex);
      return;
    }

    q->head = w->next;

    if(q->head == NULL)
      q->tail = NULL;

    q->waiting--;
    pthread_mutex_unlock(&inf_work_mutex);

    w->fn(w->arg);
    mem_free(w);
  }
}

uint32_t
inf_work_stop(void)
{
  struct timespec deadline;
  uint32_t        left = 0;
  bool            busy = false;

  clock_gettime(CLOCK_REALTIME, &deadline);
  deadline.tv_sec += INF_WORK_STOP_SECS;

  pthread_mutex_lock(&inf_work_mutex);
  inf_work_stopped = true;

  for(size_t i = 0; i < INF_WORK__COUNT; i++)
  {
    const inf_work_queue_t *q = &inf_work_queues[i];

    while(q->running)
      if(pthread_cond_timedwait(&inf_work_cond, &inf_work_mutex, &deadline)
          == ETIMEDOUT)
        break;

    left += q->waiting;
    busy |= q->running;
  }

  pthread_mutex_unlock(&inf_work_mutex);

  if(busy)
    clam(CLAM_WARN, "inference", "workers still busy after %d s, %u piece(s)"
        " of work behind them; the unload will refuse rather than crash",
        INF_WORK_STOP_SECS, left);

  return(left);
}
