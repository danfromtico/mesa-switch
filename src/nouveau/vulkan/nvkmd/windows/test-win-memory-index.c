/* SPDX-License-Identifier: MIT */
/* Host control of the production index and complete-range predicate, linked
 * with Mesa's actual rb_tree.c.  No Windows device, KMT call or GPU is used.
 * The independent oracle preserves nvkmd.c's first-published point lookup.
 * The threaded section models BO references around the real index with an
 * external mutex; it does not compile or validate the Windows owner callbacks.
 */
#include "win_memory_index.h"
#include "c11/threads.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { \
   if (!(x)) { \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
      abort(); \
   } \
} while (0)

struct test_mem {
   struct win_memory_index_entry entry;
   /* Independent oracle data: never read the index's range or list here. */
   uint64_t address, va_size, mem_size;
};

struct fixture {
   struct win_memory_index index;
   struct test_mem **order;
   size_t count, capacity;
};

static uint64_t checked_queries, checked_hits, checked_misses;

static uint64_t
random_u64(uint64_t *state)
{
   uint64_t x = *state;
   x ^= x >> 12;
   x ^= x << 25;
   x ^= x >> 27;
   *state = x;
   return x * UINT64_C(2685821657736338717);
}

static size_t
search_bound(size_t count)
{
   size_t power = 1, log = 0;
   while (power < count + 1) {
      power *= 2;
      log++;
   }
   return 2 * log;
}

static void
fixture_init(struct fixture *f, size_t capacity)
{
   *f = (struct fixture){.capacity = capacity};
   f->order = calloc(capacity, sizeof(*f->order));
   CHECK(f->order);
   win_memory_index_init(&f->index);
}

static void
add_mem(struct fixture *f, struct test_mem *mem, uint64_t address,
        uint64_t va_size, uint64_t mem_size)
{
   CHECK(f->count < f->capacity);
   CHECK(mem->entry.state == WIN_MEMORY_INDEX_UNLINKED);
   mem->address = address;
   mem->va_size = va_size;
   mem->mem_size = mem_size;
   win_memory_index_insert(&f->index, &mem->entry, address, va_size);
   f->order[f->count++] = mem;
}

static void
remove_mem(struct fixture *f, struct test_mem *mem)
{
   size_t i = 0;
   while (i < f->count && f->order[i] != mem)
      i++;
   CHECK(i < f->count);
   win_memory_index_remove(&f->index, &mem->entry);
   CHECK(mem->entry.state == WIN_MEMORY_INDEX_UNLINKED);
   memmove(f->order + i, f->order + i + 1,
           (--f->count - i) * sizeof(*f->order));
   /* Construction rollback / a second removal must not unlink another BO. */
   win_memory_index_remove(&f->index, &mem->entry);
}

static struct test_mem *
oracle_lookup(const struct fixture *f, uint64_t address, uint64_t *offset_out,
              size_t *visited)
{
   if (visited)
      *visited = 0;
   for (size_t i = 0; i < f->count; i++) {
      struct test_mem *mem = f->order[i];
      if (visited)
         (*visited)++;
      if (address < mem->address)
         continue;
      const uint64_t offset = address - mem->address;
      if (offset < mem->va_size) {
         if (offset_out)
            *offset_out = offset;
         return mem;
      }
   }
   return NULL;
}

static void
check_query(struct fixture *f, uint64_t address, uint64_t bytes)
{
   const uint64_t sentinel = UINT64_C(0xdeadc0de5a5a3c3c);
   uint64_t expected_offset = sentinel, offset = sentinel;
   struct test_mem *expected = oracle_lookup(f, address, &expected_offset, NULL);
   size_t visited;
   struct win_memory_index_entry *entry =
      win_memory_index_lookup_counted(&f->index, address, &offset, &visited);
   CHECK(entry == (expected ? &expected->entry : NULL));
   CHECK(offset == expected_offset);
   CHECK(win_memory_index_lookup(&f->index, address, NULL) == entry);
   if (!f->index.overlap_count)
      CHECK(visited <= search_bound(f->count));

   /* A full range is checked only after selecting the first containing BO.
    * In particular, an overlapping later BO that is large enough must not
    * replace the first BO when the first cannot contain all requested bytes.
    * Use the algebraically reversed checks as a separate range oracle.
    */
   const bool actual_range = entry &&
      win_memory_range_valid(address, bytes, offset, expected->mem_size);
   const bool expected_range = expected && bytes <= expected->mem_size &&
      expected_offset <= expected->mem_size - bytes &&
      address <= UINT64_MAX - bytes;
   CHECK(actual_range == expected_range);
   checked_queries++;
   if (entry)
      checked_hits++;
   else
      checked_misses++;
}

static size_t
node_height(struct rb_node *node)
{
   if (!node)
      return 0;
   const size_t left = node_height(node->left);
   const size_t right = node_height(node->right);
   return 1 + (left > right ? left : right);
}

static void
validate_index(struct fixture *f)
{
   rb_tree_validate(&f->index.tree);
   CHECK(node_height(f->index.tree.root) <= search_bound(f->count));
   size_t order_count = 0, tree_count = 0, overlap_count = 0;
   list_for_each_entry(struct win_memory_index_entry, entry,
                       &f->index.entries, link) {
      CHECK(order_count < f->count && &f->order[order_count]->entry == entry);
      CHECK(entry->address == f->order[order_count]->address);
      CHECK(entry->size_B == f->order[order_count]->va_size);
      order_count++;
      if (entry->state == WIN_MEMORY_INDEX_TREE)
         tree_count++;
      else if (entry->state == WIN_MEMORY_INDEX_OVERLAP)
         overlap_count++;
      else
         CHECK(entry->state == WIN_MEMORY_INDEX_EMPTY && !entry->size_B);
   }
   CHECK(order_count == f->count && overlap_count == f->index.overlap_count);

   size_t actual_tree_count = 0;
   struct win_memory_index_entry *previous = NULL;
   rb_tree_foreach(struct win_memory_index_entry, entry, &f->index.tree, node) {
      CHECK(entry->state == WIN_MEMORY_INDEX_TREE && entry->size_B);
      if (previous) {
         CHECK(entry->address >= previous->address);
         CHECK(entry->address - previous->address >= previous->size_B);
      }
      previous = entry;
      actual_tree_count++;
   }
   CHECK(actual_tree_count == tree_count);
}

static void
fixture_finish(struct fixture *f)
{
   while (f->count)
      remove_mem(f, f->order[f->count - 1]);
   validate_index(f);
   CHECK(rb_tree_is_empty(&f->index.tree));
   CHECK(list_is_empty(&f->index.entries) && !f->index.overlap_count);
   free(f->order);
}

static void
boundary_tests(void)
{
   struct fixture f;
   fixture_init(&f, 8);
   struct test_mem mem[8] = {0};
   win_memory_index_remove(&f.index, &mem[7].entry); /* Never published. */
   check_query(&f, 0, 0);
   check_query(&f, UINT64_MAX, UINT64_MAX);
   add_mem(&f, &mem[0], 0, 16, 16);
   add_mem(&f, &mem[1], 16, 16, 16); /* Adjacent, not overlapping. */
   add_mem(&f, &mem[2], 48, 16, 16); /* Gap [32, 48). */
   add_mem(&f, &mem[3], 32, 0, 0);  /* Empty BO does not fill the gap. */
   add_mem(&f, &mem[4], UINT64_MAX - 15, 15, 15);
   add_mem(&f, &mem[5], UINT64_MAX, 1, 1);
   CHECK(!f.index.overlap_count);
   const uint64_t bytes[] = {0, 1, 2, 15, 16, 17, UINT64_MAX};
   for (uint64_t address = 0; address <= 80; address++)
      for (size_t i = 0; i < sizeof(bytes) / sizeof(bytes[0]); i++)
         check_query(&f, address, bytes[i]);
   for (uint64_t i = 0; i <= 17; i++)
      for (size_t j = 0; j < sizeof(bytes) / sizeof(bytes[0]); j++)
         check_query(&f, UINT64_MAX - i, bytes[j]);

   /* Overflow in the BO's synthetic range must not wrap it to address zero.
    * Point lookup still matches the old subtraction-based oracle at UINT64_MAX;
    * a nonempty request whose exclusive end overflows is independently rejected.
    */
   add_mem(&f, &mem[6], UINT64_MAX - 7, 32, 32);
   CHECK(f.index.overlap_count == 1);
   check_query(&f, UINT64_MAX - 7, 16);
   check_query(&f, UINT64_MAX, 1);
   check_query(&f, 8, 8);
   CHECK(!win_memory_range_valid(UINT64_MAX, 1, 0, 1));
   CHECK(win_memory_range_valid(UINT64_MAX, 0, 0, 1));
   CHECK(!win_memory_range_valid(0, 1, UINT64_MAX, 16));
   CHECK(!win_memory_range_valid(0, UINT64_MAX, 1, UINT64_MAX));
   remove_mem(&f, &mem[6]);
   CHECK(!f.index.overlap_count);

   /* Same VA, new object.  The removed entry must never be returned again. */
   remove_mem(&f, &mem[1]);
   CHECK(!win_memory_index_lookup(&f.index, 16, NULL));
   add_mem(&f, &mem[7], 16, 16, 16);
   CHECK(win_memory_index_lookup(&f.index, 16, NULL) == &mem[7].entry);
   check_query(&f, 31, 1);
   check_query(&f, 32, 0); /* Empty request still needs a containing point. */
   validate_index(&f);
   fixture_finish(&f);

   fixture_init(&f, 8);
   add_mem(&f, &mem[0], UINT64_MAX - 8, UINT64_MAX, UINT64_MAX);
   add_mem(&f, &mem[1], 0, 8, 8);
   CHECK(!f.index.overlap_count);
   check_query(&f, UINT64_MAX, 0);
   check_query(&f, UINT64_MAX, 1);
   check_query(&f, 8, 0);
   check_query(&f, 9, 1);
   validate_index(&f);
   fixture_finish(&f);
   puts("PASS: empty/adjacent/gap/end/zero-length/UINT64 overflow/VA reuse and unpublished removal");
}

static void
overlap_tests(void)
{
   struct fixture f;
   fixture_init(&f, 8);
   struct test_mem mem[8] = {0};
   add_mem(&f, &mem[0], 300, 32, 32);
   add_mem(&f, &mem[1], 100, 500, 500); /* Earlier address, later publication. */
   add_mem(&f, &mem[2], 300, 64, 64);   /* Same start, different size. */
   add_mem(&f, &mem[3], 700, 100, 100);
   CHECK(f.index.overlap_count == 2);
   for (uint64_t address = 0; address <= 900; address++) {
      check_query(&f, address, 0);
      check_query(&f, address, 1);
      check_query(&f, address, 40);
   }
   CHECK(win_memory_index_lookup(&f.index, 310, NULL) == &mem[0].entry);
   CHECK(!win_memory_range_valid(310, 40, 10, mem[0].mem_size));
   CHECK(win_memory_range_valid(310, 40, 210, mem[1].mem_size));
   remove_mem(&f, &mem[0]);
   CHECK(win_memory_index_lookup(&f.index, 310, NULL) == &mem[1].entry);
   CHECK(f.index.overlap_count == 2); /* No implicit promotion/rebuild. */
   add_mem(&f, &mem[4], 300, 32, 32);
   CHECK(win_memory_index_lookup(&f.index, 310, NULL) == &mem[1].entry);
   remove_mem(&f, &mem[1]);
   CHECK(win_memory_index_lookup(&f.index, 310, NULL) == &mem[2].entry);
   remove_mem(&f, &mem[2]);
   CHECK(!f.index.overlap_count);
   CHECK(win_memory_index_lookup(&f.index, 310, NULL) == &mem[4].entry);
   for (uint64_t address = 290; address <= 370; address++)
      check_query(&f, address, 8);
   validate_index(&f);
   fixture_finish(&f);
   puts("PASS: overlapping/nested/same-start aliases preserve first publication and recover fast path");
}

static void
random_tests(void)
{
   const unsigned slots = 256, steps = 50000, seeds = 8;
   for (unsigned round = 0; round < seeds; round++) {
      struct fixture f;
      fixture_init(&f, slots);
      struct test_mem *mem = calloc(slots, sizeof(*mem));
      CHECK(mem);
      uint64_t rng = UINT64_C(0x123456789abcdef) ^
                     ((uint64_t)round * UINT64_C(0x9e3779b97f4a7c15));
      for (unsigned step = 0; step < steps; step++) {
         struct test_mem *m = &mem[random_u64(&rng) % slots];
         if ((random_u64(&rng) & 3) == 0) {
            if (m->entry.state != WIN_MEMORY_INDEX_UNLINKED) {
               remove_mem(&f, m);
            } else {
               const uint64_t r = random_u64(&rng);
               uint64_t address, size = (r & 0x1fff) + 1;
               if (round < 4) {
                  const uint64_t bucket = (uint64_t)(m - mem) * 0x4000;
                  address = round & 1 ? UINT64_MAX - 0x3fff - bucket :
                                        UINT64_C(0x10000) + bucket;
                  address += random_u64(&rng) & 0xff;
                  if (!(r % 97))
                     size = 0;
               } else {
                  switch (r & 7) {
                  case 0:
                     address = 0x10000 + (random_u64(&rng) % 16) * 64;
                     break;
                  case 1:
                     address = UINT64_MAX - (random_u64(&rng) & 0xff);
                     break;
                  case 2:
                     address = 0;
                     size = UINT64_MAX;
                     break;
                  case 3:
                     address = UINT64_MAX;
                     size = 1;
                     break;
                  case 4:
                     address = random_u64(&rng);
                     size = 0;
                     break;
                  default:
                     address = random_u64(&rng);
                     break;
                  }
               }
               const uint64_t mem_size = r & 0x80 ? size : size / 2;
               add_mem(&f, m, address, size, mem_size);
            }
         }

         const uint64_t r = random_u64(&rng);
         uint64_t address;
         switch (r & 7) {
         case 0: address = m->address; break;
         case 1: address = m->address - 1; break;
         case 2: address = m->address + m->va_size; break;
         case 3: address = m->address + m->va_size - 1; break;
         case 4: address = UINT64_MAX; break;
         case 5: address = 0; break;
         default: address = random_u64(&rng); break;
         }
         const uint64_t bytes = r & 0x10 ? random_u64(&rng) & 0x3fff :
                                r & 0x20 ? UINT64_MAX : 0;
         check_query(&f, address, bytes);
         check_query(&f, m->address, m->mem_size);
         check_query(&f, m->address + m->va_size, 0);
         if (!(step & 255))
            validate_index(&f);
         if (round < 4)
            CHECK(!f.index.overlap_count);
      }
      fixture_finish(&f);
      free(mem);
   }
   printf("PASS: random differential tests seeds=%u steps/seed=%u slots=%u "
          "(disjoint and overlapping, insertion/removal/reuse/ranges)\n",
          seeds, steps, slots);
}

static uint64_t
monotonic_ns(void)
{
   struct timespec now;
   CHECK(timespec_get(&now, TIME_MONOTONIC) == TIME_MONOTONIC);
   return (uint64_t)now.tv_sec * UINT64_C(1000000000) + now.tv_nsec;
}

static void
complexity_control(void)
{
   const size_t count = 8192, queries = 32768;
   struct fixture f;
   fixture_init(&f, count);
   struct test_mem *mem = calloc(count, sizeof(*mem));
   uint64_t *addresses = calloc(queries, sizeof(*addresses));
   CHECK(mem && addresses);
   for (size_t i = 0; i < count; i++)
      add_mem(&f, &mem[i], 0x10000 + i * 64, 32, 32);
   validate_index(&f);
   CHECK(!f.index.overlap_count);
   uint64_t rng = UINT64_C(0x84927fc45d); /* Identical queries for both algorithms. */
   for (size_t i = 0; i < queries; i++)
      addresses[i] = 0x10000 + (random_u64(&rng) % count) * 64 + (i & 3) * 16;

   mtx_t mutex;
   CHECK(mtx_init(&mutex, mtx_plain) == thrd_success);
   uint64_t tree_ns = 0, list_ns = 0, tree_visits = 0, list_visits = 0;
   size_t max_visits = 0, misses = 0;
   for (size_t i = 0; i < queries; i++) {
      size_t visited;
      uint64_t offset = 0;
      CHECK(mtx_lock(&mutex) == thrd_success);
      const uint64_t start = monotonic_ns();
      struct win_memory_index_entry *entry =
         win_memory_index_lookup_counted(&f.index, addresses[i], &offset, &visited);
      tree_ns += monotonic_ns() - start;
      CHECK(mtx_unlock(&mutex) == thrd_success);
      const size_t slot = (addresses[i] - 0x10000) / 64;
      const bool hit = (i & 3) < 2;
      CHECK(entry == (hit ? &mem[slot].entry : NULL));
      CHECK(!hit || offset == (i & 3) * 16);
      CHECK(visited <= search_bound(count));
      tree_visits += visited;
      if (visited > max_visits)
         max_visits = visited;
      misses += !hit;
   }
   for (size_t i = 0; i < queries; i++) {
      size_t visited;
      uint64_t offset = 0;
      CHECK(mtx_lock(&mutex) == thrd_success);
      const uint64_t start = monotonic_ns();
      struct test_mem *found = oracle_lookup(&f, addresses[i], &offset, &visited);
      list_ns += monotonic_ns() - start;
      CHECK(mtx_unlock(&mutex) == thrd_success);
      const size_t slot = (addresses[i] - 0x10000) / 64;
      const bool hit = (i & 3) < 2;
      CHECK(found == (hit ? &mem[slot] : NULL));
      CHECK(!hit || offset == (i & 3) * 16);
      list_visits += visited;
   }
   CHECK(tree_visits < list_visits && max_visits <= search_bound(count));
   printf("CONTROL: M=%zu L=%zu misses=%zu tree_visits=%" PRIu64
          " list_visits=%" PRIu64 " max_tree_visits=%zu bound=%zu "
          "host_locked_ns(tree/list)=%" PRIu64 "/%" PRIu64
          " (synthetic CPU control, not GPU/FPS)\n",
          count, queries, misses, tree_visits, list_visits, max_visits,
          search_bound(count), tree_ns, list_ns);
   mtx_destroy(&mutex);
   fixture_finish(&f);
   free(addresses);
   free(mem);
}

/* Isolated external-lock/reference protocol control.  The objects are actual
 * heap allocations so ASan can observe incorrect retention, unlink or reuse.
 * The range/tree algorithm above is production code; this mock is not a test
 * of nvkmd_mem_unref, native KMT cleanup, persistent maps, or WSI callbacks.
 */
struct mock_mem {
   struct win_memory_index_entry entry;
   unsigned refs;
   uint64_t generation;
   uint64_t words[8];
};

struct mock_dev {
   struct win_memory_index index;
   mtx_t mutex;
   cnd_t condition;
   unsigned ready;
   bool start;
   size_t created, destroyed;
};

static struct mock_mem *
mock_create(struct mock_dev *dev, uint64_t address, uint64_t generation)
{
   struct mock_mem *mem = calloc(1, sizeof(*mem));
   CHECK(mem);
   mem->refs = 1;
   mem->generation = generation;
   for (size_t i = 0; i < 8; i++)
      mem->words[i] = generation ^ (UINT64_C(0xcafef00d) + i);
   CHECK(mtx_lock(&dev->mutex) == thrd_success);
   win_memory_index_insert(&dev->index, &mem->entry, address, 4096);
   dev->created++;
   CHECK(mtx_unlock(&dev->mutex) == thrd_success);
   return mem;
}

static struct mock_mem *
mock_lookup_ref(struct mock_dev *dev, uint64_t address)
{
   CHECK(mtx_lock(&dev->mutex) == thrd_success);
   struct win_memory_index_entry *entry =
      win_memory_index_lookup(&dev->index, address, NULL);
   struct mock_mem *mem = entry ?
      (struct mock_mem *)((char *)entry - offsetof(struct mock_mem, entry)) : NULL;
   if (mem) {
      CHECK(mem->refs);
      mem->refs++; /* Acquire the lifetime reference BEFORE unlocking. */
   }
   CHECK(mtx_unlock(&dev->mutex) == thrd_success);
   return mem;
}

static void
mock_unref(struct mock_dev *dev, struct mock_mem *mem)
{
   CHECK(mtx_lock(&dev->mutex) == thrd_success);
   CHECK(mem->refs);
   const bool destroy = --mem->refs == 0;
   if (destroy) {
      win_memory_index_remove(&dev->index, &mem->entry);
      dev->destroyed++;
   }
   CHECK(mtx_unlock(&dev->mutex) == thrd_success);
   if (destroy) {
      memset(mem, 0xa5, sizeof(*mem));
      free(mem); /* Unlink happened BEFORE storage/VA reuse. */
   }
}

static void
mock_check_payload(struct mock_mem *mem)
{
   for (size_t i = 0; i < 8; i++)
      CHECK(mem->words[i] == (mem->generation ^ (UINT64_C(0xcafef00d) + i)));
}

static int
retained_reader(void *data)
{
   struct mock_dev *dev = data;
   struct mock_mem *mem = mock_lookup_ref(dev, 0x100000);
   CHECK(mem && mem->generation == 1);
   CHECK(mtx_lock(&dev->mutex) == thrd_success);
   dev->ready++;
   CHECK(cnd_broadcast(&dev->condition) == thrd_success);
   while (!dev->start)
      CHECK(cnd_wait(&dev->condition, &dev->mutex) == thrd_success);
   CHECK(mtx_unlock(&dev->mutex) == thrd_success);
   mock_check_payload(mem); /* Owner has dropped its last reference. */
   mock_unref(dev, mem);
   return 0;
}

struct stress_reader_args {
   struct mock_dev *dev;
   unsigned id;
   size_t hits;
};

static int
stress_reader(void *data)
{
   struct stress_reader_args *args = data;
   struct mock_dev *dev = args->dev;
   CHECK(mtx_lock(&dev->mutex) == thrd_success);
   dev->ready++;
   CHECK(cnd_broadcast(&dev->condition) == thrd_success);
   while (!dev->start)
      CHECK(cnd_wait(&dev->condition, &dev->mutex) == thrd_success);
   CHECK(mtx_unlock(&dev->mutex) == thrd_success);
   uint64_t rng = UINT64_C(0xaabbccdd10203040) + args->id;
   for (unsigned i = 0; i < 50000; i++) {
      const uint64_t address = 0x200000 + (random_u64(&rng) % 32) * 4096;
      struct mock_mem *mem = mock_lookup_ref(dev, address);
      if (!mem)
         continue;
      mock_check_payload(mem);
      if (!(i & 127))
         thrd_yield();
      mock_check_payload(mem);
      mock_unref(dev, mem);
      args->hits++;
   }
   return 0;
}

static void
concurrency_tests(void)
{
   struct mock_dev dev = {0};
   win_memory_index_init(&dev.index);
   CHECK(mtx_init(&dev.mutex, mtx_plain) == thrd_success);
   CHECK(cnd_init(&dev.condition) == thrd_success);
   struct mock_mem *owner = mock_create(&dev, 0x100000, 1);
   thrd_t reader;
   CHECK(thrd_create(&reader, retained_reader, &dev) == thrd_success);
   CHECK(mtx_lock(&dev.mutex) == thrd_success);
   while (!dev.ready)
      CHECK(cnd_wait(&dev.condition, &dev.mutex) == thrd_success);
   CHECK(mtx_unlock(&dev.mutex) == thrd_success);
   mock_unref(&dev, owner);
   CHECK(mtx_lock(&dev.mutex) == thrd_success);
   CHECK(!dev.destroyed);
   CHECK(win_memory_index_lookup(&dev.index, 0x100000, NULL) == &owner->entry);
   dev.start = true;
   CHECK(cnd_broadcast(&dev.condition) == thrd_success);
   CHECK(mtx_unlock(&dev.mutex) == thrd_success);
   int result;
   CHECK(thrd_join(reader, &result) == thrd_success && !result);
   CHECK(dev.destroyed == 1 && !mock_lookup_ref(&dev, 0x100000));

   /* The exact same VA now resolves to a new generation, never a stale entry. */
   owner = mock_create(&dev, 0x100000, 2);
   struct mock_mem *held = mock_lookup_ref(&dev, 0x100000);
   CHECK(held == owner && held->generation == 2);
   mock_unref(&dev, owner);
   mock_check_payload(held);
   mock_unref(&dev, held);
   CHECK(dev.destroyed == 2);

   enum { READER_COUNT = 4, OWNER_COUNT = 32, REPLACEMENTS = 10000 };
   thrd_t readers[READER_COUNT];
   struct stress_reader_args args[READER_COUNT] = {0};
   struct mock_mem *owners[OWNER_COUNT];
   dev.start = false;
   dev.ready = 0;
   for (unsigned i = 0; i < OWNER_COUNT; i++)
      owners[i] = mock_create(&dev, 0x200000 + i * 4096, 100 + i);
   for (unsigned i = 0; i < READER_COUNT; i++) {
      args[i] = (struct stress_reader_args){.dev = &dev, .id = i};
      CHECK(thrd_create(&readers[i], stress_reader, &args[i]) == thrd_success);
   }
   CHECK(mtx_lock(&dev.mutex) == thrd_success);
   while (dev.ready != READER_COUNT)
      CHECK(cnd_wait(&dev.condition, &dev.mutex) == thrd_success);
   dev.start = true;
   CHECK(cnd_broadcast(&dev.condition) == thrd_success);
   CHECK(mtx_unlock(&dev.mutex) == thrd_success);
   for (unsigned i = 0; i < REPLACEMENTS; i++) {
      const unsigned slot = i % OWNER_COUNT;
      mock_unref(&dev, owners[slot]);
      /* If a reader retained the old object, this temporarily creates an alias
       * and exercises the exact same first-publication fallback under the lock.
       */
      owners[slot] = mock_create(&dev, 0x200000 + slot * 4096, 1000 + i);
   }
   size_t hits = 0;
   for (unsigned i = 0; i < READER_COUNT; i++) {
      CHECK(thrd_join(readers[i], &result) == thrd_success && !result);
      hits += args[i].hits;
   }
   for (unsigned i = 0; i < OWNER_COUNT; i++)
      mock_unref(&dev, owners[i]);
   CHECK(dev.created == dev.destroyed && dev.created == 2 + OWNER_COUNT + REPLACEMENTS);
   CHECK(rb_tree_is_empty(&dev.index.tree) && list_is_empty(&dev.index.entries));
   CHECK(!dev.index.overlap_count && hits);
   cnd_destroy(&dev.condition);
   mtx_destroy(&dev.mutex);
   printf("PASS: isolated lock/ref model readers=%u lookups=%u retained_hits=%zu "
          "created=destroyed=%zu; deterministic held-ref retirement and VA reuse\n",
          READER_COUNT, READER_COUNT * 50000, hits, dev.created);
}

int
main(void)
{
   boundary_tests();
   overlap_tests();
   random_tests();
   printf("PASS: oracle queries=%" PRIu64 " hits=%" PRIu64 " misses=%" PRIu64 "\n",
          checked_queries, checked_hits, checked_misses);
   complexity_control();
   concurrency_tests();
   printf("INFO: index_entry=%zu bytes index=%zu bytes; no allocation in index helpers\n",
          sizeof(struct win_memory_index_entry), sizeof(struct win_memory_index));
   return 0;
}
