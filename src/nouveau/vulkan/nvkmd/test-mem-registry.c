/* SPDX-License-Identifier: MIT */
/* Link the complete production nvkmd.c (or libnvk), not copied registry code.
 * Only backend allocation/mapping/storage is fake; publication, lookup, map
 * accounting, nonzero-reference acquisition and unref/removal are production.
 * No device discovery, OS memory import, KMT call or GPU execution is tested.
 */
#include "nvkmd.h"
#include "windows/win_memory_index.h"
#include "c11/threads.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { \
   if (!(x)) { \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); \
      exit(1); \
   } \
} while (0)

#define OFFSET_SENTINEL UINT64_C(0xdeadbaad12345678)

enum registry_mode {
   REGISTRY_HOOKS,
   REGISTRY_LIST,
   REGISTRY_NULL_OPS,
};

struct fake_dev {
   struct nvkmd_dev base;
   struct nvkmd_pdev pdev;
   struct win_memory_index index;
   enum registry_mode mode;

   /* Allocation inputs are changed only by the owner/allocator thread. */
   uint64_t alloc_address, next_generation;
   bool fail_alloc, fail_map, no_va, probe_zero_unmap, yield_unmap;

   /* Access with Mesa atomics: final frees can run on any reader thread. */
   uint32_t created, destroyed, adds, removes, maps, unmaps, zero_probes;
   uint32_t prepublish_probes;
};

struct fake_mem {
   struct nvkmd_mem base;
   struct nvkmd_va va;
   struct win_memory_index_entry entry;
   uint64_t generation;
   uint64_t words[16];
   bool indexed, added, removed, fail_map, probe_zero_unmap, yield_unmap;
   struct nvkmd_mem *alternate; /* Owned by the deterministic test, if set. */
};

static const struct nvkmd_mem_ops fake_mem_ops;
static const struct nvkmd_dev_ops indexed_ops, list_ops;

static struct fake_dev *
fake_dev(struct nvkmd_dev *base)
{
   return container_of(base, struct fake_dev, base);
}

static struct fake_mem *
fake_mem(struct nvkmd_mem *base)
{
   return container_of(base, struct fake_mem, base);
}

static const char *
mode_name(enum registry_mode mode)
{
   switch (mode) {
   case REGISTRY_HOOKS: return "hooks";
   case REGISTRY_LIST: return "list";
   case REGISTRY_NULL_OPS: return "null-ops";
   }
   return "invalid";
}

static void
fake_add_locked(struct nvkmd_dev *base, struct nvkmd_mem *memory)
{
   struct fake_dev *dev = fake_dev(base);
   struct fake_mem *mem = fake_mem(memory);
   simple_mtx_assert_locked(&base->mems_mutex);
   CHECK(list_is_linked(&memory->link)); /* List publication precedes the hook. */
   CHECK(p_atomic_read(&memory->refcnt) > 0 && mem->indexed);
   CHECK(!mem->added && !mem->removed);
   if (memory->va)
      win_memory_index_insert(&dev->index, &mem->entry,
                              memory->va->addr, memory->va->size_B);
   mem->added = true;
   p_atomic_inc(&dev->adds);
}

static void
fake_remove_locked(struct nvkmd_dev *base, struct nvkmd_mem *memory)
{
   struct fake_dev *dev = fake_dev(base);
   struct fake_mem *mem = fake_mem(memory);
   simple_mtx_assert_locked(&base->mems_mutex);
   CHECK(list_is_linked(&memory->link)); /* Remove hook precedes list_del. */
   CHECK(!p_atomic_read(&memory->refcnt));
   CHECK(mem->indexed && mem->added && !mem->removed);
   win_memory_index_remove(&dev->index, &mem->entry);
   mem->removed = true;
   p_atomic_inc(&dev->removes);
}

static struct nvkmd_mem *
fake_lookup_locked(struct nvkmd_dev *base, uint64_t address, uint64_t *offset)
{
   simple_mtx_assert_locked(&base->mems_mutex);
   struct win_memory_index_entry *entry =
      win_memory_index_lookup(&fake_dev(base)->index, address, offset);
   if (!entry)
      return NULL;
   struct fake_mem *mem = container_of(entry, struct fake_mem, entry);
   CHECK(mem->added && !mem->removed);
   /* Intentionally borrowed, including the zero-ref/unmap window.  The real
    * generic lookup must acquire the live reference before unlocking.
    */
   return &mem->base;
}

static VkResult
fake_alloc(struct nvkmd_dev *base, struct vk_object_base *log,
           uint64_t size, uint64_t alignment, enum nvkmd_mem_flags flags,
           struct nvkmd_mem **out)
{
   (void)log;
   CHECK(alignment == 4096);
   struct fake_dev *dev = fake_dev(base);
   if (dev->fail_alloc)
      return VK_ERROR_OUT_OF_DEVICE_MEMORY;
   struct fake_mem *mem = calloc(1, sizeof(*mem));
   if (!mem)
      return VK_ERROR_OUT_OF_HOST_MEMORY;

   nvkmd_mem_init(base, &mem->base, &fake_mem_ops,
                  flags | NVKMD_MEM_COHERENT, size, 4096);
   mem->va = (struct nvkmd_va){.dev = base, .addr = dev->alloc_address, .size_B = size};
   mem->base.va = dev->no_va ? NULL : &mem->va;
   mem->generation = ++dev->next_generation;
   mem->indexed = dev->mode == REGISTRY_HOOKS;
   mem->fail_map = dev->fail_map;
   mem->probe_zero_unmap = dev->probe_zero_unmap;
   mem->yield_unmap = dev->yield_unmap;
   for (size_t i = 0; i < ARRAY_SIZE(mem->words); i++)
      mem->words[i] = mem->generation ^ (UINT64_C(0xcafed00d7000) + i);

   CHECK(!list_is_linked(&mem->base.link));
   CHECK(mem->entry.state == WIN_MEMORY_INDEX_UNLINKED);
   struct nvkmd_mem *found =
      nvkmd_dev_lookup_mem_by_va(base, dev->alloc_address, NULL);
   CHECK(found != &mem->base); /* A still-constructing BO is not published. */
   if (found)
      nvkmd_mem_unref(found);
   p_atomic_inc(&dev->prepublish_probes);
   p_atomic_inc(&dev->created);
   *out = &mem->base;
   return VK_SUCCESS;
}

static VkResult
fake_alloc_tiled(struct nvkmd_dev *dev, struct vk_object_base *log,
                 uint64_t size, uint64_t alignment, uint8_t kind, uint16_t tile_mode,
                 enum nvkmd_mem_flags flags, struct nvkmd_mem **out)
{
   (void)kind;
   (void)tile_mode;
   return fake_alloc(dev, log, size, alignment, flags, out);
}

static VkResult
fake_import_win32(struct nvkmd_dev *dev, struct vk_object_base *log, void *handle,
                  uint64_t size, uint64_t alignment, uint8_t kind,
                  enum nvkmd_mem_flags flags, struct nvkmd_mem **out)
{
   (void)handle;
   (void)kind;
   return fake_alloc(dev, log, size, alignment, flags, out);
}

static VkResult
fake_import_wsi(struct nvkmd_dev *dev, struct vk_object_base *log,
                const struct wsi_win32_memory *memory, uint64_t size,
                uint64_t alignment, uint8_t kind, enum nvkmd_mem_flags flags,
                struct nvkmd_mem **out)
{
   (void)memory;
   (void)kind;
   return fake_alloc(dev, log, size, alignment, flags, out);
}

static VkResult
fake_import_dma_buf(struct nvkmd_dev *dev, struct vk_object_base *log,
                    int fd, struct nvkmd_mem **out)
{
   (void)fd;
   return fake_alloc(dev, log, 4096, 4096, NVKMD_MEM_CAN_MAP, out);
}

static VkResult
fake_import_host(struct nvkmd_dev *dev, struct vk_object_base *log,
                 void *host, uint64_t size, enum nvkmd_mem_flags flags,
                 struct nvkmd_mem **out)
{
   (void)host;
   return fake_alloc(dev, log, size, 4096, flags, out);
}

#define FAKE_ALLOC_OPS \
   .alloc_mem = fake_alloc, \
   .alloc_tiled_mem = fake_alloc_tiled, \
   .import_win32_handle = fake_import_win32, \
   .import_wsi_win32_memory = fake_import_wsi, \
   .import_dma_buf = fake_import_dma_buf, \
   .import_host_ptr = fake_import_host

static const struct nvkmd_dev_ops indexed_ops = {
   FAKE_ALLOC_OPS,
   .add_mem_locked = fake_add_locked,
   .remove_mem_locked = fake_remove_locked,
   .lookup_mem_by_va_locked = fake_lookup_locked,
};

static const struct nvkmd_dev_ops list_ops = {FAKE_ALLOC_OPS};
#undef FAKE_ALLOC_OPS

static VkResult
fake_map(struct nvkmd_mem *base, struct vk_object_base *log,
         enum nvkmd_mem_map_flags flags, void *fixed, void **out)
{
   (void)log;
   (void)flags;
   struct fake_mem *mem = fake_mem(base);
   CHECK(!fixed && p_atomic_read(&base->refcnt));
   p_atomic_inc(&fake_dev(base->dev)->maps);
   if (mem->fail_map)
      return VK_ERROR_MEMORY_MAP_FAILED;
   *out = mem->words;
   return VK_SUCCESS;
}

static void
fake_unmap(struct nvkmd_mem *base, enum nvkmd_mem_map_flags flags, void *cpu)
{
   (void)flags;
   struct fake_dev *dev = fake_dev(base->dev);
   struct fake_mem *mem = fake_mem(base);
   CHECK(cpu == mem->words);
   p_atomic_inc(&dev->unmaps);
   if (mem->probe_zero_unmap) {
      CHECK(!p_atomic_read(&base->refcnt));
      simple_mtx_lock(&base->dev->mems_mutex);
      CHECK(list_is_linked(&base->link));
      if (mem->indexed) {
         CHECK(mem->added && !mem->removed);
         CHECK(win_memory_index_lookup(&dev->index, mem->va.addr, NULL) == &mem->entry);
      }
      simple_mtx_unlock(&base->dev->mems_mutex);

      uint64_t offset = OFFSET_SENTINEL;
      struct nvkmd_mem *found =
         nvkmd_dev_lookup_mem_by_va(base->dev, mem->va.addr, &offset);
      const uint32_t refs = p_atomic_read(&base->refcnt);
      if (found || refs || offset != OFFSET_SENTINEL) {
         /* The baseline comparison requires this precise witness, not merely
          * an arbitrary compile error, assertion failure, or process signal.
          */
         fprintf(stderr, "ZERO_REF_RESURRECTION mode=%s returned_mem=%u "
                 "refcnt=%u offset_changed=%u\n", mode_name(dev->mode),
                 found != NULL, refs, offset != OFFSET_SENTINEL);
         exit(1);
      }
      if (mem->alternate)
         CHECK(p_atomic_read(&mem->alternate->refcnt) == 1);
      p_atomic_inc(&dev->zero_probes);
   }
   if (mem->yield_unmap)
      thrd_yield(); /* Widen the actual zero-ref/unlink window under stress. */
}

static void
fake_free(struct nvkmd_mem *base)
{
   struct fake_dev *dev = fake_dev(base->dev);
   struct fake_mem *mem = fake_mem(base);
   CHECK(!p_atomic_read(&base->refcnt));
   CHECK(!list_is_linked(&base->link));
   CHECK(mem->entry.state == WIN_MEMORY_INDEX_UNLINKED);
   if (mem->indexed)
      CHECK(mem->added && mem->removed);
   simple_mtx_destroy(&base->map_mutex);
   memset(mem, 0xa5, sizeof(*mem));
   free(mem);
   p_atomic_inc(&dev->destroyed);
}

static const struct nvkmd_mem_ops fake_mem_ops = {
   .free = fake_free,
   .map = fake_map,
   .unmap = fake_unmap,
};

static void
init_dev(struct fake_dev *dev, enum registry_mode mode)
{
   *dev = (struct fake_dev){.mode = mode, .alloc_address = 0x100000};
   dev->base.ops = mode == REGISTRY_HOOKS ? &indexed_ops : &list_ops;
   dev->base.pdev = &dev->pdev;
   dev->pdev.dev_info.nc_atom_size_B = 64;
   list_inithead(&dev->base.mems);
   simple_mtx_init(&dev->base.mems_mutex, mtx_plain);
   win_memory_index_init(&dev->index);
}

static void
check_empty(struct fake_dev *dev)
{
   simple_mtx_lock(&dev->base.mems_mutex);
   CHECK(list_is_empty(&dev->base.mems));
   CHECK(list_is_empty(&dev->index.entries) && rb_tree_is_empty(&dev->index.tree));
   CHECK(!dev->index.overlap_count);
   simple_mtx_unlock(&dev->base.mems_mutex);
}

static void
finish_dev(struct fake_dev *dev)
{
   check_empty(dev);
   CHECK(p_atomic_read(&dev->created) == p_atomic_read(&dev->destroyed));
   CHECK(p_atomic_read(&dev->created) == p_atomic_read(&dev->prepublish_probes));
   if (dev->mode == REGISTRY_HOOKS) {
      CHECK(p_atomic_read(&dev->adds) == p_atomic_read(&dev->created));
      CHECK(p_atomic_read(&dev->removes) == p_atomic_read(&dev->created));
   } else {
      CHECK(!p_atomic_read(&dev->adds) && !p_atomic_read(&dev->removes));
   }
   simple_mtx_destroy(&dev->base.mems_mutex);
}

static struct nvkmd_mem *
alloc_at(struct fake_dev *dev, uint64_t address, uint64_t size, bool mapped)
{
   dev->alloc_address = address;
   struct nvkmd_mem *mem = NULL;
   const VkResult result = mapped ?
      nvkmd_dev_alloc_mapped_mem(&dev->base, NULL, size, 4096, NVKMD_MEM_CAN_MAP,
                                 NVKMD_MEM_MAP_RD, &mem) :
      nvkmd_dev_alloc_mem(&dev->base, NULL, size, 4096, NVKMD_MEM_CAN_MAP, &mem);
   CHECK(result == VK_SUCCESS && mem && p_atomic_read(&mem->refcnt) >= 1);
   return mem;
}

static void
expect_lookup(struct fake_dev *dev, uint64_t address,
              struct nvkmd_mem *expected, uint64_t expected_offset)
{
   uint64_t offset = OFFSET_SENTINEL;
   struct nvkmd_mem *found = nvkmd_dev_lookup_mem_by_va(&dev->base, address, &offset);
   CHECK(found == expected);
   CHECK(offset == (expected ? expected_offset : OFFSET_SENTINEL));
   if (found) {
      CHECK(p_atomic_read(&found->refcnt) >= 2); /* The test also owns a reference. */
      nvkmd_mem_unref(found);
   }
}

static void
zero_ref_window(enum registry_mode mode, bool with_alias)
{
   struct fake_dev dev;
   init_dev(&dev, mode);
   dev.probe_zero_unmap = true;
   struct nvkmd_mem *first = alloc_at(&dev, 0x100000, 4096, true);
   void *client = NULL;
   CHECK(nvkmd_mem_map(first, NULL, NVKMD_MEM_MAP_RD | NVKMD_MEM_MAP_CLIENT,
                      NULL, &client) == VK_SUCCESS && client);
   CHECK(p_atomic_read(&dev.maps) == 2);
   dev.probe_zero_unmap = false;
   struct nvkmd_mem *alias = with_alias ? alloc_at(&dev, 0x100000, 8192, false) : NULL;
   fake_mem(first)->alternate = alias;
   if (mode == REGISTRY_NULL_OPS)
      dev.base.ops = NULL; /* Published by the real generic allocation first. */
   expect_lookup(&dev, 0x100000, first, 0);
   CHECK(p_atomic_read(&first->refcnt) == 1);
   nvkmd_mem_unref(first); /* Both real final-unmap branches re-enter lookup. */
   CHECK(p_atomic_read(&dev.zero_probes) == 2);
   CHECK(p_atomic_read(&dev.destroyed) == 1 && p_atomic_read(&dev.unmaps) == 2);
   expect_lookup(&dev, 0x100000, alias, 0);
   if (alias)
      nvkmd_mem_unref(alias);
   finish_dev(&dev);
   printf("PASS: deterministic zero-ref/unmap window mode=%s alias=%u probes=2 "
          "(miss, unchanged offset, no resurrection or alternate selection)\n",
          mode_name(mode), with_alias);
}

static void
registry_boundaries(enum registry_mode mode)
{
   struct fake_dev dev;
   init_dev(&dev, mode);
   struct nvkmd_mem *a = alloc_at(&dev, 0x100000, 256, false);
   struct nvkmd_mem *b = alloc_at(&dev, 0x100100, 256, false);
   struct nvkmd_mem *empty = alloc_at(&dev, 0x100200, 0, false);
   struct nvkmd_mem *c = alloc_at(&dev, 0x100300, 256, false);
   dev.no_va = true;
   struct nvkmd_mem *no_va = alloc_at(&dev, 0x100200, 256, false);
   dev.no_va = false;
   expect_lookup(&dev, 0xfffff, NULL, 0);
   expect_lookup(&dev, 0x100000, a, 0);
   expect_lookup(&dev, 0x1000ff, a, 255);
   expect_lookup(&dev, 0x100100, b, 0);
   expect_lookup(&dev, 0x100200, NULL, 0);
   expect_lookup(&dev, 0x100300, c, 0);
   expect_lookup(&dev, 0x100400, NULL, 0);
   struct nvkmd_mem *top = alloc_at(&dev, UINT64_MAX - 15, 15, false);
   struct nvkmd_mem *last = alloc_at(&dev, UINT64_MAX, 1, false);
   expect_lookup(&dev, UINT64_MAX - 16, NULL, 0);
   expect_lookup(&dev, UINT64_MAX - 1, top, 14);
   expect_lookup(&dev, UINT64_MAX, last, 0);

   p_atomic_set(&a->refcnt, UINT32_MAX); /* Single-threaded, synthetic saturation. */
   expect_lookup(&dev, a->va->addr, NULL, 0);
   CHECK(p_atomic_read(&a->refcnt) == UINT32_MAX);
   p_atomic_set(&a->refcnt, 1);
   const uint64_t old_generation = fake_mem(a)->generation;
   nvkmd_mem_unref(a);
   expect_lookup(&dev, 0x100000, NULL, 0);
   a = alloc_at(&dev, 0x100000, 256, false);
   CHECK(fake_mem(a)->generation != old_generation);
   expect_lookup(&dev, 0x100000, a, 0);

   nvkmd_mem_unref(a);
   nvkmd_mem_unref(b);
   nvkmd_mem_unref(empty);
   nvkmd_mem_unref(no_va);
   nvkmd_mem_unref(c);
   nvkmd_mem_unref(top);
   nvkmd_mem_unref(last);
   finish_dev(&dev);
   printf("PASS: actual registry mode=%s boundaries, empty/no-VA, UINT64 edges, "
          "UINT32_MAX no-wrap and same-VA generation reuse\n", mode_name(mode));
}

static void
registry_overlap(enum registry_mode mode)
{
   struct fake_dev dev;
   init_dev(&dev, mode);
   struct nvkmd_mem *first = alloc_at(&dev, 300, 32, false);
   struct nvkmd_mem *cover = alloc_at(&dev, 100, 500, false);
   struct nvkmd_mem *same = alloc_at(&dev, 300, 64, false);
   uint64_t offset = 0;
   struct nvkmd_mem *found = nvkmd_dev_lookup_mem_by_va(&dev.base, 310, &offset);
   CHECK(found == first && offset == 10);
   CHECK(!win_memory_range_valid(310, 40, offset, found->size_B));
   CHECK(win_memory_range_valid(310, 40, 210, cover->size_B));
   CHECK(p_atomic_read(&cover->refcnt) == 1 && p_atomic_read(&same->refcnt) == 1);
   nvkmd_mem_unref(found);
   nvkmd_mem_unref(first);
   expect_lookup(&dev, 310, cover, 210);
   nvkmd_mem_unref(cover);
   expect_lookup(&dev, 310, same, 10);
   nvkmd_mem_unref(same);
   finish_dev(&dev);
}

enum allocation_path { ALLOC_NORMAL, ALLOC_TILED, IMPORT_WIN32, IMPORT_WSI,
                       IMPORT_DMA_BUF, IMPORT_HOST, ALLOC_PATHS };

static VkResult
allocate_path(struct fake_dev *dev, enum allocation_path path, struct nvkmd_mem **out)
{
   switch (path) {
   case ALLOC_NORMAL:
      return nvkmd_dev_alloc_mem(&dev->base, NULL, 4096, 4096, NVKMD_MEM_CAN_MAP, out);
   case ALLOC_TILED:
      return nvkmd_dev_alloc_tiled_mem(&dev->base, NULL, 4096, 4096, 0xfe, 0,
                                       NVKMD_MEM_CAN_MAP, out);
   case IMPORT_WIN32:
      return nvkmd_dev_import_win32_handle(&dev->base, NULL, dev, 4096, 4096, 0xfe,
                                           NVKMD_MEM_CAN_MAP, out);
   case IMPORT_WSI:
      return nvkmd_dev_import_wsi_win32_memory(&dev->base, NULL, NULL, 4096, 4096, 0xfe,
                                              NVKMD_MEM_CAN_MAP, out);
   case IMPORT_DMA_BUF:
      return nvkmd_dev_import_dma_buf(&dev->base, NULL, 7, out);
   case IMPORT_HOST:
      return nvkmd_dev_import_host_ptr(&dev->base, NULL, dev, 4096,
                                       NVKMD_MEM_CAN_MAP, out);
   case ALLOC_PATHS:
      break;
   }
   CHECK(false);
   return VK_ERROR_UNKNOWN;
}

static void
allocation_failures(enum registry_mode mode)
{
   struct fake_dev dev;
   init_dev(&dev, mode);
   struct nvkmd_mem *const sentinel = (struct nvkmd_mem *)(uintptr_t)0xc0ffee;
   dev.fail_alloc = true;
   for (unsigned path = 0; path < ALLOC_PATHS; path++) {
      struct nvkmd_mem *out = sentinel;
      CHECK(allocate_path(&dev, path, &out) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
      CHECK(out == sentinel);
      check_empty(&dev);
   }
   CHECK(!p_atomic_read(&dev.created) && !p_atomic_read(&dev.adds));
   struct nvkmd_mem *out = sentinel;
   CHECK(nvkmd_dev_alloc_mapped_mem(&dev.base, NULL, 4096, 4096, NVKMD_MEM_CAN_MAP,
                                   NVKMD_MEM_MAP_RD, &out) == VK_ERROR_OUT_OF_DEVICE_MEMORY);
   CHECK(out == sentinel);

   dev.fail_alloc = false;
   dev.fail_map = true;
   CHECK(nvkmd_dev_alloc_mapped_mem(&dev.base, NULL, 4096, 4096, NVKMD_MEM_CAN_MAP,
                                   NVKMD_MEM_MAP_RD, &out) == VK_ERROR_MEMORY_MAP_FAILED);
   CHECK(out == sentinel);
   CHECK(p_atomic_read(&dev.created) == 1 && p_atomic_read(&dev.destroyed) == 1);
   CHECK(!p_atomic_read(&dev.unmaps));
   check_empty(&dev);

   struct nvkmd_mem *mem = alloc_at(&dev, 0x100000, 4096, false);
   void *const map_sentinel = (void *)(uintptr_t)0xbaad;
   void *map = map_sentinel;
   CHECK(nvkmd_mem_map(mem, NULL, NVKMD_MEM_MAP_RD, NULL, &map) == VK_ERROR_MEMORY_MAP_FAILED);
   CHECK(map == map_sentinel && !mem->map && !mem->map_cnt);
   CHECK(nvkmd_mem_map(mem, NULL, NVKMD_MEM_MAP_RD | NVKMD_MEM_MAP_CLIENT,
                      NULL, &map) == VK_ERROR_MEMORY_MAP_FAILED);
   CHECK(map == map_sentinel && !mem->client_map);
   expect_lookup(&dev, mem->va->addr, mem, 0);
   nvkmd_mem_unref(mem);
   check_empty(&dev);

   dev.fail_map = false;
   for (unsigned path = 0; path < ALLOC_PATHS; path++) {
      struct nvkmd_mem *imported = NULL;
      CHECK(allocate_path(&dev, path, &imported) == VK_SUCCESS && imported);
      expect_lookup(&dev, imported->va->addr, imported, 0);
      nvkmd_mem_unref(imported);
      check_empty(&dev);
   }

   const uint32_t maps_before = p_atomic_read(&dev.maps);
   const uint32_t unmaps_before = p_atomic_read(&dev.unmaps);
   mem = alloc_at(&dev, 0x100000, 4096, true);
   CHECK(mem->map_cnt == 1 && mem->map);
   CHECK(nvkmd_mem_map(mem, NULL, NVKMD_MEM_MAP_RD, NULL, &map) == VK_SUCCESS);
   CHECK(map == mem->map && mem->map_cnt == 2);
   CHECK(p_atomic_read(&dev.maps) == maps_before + 1);
   nvkmd_mem_unmap(mem, 0);
   CHECK(mem->map_cnt == 1 && p_atomic_read(&dev.unmaps) == unmaps_before);
   nvkmd_mem_unref(mem);
   CHECK(p_atomic_read(&dev.unmaps) == unmaps_before + 1);
   finish_dev(&dev);
   printf("PASS: mode=%s six real allocation/import wrappers, failure non-publication, "
          "map-failure cleanup and persistent-map borrowing (backend fake)\n", mode_name(mode));
}

static void
check_payload(struct nvkmd_mem *base)
{
   struct fake_mem *mem = fake_mem(base);
   CHECK(p_atomic_read(&base->refcnt));
   for (size_t i = 0; i < ARRAY_SIZE(mem->words); i++)
      CHECK(mem->words[i] == (mem->generation ^ (UINT64_C(0xcafed00d7000) + i)));
}

struct start_gate {
   mtx_t mutex;
   cnd_t condition;
   unsigned ready;
   bool start;
};

static void
gate_init(struct start_gate *gate)
{
   *gate = (struct start_gate){0};
   CHECK(mtx_init(&gate->mutex, mtx_plain) == thrd_success);
   CHECK(cnd_init(&gate->condition) == thrd_success);
}

static void
gate_wait(struct start_gate *gate)
{
   CHECK(mtx_lock(&gate->mutex) == thrd_success);
   gate->ready++;
   CHECK(cnd_broadcast(&gate->condition) == thrd_success);
   while (!gate->start)
      CHECK(cnd_wait(&gate->condition, &gate->mutex) == thrd_success);
   CHECK(mtx_unlock(&gate->mutex) == thrd_success);
}

static void
gate_wait_ready(struct start_gate *gate, unsigned readers)
{
   CHECK(mtx_lock(&gate->mutex) == thrd_success);
   while (gate->ready != readers)
      CHECK(cnd_wait(&gate->condition, &gate->mutex) == thrd_success);
   CHECK(mtx_unlock(&gate->mutex) == thrd_success);
}

static void
gate_start(struct start_gate *gate)
{
   CHECK(mtx_lock(&gate->mutex) == thrd_success);
   gate->start = true;
   CHECK(cnd_broadcast(&gate->condition) == thrd_success);
   CHECK(mtx_unlock(&gate->mutex) == thrd_success);
}

static void
gate_finish(struct start_gate *gate)
{
   cnd_destroy(&gate->condition);
   mtx_destroy(&gate->mutex);
}

struct retained_args {
   struct fake_dev *dev;
   struct start_gate *gate;
   uint64_t generation;
};

static int
retained_reader(void *data)
{
   struct retained_args *args = data;
   struct nvkmd_mem *mem = nvkmd_dev_lookup_mem_by_va(&args->dev->base, 0x100000, NULL);
   CHECK(mem && fake_mem(mem)->generation == args->generation);
   gate_wait(args->gate); /* Main drops the owner reference while we hold this. */
   check_payload(mem);
   nvkmd_mem_unref(mem);
   return 0;
}

static void
retained_lifetime(enum registry_mode mode)
{
   struct fake_dev dev;
   init_dev(&dev, mode);
   struct start_gate gate;
   gate_init(&gate);
   struct nvkmd_mem *owner = alloc_at(&dev, 0x100000, 4096, true);
   const uint64_t generation = fake_mem(owner)->generation;
   struct retained_args args = {&dev, &gate, generation};
   thrd_t reader;
   CHECK(thrd_create(&reader, retained_reader, &args) == thrd_success);
   gate_wait_ready(&gate, 1);
   nvkmd_mem_unref(owner);
   CHECK(!p_atomic_read(&dev.destroyed) && !p_atomic_read(&dev.unmaps));
   expect_lookup(&dev, 0x100000, owner, 0); /* The blocked reader keeps it alive. */
   gate_start(&gate);
   int result;
   CHECK(thrd_join(reader, &result) == thrd_success && !result);
   CHECK(p_atomic_read(&dev.destroyed) == 1 && p_atomic_read(&dev.unmaps) == 1);
   expect_lookup(&dev, 0x100000, NULL, 0);
   owner = alloc_at(&dev, 0x100000, 4096, false);
   CHECK(fake_mem(owner)->generation != generation);
   expect_lookup(&dev, 0x100000, owner, 0);
   nvkmd_mem_unref(owner);
   gate_finish(&gate);
   finish_dev(&dev);
}

struct stress_args {
   struct fake_dev *dev;
   struct start_gate *gate;
   unsigned id;
   size_t hits, misses;
};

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

static int
stress_reader(void *data)
{
   struct stress_args *args = data;
   gate_wait(args->gate);
   uint64_t rng = UINT64_C(0x369ef0221abc8765) + args->id;
   for (unsigned i = 0; i < 50000; i++) {
      const uint64_t r = random_u64(&rng);
      const uint64_t address = 0x200000 + (r % 32) * 8192 + ((r & 0x100) ? 0 : 4096);
      uint64_t offset = OFFSET_SENTINEL;
      struct nvkmd_mem *mem = nvkmd_dev_lookup_mem_by_va(&args->dev->base, address, &offset);
      if (!mem) {
         CHECK(offset == OFFSET_SENTINEL);
         args->misses++;
         continue;
      }
      CHECK(address >= mem->va->addr && offset == address - mem->va->addr);
      CHECK(offset < mem->va->size_B);
      check_payload(mem);
      if (!(i & 7)) {
         struct nvkmd_mem *extra = nvkmd_mem_ref(mem);
         CHECK(extra == mem && p_atomic_read(&mem->refcnt) >= 2);
         nvkmd_mem_unref(extra);
      }
      if (!(i & 127))
         thrd_yield();
      check_payload(mem);
      nvkmd_mem_unref(mem);
      args->hits++;
   }
   return 0;
}

static void
concurrent_registry(enum registry_mode mode)
{
   enum { READERS = 4, OWNERS = 32, REPLACEMENTS = 10000 };
   struct fake_dev dev;
   init_dev(&dev, mode);
   dev.yield_unmap = true;
   struct start_gate gate;
   gate_init(&gate);
   struct nvkmd_mem *owners[OWNERS];
   for (unsigned i = 0; i < OWNERS; i++)
      owners[i] = alloc_at(&dev, 0x200000 + i * 8192, 4096, true);
   thrd_t readers[READERS];
   struct stress_args args[READERS] = {0};
   for (unsigned i = 0; i < READERS; i++) {
      args[i] = (struct stress_args){.dev = &dev, .gate = &gate, .id = i};
      CHECK(thrd_create(&readers[i], stress_reader, &args[i]) == thrd_success);
   }
   gate_wait_ready(&gate, READERS);
   gate_start(&gate);
   for (unsigned i = 0; i < REPLACEMENTS; i++) {
      const unsigned slot = i % OWNERS;
      nvkmd_mem_unref(owners[slot]);
      /* A retained old BO temporarily aliases the replacement in this fake
       * backend.  It exercises both zero-ref first matches and overlap order;
       * it does not claim that native WDDM reuses a still-reserved primary VA.
       */
      owners[slot] = alloc_at(&dev, 0x200000 + slot * 8192, 4096, true);
   }
   for (unsigned i = 0; i < OWNERS; i++)
      nvkmd_mem_unref(owners[i]);
   size_t hits = 0, misses = 0;
   for (unsigned i = 0; i < READERS; i++) {
      int result;
      CHECK(thrd_join(readers[i], &result) == thrd_success && !result);
      hits += args[i].hits;
      misses += args[i].misses;
   }
   CHECK(hits && misses && hits + misses == READERS * 50000);
   CHECK(p_atomic_read(&dev.created) == OWNERS + REPLACEMENTS);
   CHECK(p_atomic_read(&dev.maps) == OWNERS + REPLACEMENTS);
   CHECK(p_atomic_read(&dev.unmaps) == OWNERS + REPLACEMENTS);
   gate_finish(&gate);
   finish_dev(&dev);
   printf("PASS: real registry stress mode=%s readers=%u queries=%zu hits=%zu misses=%zu "
          "created=destroyed=%u maps=unmaps=%u\n", mode_name(mode), READERS,
          hits + misses, hits, misses, p_atomic_read(&dev.created), p_atomic_read(&dev.maps));
}

int
main(int argc, char **argv)
{
   if (argc == 2 && !strcmp(argv[1], "--zero-ref-only")) {
      /* Also builds against baseline nvkmd.c: no new hooks are needed to reach
       * its deterministic 0 -> 1 resurrection bug in the real list lookup.
       */
      zero_ref_window(REGISTRY_NULL_OPS, true);
      return 0;
   }
   CHECK(argc == 1);
   zero_ref_window(REGISTRY_NULL_OPS, true);
   zero_ref_window(REGISTRY_LIST, false);
   zero_ref_window(REGISTRY_HOOKS, true);
   for (unsigned mode = REGISTRY_HOOKS; mode <= REGISTRY_LIST; mode++) {
      registry_boundaries(mode);
      registry_overlap(mode);
      allocation_failures(mode);
      retained_lifetime(mode);
      concurrent_registry(mode);
   }
   puts("PASS: full production NVKMD registry control; no device/OS import/KMT/GPU validation");
   return 0;
}
