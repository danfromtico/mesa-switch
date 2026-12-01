/* SPDX-License-Identifier: MIT
 * Real Mesa hash_table/ralloc entry lifetime under concurrent lookup/insert.
 * The cache mutex and the post-unlock rehash hand-off are test synchronization;
 * vk_meta_lookup_object and vk_meta_cache_object are verbatim production text. */
#include <assert.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "vulkan/vulkan_core.h"
#include "util/hash_table.h"
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); abort(); } } while (0)

struct vk_object_base { VkObjectType type; bool dead; };
struct vk_device;
struct vk_meta_device;
enum vk_meta_object_key_type { VK_META_OBJECT_KEY_TYPE_INVALID, FIXTURE_KEY };
struct cache_key { VkObjectType obj_type; uint32_t key_size; const void *key_data; };
struct vk_meta_device {
   struct hash_table *cache;
   pthread_mutex_t cache_mtx;
};

/* Test-only barrier placed after the cache mutex unlock. It lets the insert
 * thread complete a real rehash and free the old heap table before lookup
 * resumes. Production has no such hook. */
static pthread_mutex_t race_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t race_cond = PTHREAD_COND_INITIALIZER;
static int race_pause, race_triggered, race_unlocked, race_rehashed;
static pthread_mutex_t start_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t start_cond = PTHREAD_COND_INITIALIZER;
static int stress_started;

static void simple_mtx_init(pthread_mutex_t *m, int type) {
   (void)type; CHECK(pthread_mutex_init(m, NULL) == 0);
}
static void simple_mtx_lock(pthread_mutex_t *m) { CHECK(pthread_mutex_lock(m) == 0); }
static void simple_mtx_destroy(pthread_mutex_t *m) { CHECK(pthread_mutex_destroy(m) == 0); }
static void simple_mtx_unlock(pthread_mutex_t *m) {
   CHECK(pthread_mutex_unlock(m) == 0);
   pthread_mutex_lock(&race_lock);
   if (race_pause && !race_triggered) {
      race_triggered = 1; race_unlocked = 1; pthread_cond_broadcast(&race_cond);
      while (!race_rehashed) pthread_cond_wait(&race_cond, &race_lock);
   }
   pthread_mutex_unlock(&race_lock);
}

static struct vk_object_base objects[256];
static unsigned created, destroyed;
static struct vk_object_base *vk_object_base_from_u64_handle(uint64_t h, VkObjectType type) {
   struct vk_object_base *o = (void *)(uintptr_t)h;
   CHECK(o == &objects[0] || (o >= objects && o < objects + 256));
   CHECK(o->type == type && !o->dead);
   return o;
}
static void vk_meta_destroy_object(struct vk_device *device, struct vk_object_base *obj) {
   (void)device; CHECK(!obj->dead); obj->dead = true; ++destroyed;
}
static uint64_t new_object(VkObjectType type) {
   CHECK(created < 256); objects[created] = (struct vk_object_base){type, false};
   return (uint64_t)(uintptr_t)&objects[created++];
}

/* @source src/vulkan/runtime/vk_meta.c:cache_key_create */
/* @source src/vulkan/runtime/vk_meta.c:cache_key_hash */
/* @source src/vulkan/runtime/vk_meta.c:cache_key_equal */
/* @source src/vulkan/runtime/vk_meta.c:vk_meta_lookup_object */
/* @source src/vulkan/runtime/vk_meta.c:vk_meta_cache_object */

/* ralloc.c has asprintf helpers but the hash-table path never calls them. */
size_t u_printf_length(const char *fmt, va_list args) {
   (void)fmt; (void)args; abort();
}

static uint64_t insert_key(struct vk_meta_device *meta, uint32_t key_id) {
   uint32_t key[] = {FIXTURE_KEY, key_id};
   return vk_meta_cache_object(NULL, meta, key, sizeof(key),
                               VK_OBJECT_TYPE_SAMPLER, new_object(VK_OBJECT_TYPE_SAMPLER));
}

struct insert_args { struct vk_meta_device *meta; };
static void *rehash_thread(void *p) {
   struct insert_args *args = p;
   pthread_mutex_lock(&race_lock);
   while (!race_unlocked) pthread_cond_wait(&race_cond, &race_lock);
   pthread_mutex_unlock(&race_lock);
   CHECK(insert_key(args->meta, 100) != 0);
   pthread_mutex_lock(&race_lock);
   race_rehashed = 1; pthread_cond_broadcast(&race_cond);
   pthread_mutex_unlock(&race_lock);
   return NULL;
}

static void *lookup_thread(void *p) {
   struct vk_meta_device *meta = p;
   pthread_mutex_lock(&start_lock);
   ++stress_started; pthread_cond_broadcast(&start_cond);
   pthread_mutex_unlock(&start_lock);
   for (unsigned i = 0; i < 3000; ++i) {
      uint32_t key[] = {FIXTURE_KEY, (i * 7) % 64};
      uint64_t handle = vk_meta_lookup_object(meta, VK_OBJECT_TYPE_SAMPLER,
                                             key, sizeof(key));
      CHECK(handle != 0);
      struct vk_object_base *obj = (void *)(uintptr_t)handle;
      CHECK(obj->type == VK_OBJECT_TYPE_SAMPLER && !obj->dead);
   }
   return NULL;
}

int main(void) {
   struct vk_meta_device meta = {};
   meta.cache = _mesa_hash_table_create(NULL, cache_key_hash, cache_key_equal);
   CHECK(meta.cache != NULL);
   simple_mtx_init(&meta.cache_mtx, 0);

   for (uint32_t i = 0; i < 64; ++i)
      CHECK(insert_key(&meta, i) != 0);
   CHECK(_mesa_hash_table_num_entries(meta.cache) == 64);
   /* 64 entries sit in the second heap table (size 73). The next insert forces
    * a rehash to size 151 and ralloc_free()s that heap table. */
   CHECK(meta.cache->table != meta.cache->_initial_storage);

   pthread_mutex_lock(&race_lock);
   race_pause = 1; race_triggered = race_unlocked = race_rehashed = 0;
   pthread_mutex_unlock(&race_lock);
   struct insert_args args = {&meta};
   pthread_t inserter;
   CHECK(pthread_create(&inserter, NULL, rehash_thread, &args) == 0);
   uint32_t lookup_key[] = {FIXTURE_KEY, 7};
   uint64_t found = vk_meta_lookup_object(&meta, VK_OBJECT_TYPE_SAMPLER,
                                          lookup_key, sizeof(lookup_key));
   CHECK(pthread_join(inserter, NULL) == 0);
   CHECK(found != 0 && ((struct vk_object_base *)(uintptr_t)found)->type == VK_OBJECT_TYPE_SAMPLER);
   CHECK(_mesa_hash_table_num_entries(meta.cache) == 65);
   CHECK(meta.cache->table != meta.cache->_initial_storage);

   pthread_mutex_lock(&race_lock); race_pause = 0; pthread_mutex_unlock(&race_lock);
   pthread_t lookups[2];
   for (unsigned i = 0; i < 2; ++i)
      CHECK(pthread_create(&lookups[i], NULL, lookup_thread, &meta) == 0);
   pthread_mutex_lock(&start_lock);
   while (stress_started < 2) pthread_cond_wait(&start_cond, &start_lock);
   pthread_mutex_unlock(&start_lock);
   for (uint32_t i = 1000; i < 1128; ++i)
      CHECK(insert_key(&meta, i) != 0);
   for (unsigned i = 0; i < 2; ++i)
      CHECK(pthread_join(lookups[i], NULL) == 0);
   pthread_cond_destroy(&start_cond);
   pthread_mutex_destroy(&start_lock);
   CHECK(_mesa_hash_table_num_entries(meta.cache) == 193);

   hash_table_foreach(meta.cache, entry) {
      free((void *)entry->key);
      vk_meta_destroy_object(NULL, entry->data);
   }
   _mesa_hash_table_destroy(meta.cache, NULL);
   simple_mtx_destroy(&meta.cache_mtx);
   CHECK(created == destroyed);
   puts("PASS meta_race: real hash_table rehash after lookup unlock preserves returned object; concurrent lookup/insert clean under sanitizers");
}
