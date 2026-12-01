/* SPDX-License-Identifier: MIT
 * Actual cache lock and enqueue functions; no filesystem mutation. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include "windows.h"
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); abort(); } } while (0)
typedef unsigned char cache_key[32];
typedef struct { unsigned unused; } OVERLAPPED;
struct util_queue { int unused; };
struct disk_cache { uint64_t *bytes; HANDLE index_file; void *put_cb; struct util_queue queue; };
struct win_cache_job { struct disk_cache *cache; cache_key key; void *data; size_t size; };
static bool held, accepted, fail_job;
static unsigned locks, frees;
static void *pending;
static BOOL LockFileEx(HANDLE file, DWORD flags, DWORD reserved, DWORD low, DWORD high, OVERLAPPED *o) {
   ++locks; CHECK(flags == (LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY));
   CHECK(!reserved && low == 1 && !high); return !held;
}
static void cache_write_job(void *job, void *global, int index) { CHECK(false); }
static void controlled_free(void *p) { if (p) { ++frees; free(p); } }
static void *controlled_calloc(size_t n, size_t s) { return fail_job ? NULL : calloc(n,s); }
static bool util_queue_try_add_job(struct util_queue *q, void *job, void *fence,
                                  void (*execute)(void *,void *,int), void (*cleanup)(void *,void *,int), size_t size) {
   CHECK(!fence && execute == cache_write_job); if (accepted) pending = job; return accepted;
}
/* @source src/util/disk_cache_win32.c:cache_lock */
#define free controlled_free
#define calloc controlled_calloc
/* @source src/util/disk_cache_win32.c:cache_free_job */
/* @source src/util/disk_cache_win32.c:queue_put */
#undef free
#undef calloc
int main(void) {
   uint64_t bytes = 0; struct disk_cache cache = {.bytes = &bytes}; cache_key key = {1};
   held = true; CHECK(!cache_lock(&cache)); held = false; CHECK(cache_lock(&cache)); CHECK(locks == 2);
   cache.bytes = NULL; CHECK(!cache_lock(&cache) && locks == 2);
   frees = 0; queue_put(&cache, key, malloc(8), 8); CHECK(frees == 1);
   cache.bytes = &bytes;
   fail_job = true; frees = 0; queue_put(&cache, key, malloc(8), 8); CHECK(frees == 1);
   fail_job = false; accepted = false; frees = 0; queue_put(&cache, key, malloc(8), 8); CHECK(frees == 2 && !pending);
   accepted = true; frees = 0; queue_put(&cache, key, malloc(8), 8); CHECK(!frees && pending);
   CHECK(((struct win_cache_job *)pending)->size == 8 && !memcmp(((struct win_cache_job *)pending)->key,key,sizeof(key)));
   cache_free_job(pending,NULL,-1); CHECK(frees == 2);
   puts("PASS cache: immediate contention miss; unavailable/job-OOM/queue-rejection/success ownership");
}
