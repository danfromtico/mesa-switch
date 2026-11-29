/* SPDX-License-Identifier: MIT */
/* Execute the production Win32 reader with only its allocation calls
 * substituted. No GPU, memory-pressure experiment, or installed DLL is used. */
#include <windows.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <wchar.h>
#include "util/disk_cache.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "aligned cache:%u: %s\n", __LINE__, #x); exit(1); } } while (0)
static bool fail_path, fail_data;
static unsigned aligned_calls, aligned_live;
static void *test_malloc(size_t size)
{
   if (fail_path) { fail_path = false; return NULL; }
   return malloc(size);
}
static void *test_aligned_malloc(size_t size, size_t alignment)
{
   ++aligned_calls;
   if (fail_data) { fail_data = false; return NULL; }
   void *p = _aligned_malloc(size, alignment);
   if (p) ++aligned_live;
   return p;
}
static void test_aligned_free(void *p)
{
   if (p) { CHECK(aligned_live); --aligned_live; }
   _aligned_free(p);
}
#define malloc test_malloc
#define _aligned_malloc test_aligned_malloc
#define _aligned_free test_aligned_free
#include "../disk_cache_win32.c"
#undef malloc
#undef _aligned_malloc
#undef _aligned_free

static const uint8_t payload[] = {3, 1, 4, 1, 5, 9, 2, 6, 5, 3, 5, 8, 9};
static long callback_size = sizeof(payload);
static bool short_callback;
static long get_blob(const void *key, long key_size, void *value, long size)
{
   CHECK(key && key_size == sizeof(cache_key));
   if (!value) return callback_size;
   CHECK(size == sizeof(payload));
   memcpy(value, payload, sizeof(payload));
   return short_callback ? size - 1 : size;
}
static void expect_aligned(struct disk_cache *cache, const cache_key key)
{
   bool oom = true; size_t size = SIZE_MAX;
   void *p = disk_cache_get_aligned(cache, key, sizeof(payload), &size, &oom);
   CHECK(p && !oom && size == sizeof(payload) && !((uintptr_t)p & 15));
   CHECK(!memcmp(p, payload, size)); test_aligned_free(p);
   CHECK(!aligned_live);
}
static void expect_miss(struct disk_cache *cache, const cache_key key, size_t limit)
{
   bool oom = true; size_t size = SIZE_MAX;
   CHECK(!disk_cache_get_aligned(cache, key, limit, &size, &oom));
   CHECK(!oom && !size && !aligned_live);
}
static void overwrite(const wchar_t *name, const void *bytes, DWORD size)
{
   HANDLE file = CreateFileW(name, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
   CHECK(file != INVALID_HANDLE_VALUE); DWORD wrote;
   CHECK(WriteFile(file, bytes, size, &wrote, NULL) && wrote == size);
   CHECK(CloseHandle(file));
}
int main(void)
{
   wchar_t temp[MAX_PATH], root[MAX_PATH];
   CHECK(GetTempPathW(MAX_PATH, temp));
   CHECK(swprintf(root, MAX_PATH, L"%lsaligned-cache-%lu-%llu", temp, GetCurrentProcessId(),
                  (unsigned long long)GetTickCount64()) > 0);
   CHECK(CreateDirectoryW(root, NULL) && SetEnvironmentVariableW(L"MESA_SHADER_CACHE_DIR", root));
   CHECK(SetEnvironmentVariableW(L"MESA_SHADER_CACHE_DISABLE", L"false"));
   struct disk_cache *cache = disk_cache_create_custom("aligned-test", "driver", 0, "reader", 4096);
   CHECK(cache); cache_key key;
   disk_cache_compute_key(cache, "shader", 6, key);
   expect_miss(cache, key, sizeof(payload));
   disk_cache_put(cache, key, payload, sizeof(payload), NULL);
   disk_cache_wait_for_idle(cache);
   expect_aligned(cache, key);
   unsigned calls = aligned_calls;
   expect_miss(cache, key, sizeof(payload) - 1);
   CHECK(aligned_calls == calls); /* size rejected before data allocation */
   bool oom = false; size_t size = SIZE_MAX;
   fail_path = true;
   CHECK(!disk_cache_get_aligned(cache, key, sizeof(payload), &size, &oom) && oom && !size && !fail_path);
   fail_data = true; oom = false; size = SIZE_MAX;
   CHECK(!disk_cache_get_aligned(cache, key, sizeof(payload), &size, &oom) && oom && !size && !fail_data);
   expect_aligned(cache, key); /* failures did not evict or change the entry */

   wchar_t *name = cache_filename(cache, key); CHECK(name);
   uint8_t original[sizeof(struct win_cache_header) + sizeof(payload)], damaged[sizeof(original)];
   HANDLE file = CreateFileW(name, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
   CHECK(file != INVALID_HANDLE_VALUE); DWORD got;
   CHECK(ReadFile(file, original, sizeof(original), &got, NULL) && got == sizeof(original)); CloseHandle(file);
   for (unsigned kind = 0; kind < 5; kind++) {
      memcpy(damaged, original, sizeof(original));
      struct win_cache_header header; memcpy(&header, damaged, sizeof(header));
      if (kind == 0) header.magic ^= 1;
      if (kind == 1) header.key[0] ^= 1;
      if (kind == 2) header.size = UINT64_MAX;
      memcpy(damaged, &header, sizeof(header));
      if (kind == 3) damaged[sizeof(header)] ^= 1; /* payload digest mismatch */
      overwrite(name, damaged, sizeof(damaged) - (kind == 4));
      calls = aligned_calls; expect_miss(cache, key, sizeof(payload));
      CHECK(aligned_calls == calls + (kind == 3));
   }
   overwrite(name, original, sizeof(original)); expect_aligned(cache, key);
   free(name);

   disk_cache_set_callbacks(cache, NULL, get_blob);
   expect_aligned(cache, key);
   calls = aligned_calls; expect_miss(cache, key, sizeof(payload) - 1); CHECK(calls == aligned_calls);
   fail_data = true; oom = false; size = SIZE_MAX;
   CHECK(!disk_cache_get_aligned(cache, key, sizeof(payload), &size, &oom) && oom && !size);
   short_callback = true; expect_miss(cache, key, sizeof(payload)); short_callback = false;
   callback_size = LONG_MAX; calls = aligned_calls; expect_miss(cache, key, sizeof(payload)); CHECK(calls == aligned_calls);
   callback_size = sizeof(payload); expect_aligned(cache, key);
   calls = aligned_calls;
   void *regular = disk_cache_get(cache, key, &size);
   CHECK(regular && size == sizeof(payload) && !memcmp(regular, payload, size) && calls == aligned_calls);
   free(regular); disk_cache_set_callbacks(cache, NULL, NULL);
   disk_cache_remove(cache, key); disk_cache_destroy(cache); CHECK(!aligned_live);
   puts("PASS: real Win32 aligned reader, pre-allocation bounds, key/digest/truncation, callbacks, path/data OOM and allocator-matched cleanup; no GPU execution");
   return 0;
}
