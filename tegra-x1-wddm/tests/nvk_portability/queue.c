/* SPDX-License-Identifier: MIT
 * Entire production queue plus real Mesa POSIX threads/barriers. CPU naming
 * and affinity discovery are inert; none of these tests selects affinity. */
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include "util/u_queue.h"
#include "util/u_cpu_detect.h"
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); abort(); } } while (0)
static atomic_int fail_calloc, fail_malloc, all_allocations_fail;
static void *controlled_calloc(size_t n, size_t s) {
   if (atomic_load(&all_allocations_fail) || atomic_exchange(&fail_calloc, 0)) return NULL;
   return calloc(n, s);
}
static void *controlled_malloc(size_t n) {
   if (atomic_load(&all_allocations_fail) || atomic_exchange(&fail_malloc, 0)) return NULL;
   return malloc(n);
}
const char *util_get_process_name(void) { return "queue-test"; }
struct _util_cpu_caps_state_t _util_cpu_caps_state = {.detect_done = 1};
void _util_cpu_detect_once(void) { abort(); }
#define calloc controlled_calloc
#define malloc controlled_malloc
#include "@ROOT@/src/util/u_queue.c"
#undef calloc
#undef malloc

struct gate {
   mtx_t lock; cnd_t cond; bool open, started;
};
struct job {
   struct gate *gate;
   atomic_int *executed, *cleaned;
};
static void execute(void *p, void *unused, int thread) {
   struct job *job = p;
   if (job->gate) {
      mtx_lock(&job->gate->lock);
      job->gate->started = true; cnd_broadcast(&job->gate->cond);
      while (!job->gate->open) cnd_wait(&job->gate->cond, &job->gate->lock);
      mtx_unlock(&job->gate->lock);
   }
   atomic_fetch_add(job->executed, 1);
}
static void cleanup(void *p, void *unused, int thread) {
   atomic_fetch_add(((struct job *)p)->cleaned, 1);
}
struct producer {
   struct util_queue *queue; struct job *job; atomic_int entered, done;
};
static int required_producer(void *p) {
   struct producer *producer = p;
   atomic_store(&producer->entered, 1);
   util_queue_add_job(producer->queue, producer->job, NULL, execute, cleanup, 1);
   atomic_store(&producer->done, 1); return 0;
}
static int finish_thread(void *p) { util_queue_finish(p); return 0; }
static void gate_init(struct gate *g) {
   memset(g, 0, sizeof(*g)); CHECK(mtx_init(&g->lock, mtx_plain) == thrd_success);
   CHECK(cnd_init(&g->cond) == thrd_success);
}
static void gate_wait_started(struct gate *g) {
   mtx_lock(&g->lock);
   while (!g->started) cnd_wait(&g->cond, &g->lock);
   mtx_unlock(&g->lock);
}
static void gate_open(struct gate *g) {
   mtx_lock(&g->lock); g->open = true; cnd_broadcast(&g->cond); mtx_unlock(&g->lock);
}
static void gate_finish(struct gate *g) { cnd_destroy(&g->cond); mtx_destroy(&g->lock); }

int main(void) {
   struct util_queue q;
   atomic_store(&fail_calloc, 1);
   CHECK(!util_queue_init(&q, "fault", 2, 1, 0, NULL));
   CHECK(!util_queue_is_initialized(&q));
   atomic_store(&fail_malloc, 1);
   CHECK(!util_queue_init(&q, "fault", 2, 1, 0, NULL));
   CHECK(!util_queue_is_initialized(&q));

   CHECK(util_queue_init(&q, "fault", 2, 1, UTIL_QUEUE_INIT_RESIZE_IF_FULL, NULL));
   struct gate gate; gate_init(&gate);
   atomic_int executed = 0, cleaned = 0;
   struct job jobs[5];
   for (unsigned i = 0; i < 5; ++i) jobs[i] = (struct job){i ? NULL : &gate, &executed, &cleaned};
   util_queue_add_job(&q, &jobs[0], NULL, execute, cleanup, 1);
   gate_wait_started(&gate);
   util_queue_add_job(&q, &jobs[1], NULL, execute, cleanup, 1);
   util_queue_add_job(&q, &jobs[2], NULL, execute, cleanup, 1);
   struct util_queue_fence rejected; util_queue_fence_init(&rejected);
   atomic_store(&fail_calloc, 1);
   CHECK(!util_queue_try_add_job(&q, &jobs[3], &rejected, execute, cleanup, 1));
   CHECK(util_queue_fence_is_signalled(&rejected));
   CHECK(atomic_load(&executed) == 0 && atomic_load(&cleaned) == 0);
   util_queue_fence_destroy(&rejected);
   atomic_store(&all_allocations_fail, 1);
   struct producer producer = {.queue = &q, .job = &jobs[4]};
   thrd_t thread; CHECK(thrd_create(&thread, required_producer, &producer) == thrd_success);
   while (!atomic_load(&producer.entered)) thrd_yield();
   struct timespec delay = {0, 10000000}; thrd_sleep(&delay, NULL);
   CHECK(!atomic_load(&producer.done));
   gate_open(&gate); CHECK(thrd_join(thread, NULL) == thrd_success);
   util_queue_finish(&q);
   CHECK(atomic_load(&executed) == 4 && atomic_load(&cleaned) == 4);
   util_queue_destroy(&q); gate_finish(&gate);
   atomic_store(&all_allocations_fail, 0);
   puts("PASS queue allocation rejection and required-job completion"); fflush(stdout);

   /* A queue shorter than its worker count exercises finish's space waits,
    * including concurrent callers while growth allocation is unavailable. */
   for (unsigned round = 0; round < 40; ++round) {
      CHECK(util_queue_init(&q, "finish", 2, 4, UTIL_QUEUE_INIT_RESIZE_IF_FULL, NULL));
      util_queue_adjust_num_threads(&q, 4, false);
      gate_init(&gate); atomic_store(&executed, 0); atomic_store(&cleaned, 0);
      jobs[0].gate = &gate;
      util_queue_add_job(&q, &jobs[0], NULL, execute, cleanup, 1);
      gate_wait_started(&gate);
      atomic_store(&all_allocations_fail, 1);
      thrd_t a, b;
      CHECK(thrd_create(&a, finish_thread, &q) == thrd_success);
      CHECK(thrd_create(&b, finish_thread, &q) == thrd_success);
      gate_open(&gate);
      CHECK(thrd_join(a, NULL) == thrd_success && thrd_join(b, NULL) == thrd_success);
      CHECK(atomic_load(&executed) == 1 && atomic_load(&cleaned) == 1);
      util_queue_destroy(&q); gate_finish(&gate);
      atomic_store(&all_allocations_fail, 0);
   }
   puts("PASS queue: init/growth OOM, optional rejection ownership, required-job backpressure, 40 concurrent allocation-free finishes");
}
