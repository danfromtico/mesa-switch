/* SPDX-License-Identifier: MIT
 * u_thread_create paramp ownership on create failure and on hand-off to
 * thread_routine. Both the direct thrd_create path and the POSIX signal-mask
 * path compile the verbatim production functions; thrd_create is the only
 * substituted API (it starts a real pthread on success). */
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); abort(); } } while (0)

typedef pthread_t thrd_t;
enum { thrd_success = 0, thrd_timedout, thrd_error, thrd_busy, thrd_nomem };
struct u_thread_param { int (*routine)(void *); void *arg; };

static unsigned allocations, frees;
static size_t live_params;
static void *controlled_malloc(size_t size) {
   void *p = malloc(size);
   if (p) { ++allocations; ++live_params; }
   return p;
}
static void controlled_free(void *p) {
   if (p) { CHECK(live_params); ++frees; --live_params; }
   free(p);
}
static void util_perfetto_thread_flush(void) {}

static int fail_create;
static struct start_pack { int (*routine)(void *); void *arg; } start_pack;
static void *start_thread(void *p) {
   struct start_pack *pack = p;
   pack->routine(pack->arg);
   return NULL;
}
static int controlled_thrd_create(thrd_t *thrd, int (*routine)(void *), void *arg) {
   if (fail_create) return thrd_nomem;
   start_pack = (struct start_pack){routine, arg};
   return pthread_create(thrd, NULL, start_thread, &start_pack) == 0 ?
      thrd_success : thrd_error;
}
static unsigned sigmask_calls;
static int controlled_pthread_sigmask(int how, const sigset_t *set, sigset_t *old) {
   ++sigmask_calls;
   return pthread_sigmask(how, set, old);
}

#define malloc controlled_malloc
#define free controlled_free
#define thrd_create controlled_thrd_create
/* @source src/util/u_thread.c:thread_routine */
#define u_thread_create u_thread_create_direct
/* @source src/util/u_thread.c:u_thread_create */
#undef u_thread_create
#undef HAVE_PTHREAD
#define HAVE_PTHREAD 1
#define pthread_sigmask controlled_pthread_sigmask
/* @source src/util/u_thread.c:u_thread_create */
#undef pthread_sigmask
#undef thrd_create
#undef free
#undef malloc

static int routine(void *arg) { ++*(int *)arg; return 7; }

int main(void) {
   thrd_t thread;
   int calls;

   fail_create = 1; allocations = frees = 0; live_params = 0;
   CHECK(u_thread_create_direct(&thread, routine, NULL) == thrd_nomem);
   CHECK(allocations == 1 && frees == 1 && !live_params);

   fail_create = 0; allocations = frees = 0; live_params = 0; calls = 0;
   CHECK(u_thread_create_direct(&thread, routine, &calls) == thrd_success);
   CHECK(pthread_join(thread, NULL) == 0);
   CHECK(calls == 1 && allocations == 1 && frees == 1 && !live_params);

   fail_create = 1; allocations = frees = 0; live_params = 0; sigmask_calls = 0;
   CHECK(u_thread_create(&thread, routine, NULL) == thrd_nomem);
   CHECK(sigmask_calls == 2 && allocations == 1 && frees == 1 && !live_params);

   fail_create = 0; allocations = frees = 0; live_params = 0; sigmask_calls = 0; calls = 0;
   CHECK(u_thread_create(&thread, routine, &calls) == thrd_success);
   CHECK(pthread_join(thread, NULL) == 0);
   CHECK(calls == 1 && sigmask_calls == 2 && allocations == 1 && frees == 1 && !live_params);

   puts("PASS thread: direct and POSIX signal-mask create failures free paramp; successful hand-off frees exactly once");
}
