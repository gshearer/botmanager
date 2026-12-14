// botmanager — MIT
// The engine's worker: work a completion callback must not wait on.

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
static pthread_mutex_t inf_work_mutex   = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  inf_work_cond    = PTHREAD_COND_INITIALIZER;
static inf_work_t     *inf_work_head    = NULL;
static inf_work_t     *inf_work_tail    = NULL;
static uint32_t        inf_work_waiting = 0;
static bool            inf_work_running = false;
static bool            inf_work_stopped = false;

void
inf_work_submit(inf_work_fn_t fn, void *arg)
{
  inf_work_t *w = mem_alloc("inference", "work", sizeof(*w));
  bool        start;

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

  if(inf_work_tail != NULL)
    inf_work_tail->next = w;

  else
    inf_work_head = w;

  inf_work_tail = w;
  inf_work_waiting++;

  start            = !inf_work_running;
  inf_work_running = true;
  pthread_mutex_unlock(&inf_work_mutex);

  if(start)
    task_add("inference_work", TASK_THREAD, 100, inf_work_run, NULL);
}

static void
inf_work_run(task_t *t)
{
  t->state = TASK_ENDED;

  for(;;)
  {
    inf_work_t *w;

    pthread_mutex_lock(&inf_work_mutex);
    w = inf_work_head;

    if(w == NULL)
    {
      inf_work_running = false;
      pthread_cond_broadcast(&inf_work_cond);
      pthread_mutex_unlock(&inf_work_mutex);
      return;
    }

    inf_work_head = w->next;

    if(inf_work_head == NULL)
      inf_work_tail = NULL;

    inf_work_waiting--;
    pthread_mutex_unlock(&inf_work_mutex);

    w->fn(w->arg);
    mem_free(w);
  }
}

uint32_t
inf_work_stop(void)
{
  struct timespec deadline;
  uint32_t        left;
  bool            running;

  clock_gettime(CLOCK_REALTIME, &deadline);
  deadline.tv_sec += INF_WORK_STOP_SECS;

  pthread_mutex_lock(&inf_work_mutex);
  inf_work_stopped = true;

  while(inf_work_running)
    if(pthread_cond_timedwait(&inf_work_cond, &inf_work_mutex, &deadline)
        == ETIMEDOUT)
      break;

  left    = inf_work_waiting;
  running = inf_work_running;
  pthread_mutex_unlock(&inf_work_mutex);

  if(running)
    clam(CLAM_WARN, "inference", "worker still busy after %d s, %u piece(s)"
        " of work behind it; the unload will refuse rather than crash",
        INF_WORK_STOP_SECS, left);

  return(left);
}
