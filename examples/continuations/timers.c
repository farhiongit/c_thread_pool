// (c) L. Farhi, 2024
// Language: C (C11 or higher)
#define _POSIX_C_SOURCE 199309L
#undef NDEBUG
#include "timer.h"
#include "wqm.h"
#include <assert.h>
#include <errno.h>
#include <locale.h>
#include <math.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <unistd.h>

static const size_t NB_TIMERS = 4000;
static const double MAXDELAY = 1.; // Seconds.
static const double RATIO = .4;    // Timeout ratio (< 1, for the purpose of the example.)

// _Atomic (see C language specifications ISO/IEC 9899:2011 or later):
// - Loads and stores of objects with atomic types (_Atomic) are done with memory_order_seq_cst semantics (see §§7.17.3 Order and consistency);
// - Postfix ++ on an object with atomic type is a read-modify-write operation with memory_order_seq_cst memory order semantics.
static _Atomic size_t Nb_async_done = 0;
static _Atomic size_t Nb_async_started = 0;
typedef enum { PHASE_I,
               PHASE_II } phase;

struct async_task_wrapper {
  uint64_t uid;
  struct timespec end_time;
  void *timer;
};

static struct async_task_wrapper *
async_task_create (double seconds) {
  struct async_task_wrapper *task = calloc (1, sizeof (*task));
  assert (task);
  task->end_time = delay_to_abs_timespec (seconds);
  return task;
}

static void
async_task_delete (struct async_task_wrapper *task) {
  free (task);
}

static void
timer_handler (void *arg) {
  errno = 0;
  Nb_async_done++; // Atomic
  struct async_task_wrapper *task = arg;
  assert (threadpool_task_continue (task->uid) == EXIT_SUCCESS || errno == ETIMEDOUT); // Calls the continuation (resume) declared in wait. =======>> resume
  async_task_delete (task);
}

static int wait (void *);
static int
resume (void *j) {
  // Do whatever wanted here at asynchronous task termination;
  if (*(phase *)j == PHASE_I) {
    *(phase *)j = PHASE_II;
    return wait (j); // Phase II: the task continuation starts a new consecutive asynchronous call in a row. =======>> wait
  } else
    return EXIT_SUCCESS;
}

static tp_result_t
done (void *j, tp_result_t res) {
  if (res == TP_JOB_SUCCESS) {
    size_t *counter = threadpool_global_data ();
    *counter += 1;
  }
  free (j);
  return res;
}

static int
wait (void *) {
  struct async_task_wrapper *task = async_task_create (1. * MAXDELAY * rand () / RAND_MAX); // Declares an asynchronous call.
  assert ((task->uid = threadpool_task_continuation (resume, RATIO * MAXDELAY)));           // Declares a continuation (resume) with time-out. =======>> promise of resume
  // This is the asynchronous call (here a simple timer that triggers continuation at termination when the callback timer_handler is called at task->end_time):
  if (!(task->timer = timer_set (task->end_time, timer_handler, task))) // =======>> will call back timer_handler
    return EXIT_FAILURE;
  Nb_async_started++; // Atomic
  return EXIT_SUCCESS;
}

static void
monitor_handler (struct threadpool_monitor d, void *) {
  fprintf (stdout, "t=%6.2fs: %'zu active worker, %'zu processing virtual tasks, "
                   "%'zu virtual tasks have succeeded, %'zu will definitely be out of time (over %'zu submitted).\n",
           d.time, d.workers.nb_alive, d.tasks.nb_asynchronous, d.tasks.nb_succeeded, d.tasks.nb_failed + d.tasks.nb_canceled, d.tasks.nb_submitted);
  fflush (stdout);
}

int
main (void) {
  setlocale (LC_ALL, "");
  srand ((unsigned int)time (0));
  assert (RATIO >= 0. && RATIO <= 1.);
  struct timespec t0;
  timespec_get (&t0, TIME_UTC);

  size_t counter = 0;
  fprintf (stdout, "Creating the thread pool...\n");
  struct threadpool *tp = threadpool_create_and_start (TP_WORKER_SEQUENTIAL, &counter, TP_RUN_ALL_TASKS); // One single worker will handle all the asynchronous calls.
  threadpool_set_monitor (tp, monitor_handler, 0, threadpool_monitor_every_100ms);

  fprintf (stdout, "Running %zu virtual tasks (each task will run two consecutive asynchronous timers of at most %g seconds) on a %zu worker(s) "
                   "(asynchronous calls will time out after %g seconds).\n",
           NB_TIMERS, 1. * MAXDELAY, threadpool_nb_workers (tp), 1. * RATIO * MAXDELAY);
  fprintf (stdout, " - %zu (phase I) then about %zu (phase II) asynchronous calls will be started.\n", NB_TIMERS, (size_t)(RATIO * (double)NB_TIMERS));
  fprintf (stdout, "   - Phase I : About %zu asynchronous calls will fall short due to time-out of the continuation.\n", (size_t)((1. - RATIO) * (double)NB_TIMERS));
  fprintf (stdout, "   - Phase II : Then about %zu asynchronous calls will fall short due to time-out of the continuation.\n",
           (size_t)((1. - RATIO) * RATIO * (double)NB_TIMERS));
  fprintf (stdout, "   - Therefore, about %zu virtual tasks should succeed.\n", (size_t)(RATIO * RATIO * (double)NB_TIMERS));
  fprintf (stdout, "Submiting %zu virtual tasks...\n", NB_TIMERS);
  for (size_t i = 0; i < NB_TIMERS; i++) {
    phase *_Atomic j = malloc (sizeof (*j));
    *j = PHASE_I;
    if (!threadpool_add_task (tp, wait, j, done)) // Phase I: starts an asynchronous call. =======>> wait then done
      free (j);
  }

  // Edge-case tests
  assert (threadpool_task_continuation (resume, RATIO * MAXDELAY) == 0 && errno == EPERM);                           // Has no effect (operation not permitted outside of a task).
  assert (threadpool_task_continue ((((uint64_t)rand ()) << 32) + rand ()) == TP_JOB_FAILURE && errno == ETIMEDOUT); // Has no effect (unknown continuation id).

  fprintf (stdout, "Waiting for the threads to end...\n");
  threadpool_wait_and_destroy (tp); // Wait for all virtual tasks to finish or time-out.
  fprintf (stdout, "The thread pool has been destroyed.\n");
  fprintf (stdout, "%zu virtual tasks have succeeded (vs around %zu expected).\n", counter, (size_t)(RATIO * RATIO * (double)NB_TIMERS));

  fprintf (stdout, "Waiting for the remaining out of time, late, thus disregarded, asynchronous calls to end...\n");
  static const struct timespec duration = { 0, 100000000 }; /* 100 ms */
  while (Nb_async_done <= Nb_async_started) {
    struct timespec now;
    timespec_get (&now, TIME_UTC);
    double elapsed = difftime (now.tv_sec, t0.tv_sec) + 1e-9 * (double)(now.tv_nsec - t0.tv_nsec);
    fprintf (stdout, "t=%6.2fs: %'zu asynchronous calls have now finished (over %'zu).\n", elapsed, Nb_async_done, Nb_async_started);
    fflush (stdout);
    if (Nb_async_done == Nb_async_started)
      break;
    nanosleep (&duration, 0);
  }
  fprintf (stdout, "=======\n");
}
