#ifndef BM_INFERENCE_WORK_PRIV_H
#define BM_INFERENCE_WORK_PRIV_H

// The engine's workers. Completion callbacks run on the one thread that
// carries every web request in the daemon, exchange orders included, so
// whatever would wait there — a database above all — is handed over here.

#include <stdint.h>

// Each lane runs one piece at a time, in the order it was handed over, and
// waits for no other lane. One at a time is a promise, not an economy.
typedef enum
{
  // Writing what was acquired. Two digests of one page stored side by side
  // would each delete the other's row as the older one.
  INF_WORK_STORE,

  // Searching a corpus for a reply someone is waiting for. A search holds
  // every vector of its corpora in memory, hundreds of megabytes.
  INF_WORK_SEARCH,

  INF_WORK__COUNT
} inf_work_lane_t;

typedef void (*inf_work_fn_t)(void *arg);

// Run fn(arg) on the lane's worker. Never blocks; `arg` is fn's to free,
// and fn always runs. Once inf_work_stop() has begun it runs on the
// caller's thread instead, before this returns.
void inf_work_submit(inf_work_lane_t lane, inf_work_fn_t fn, void *arg);

// Wait for the work already handed over, up to INF_WORK_STOP_SECS for all
// lanes together, and return how many pieces are still waiting to run.
// Call it once nothing that hands work over is left running.
uint32_t inf_work_stop(void);

#define INF_WORK_STOP_SECS 10

#ifdef INF_WORK_INTERNAL

#include "task.h"

#include <stdbool.h>

typedef struct inf_work
{
  inf_work_fn_t    fn;
  void            *arg;
  struct inf_work *next;
} inf_work_t;

// One lane's queue, under inf_work_mutex. `running`: its task exists.
typedef struct
{
  const char *name;
  inf_work_t *head;
  inf_work_t *tail;
  uint32_t    waiting;
  bool        running;
} inf_work_queue_t;

static void inf_work_run(task_t *t);

#endif // INF_WORK_INTERNAL

#endif // BM_INFERENCE_WORK_PRIV_H
