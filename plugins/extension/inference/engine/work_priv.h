#ifndef BM_INFERENCE_WORK_PRIV_H
#define BM_INFERENCE_WORK_PRIV_H

// The engine's worker. Completion callbacks run on the one thread that
// carries every web request in the daemon, exchange orders included, so
// whatever would wait there — a database above all — is handed over here.
//
// Work runs one piece at a time, in the order it was handed over. That is
// a promise, not an economy: two digests of one page stored side by side
// would each delete the other's row as the older one.

#include <stdint.h>

typedef void (*inf_work_fn_t)(void *arg);

// Run fn(arg) on the worker. Never blocks; `arg` is fn's to free, and fn
// always runs. Once inf_work_stop() has begun it runs on the caller's
// thread instead, before this returns.
void inf_work_submit(inf_work_fn_t fn, void *arg);

// Wait for the work already handed over, up to INF_WORK_STOP_SECS, and
// return how many pieces are still waiting to run. Call it once nothing
// that hands work over is left running.
uint32_t inf_work_stop(void);

#define INF_WORK_STOP_SECS 10

#ifdef INF_WORK_INTERNAL

#include "task.h"

typedef struct inf_work
{
  inf_work_fn_t    fn;
  void            *arg;
  struct inf_work *next;
} inf_work_t;

static void inf_work_run(task_t *t);

#endif // INF_WORK_INTERNAL

#endif // BM_INFERENCE_WORK_PRIV_H
