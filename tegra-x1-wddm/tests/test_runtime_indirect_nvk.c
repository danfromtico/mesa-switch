/* SPDX-License-Identifier: MIT */
/* NVK half of tests/test_runtime_indirect_submit.py.
 *
 * Compiles win_ctx_exec(), win_ctx_exec_indirect() and their helpers from
 * src/nouveau/vulkan/nvkmd/windows/nvkmd_windows_queue.c with the real
 * exec_transport.h, indirect_payload.h and native_payload.h. Memory lookup,
 * mapping, the D3D runtime transport and the KMT calls are host substitutes.
 * The KMT substitute applies the production admission checks from
 * native_payload.h before it records a call, as tg_kmt_submit_payload() does.
 *
 * Every scenario runs on a KMT-owned context and on a runtime-owned context.
 * The runtime-owned records go to tgd3d's production callback next, then to
 * the KMD capture. Not a GPU, dxgkrnl or D3D runtime test.
 */
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vulkan/util/vk_wsi_win32_runtime.h"
#include "submit_abi.h"
#include "exec_transport.h"
#include "nouveau/headers/nvidia/classes/clb1c0.h"
#include "nouveau/headers/nvidia/classes/clb1c0qmd.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

/* Count every payload allocation the production builder makes. */
static unsigned payload_allocs, payload_frees;
static void *count_malloc(size_t n) { ++payload_allocs; return malloc(n); }
static void count_free(void *p) { if (p) ++payload_frees; free(p); }
#define malloc(n) count_malloc(n)
#define free(p) count_free(p)
#include "indirect_payload.h"

typedef int32_t LONG;
struct vk_object_base { int unused; };
#define vk_error(log, result) (result)
#define vk_errorf(log, result, ...) (result)
#define MIN2(a, b) ((a) < (b) ? (a) : (b))
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define container_of(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))
enum nvkmd_mem_map_flags { NVKMD_MEM_MAP_RD = 1, NVKMD_MEM_MAP_WR = 2, NVKMD_MEM_MAP_RDWR = 3 };

#include TG_RANGE_FRAGMENT
#include TG_EXEC_STRUCT_FRAGMENT

struct nvkmd_mem { uint64_t va, size_B; void *cpu; int refs, maps; bool hidden; };
struct nvkmd_windows_dev { struct wsi_win32_runtime runtime; };
struct nvkmd_dev { struct nvkmd_windows_dev win; struct nvkmd_mem *mems; unsigned mem_count; };
struct nvkmd_ctx { struct nvkmd_dev *dev; };
struct tg_kmt_fence { uint32_t handle; const volatile uint64_t *value; };
static struct nvkmd_windows_dev *nvkmd_windows_dev(struct nvkmd_dev *dev) { return &dev->win; }

static VkResult map_result = VK_SUCCESS;
static struct nvkmd_mem *nvkmd_dev_lookup_mem_by_va(struct nvkmd_dev *dev, uint64_t addr, uint64_t *offset)
{
   for (unsigned i = 0; i < dev->mem_count; ++i) {
      struct nvkmd_mem *m = &dev->mems[i];
      if (!m->hidden && addr >= m->va && addr - m->va < m->size_B) {
         *offset = addr - m->va; ++m->refs; return m;
      }
   }
   return NULL;
}
static VkResult nvkmd_mem_map(struct nvkmd_mem *mem, struct vk_object_base *log,
                              enum nvkmd_mem_map_flags flags, void *fixed, void **out)
{
   (void)log;
   CHECK(mem->refs > 0 && flags == NVKMD_MEM_MAP_RD && !fixed);
   if (map_result != VK_SUCCESS) return map_result;
   ++mem->maps; *out = mem->cpu; return VK_SUCCESS;
}
static void nvkmd_mem_unmap(struct nvkmd_mem *mem, enum nvkmd_mem_map_flags flags)
{
   CHECK(mem->maps > 0 && !flags); --mem->maps;
}
static void nvkmd_mem_unref(struct nvkmd_mem *mem) { CHECK(mem->refs > 0); --mem->refs; }

/* One submission as seen on its transport. Kind 1 carries linear command
 * words (runtime submit / tg_kmt_submit_primaries); kind 2 carries the
 * serialized private payload (runtime submit_payload / tg_kmt_submit_payload). */
struct record {
   uint32_t kind, scenario, count, bytes;
   uint64_t address;
   uint32_t written[16];
   uint8_t *data;
};
_Static_assert(offsetof(struct record, data) == 88, "record header read by the tgd3d and KMD stages");
enum route { ROUTE_KMT, ROUTE_RUNTIME, ROUTES };
static struct record records[ROUTES][64];
static unsigned record_count[ROUTES], scenario;
static LONG kmt_status;
static VkResult runtime_status = VK_SUCCESS;
static int runtime_state, runtime_token;

static void record(enum route route, uint32_t kind, uint64_t address, const void *data,
                   uint32_t bytes, uint32_t count, const uint32_t *written)
{
   CHECK(record_count[route] < ARRAY_SIZE(records[route]) && count <= 16);
   struct record *r = &records[route][record_count[route]++];
   *r = (struct record){kind, scenario, count, bytes, address, {0}, (malloc)(bytes)};
   CHECK(r->data);
   memcpy(r->data, data, bytes);
   if (count) memcpy(r->written, written, count * sizeof(*written));
}

static LONG tg_kmt_submit_payload(uint32_t context, uint64_t address, const void *payload,
                                  uint32_t payload_bytes, uint32_t count, const uint32_t *allocations)
{
   if (!tg_native_payload_command_bytes(context, address, payload, payload_bytes, count,
                                        allocations, 16))
      return -2;
   record(ROUTE_KMT, 2, address, payload, payload_bytes, count, allocations);
   return kmt_status;
}
static LONG tg_kmt_submit_primaries(uint32_t context, uint64_t address, const void *words,
                                    uint32_t bytes, uint32_t count, const uint32_t *allocations)
{
   if (!words || !tg_native_submit_valid(context, address, bytes, NULL, count, allocations, 16))
      return -2;
   record(ROUTE_KMT, 1, address, words, bytes, count, allocations);
   return kmt_status;
}
static VkResult nvkmd_windows_status(struct vk_object_base *log, const char *operation,
                                     LONG status, VkResult failure)
{
   (void)log; (void)operation;
   return status < 0 ? failure : VK_SUCCESS;
}

static VkResult runtime_submit(void *state, void *token, uint64_t address, const void *words,
                               uint32_t bytes, uint32_t count, const uint32_t *written)
{
   CHECK(state == &runtime_state && token == &runtime_token);
   record(ROUTE_RUNTIME, 1, address, words, bytes, count, written);
   return runtime_status;
}
#if WSI_WIN32_RUNTIME_VERSION >= 2
static VkResult runtime_submit_payload(void *state, void *token, uint64_t address,
                                       const void *payload, uint32_t bytes, uint32_t count,
                                       const uint32_t *written)
{
   CHECK(state == &runtime_state && token == &runtime_token);
   record(ROUTE_RUNTIME, 2, address, payload, bytes, count, written);
   return runtime_status;
}
#endif

#include TG_CTX_FRAGMENT
#include TG_EXEC_FRAGMENT
#undef malloc
#undef free

/* GM20B push words as NVK emits them on Windows. */
#define INCR(subc, method, count) \
   (0x20000000u | ((uint32_t)(count) << 16) | ((uint32_t)(subc) << 13) | ((method) >> 2))
#define ONEINCR(subc, method, count) \
   (0xa0000000u | ((uint32_t)(count) << 16) | ((uint32_t)(subc) << 13) | ((method) >> 2))
#define IMMD(subc, method, data) \
   (0x80000000u | ((uint32_t)(data) << 16) | ((uint32_t)(subc) << 13) | ((method) >> 2))
#define HOST_WFI IMMD(0, NVB06F_WFI, NVB06F_WFI_SCOPE_ALL)

enum { PUSH_VA = 0x10000000u, ARGS_VA = 0x20000000u, PUSH_BYTES = 0x10000u, ARGS_BYTES = 0x1000u };
static uint32_t push_words[PUSH_BYTES / 4], arg_words[ARGS_BYTES / 4];
static uint32_t push_cursor;
static struct nvkmd_mem mems[2];
/* The transport belongs to the device: one NVK device per route. */
static struct nvkmd_dev kmt_dev = {.mems = mems, .mem_count = 2};
static struct nvkmd_dev runtime_dev = {
   .win.runtime = {
      .version = WSI_WIN32_RUNTIME_VERSION, .context = &runtime_state,
      .device_cookie = &runtime_state, .submit = runtime_submit,
#if WSI_WIN32_RUNTIME_VERSION >= 2
      .submit_payload = runtime_submit_payload,
#endif
   },
   .mems = mems, .mem_count = 2,
};
static struct windows_ctx kmt_ctx, runtime_ctx;
static const uint32_t written_a[] = {0x51, 0x52}, written_b[] = {0x52, 0x53};

/* Append a CPU-visible push range; return its exec entry. */
static struct nvkmd_ctx_exec push(const uint32_t *words, uint32_t count, bool incomplete)
{
   CHECK(push_cursor + count <= ARRAY_SIZE(push_words));
   memcpy(push_words + push_cursor, words, count * 4);
   struct nvkmd_ctx_exec e = {.addr = PUSH_VA + push_cursor * 4u, .size_B = count * 4,
                              .incomplete = incomplete,
                              .written_count = 2, .written_allocations = written_a};
   push_cursor += count;
   return e;
}
static struct nvkmd_ctx_exec args(uint32_t offset, uint32_t bytes)
{
   return (struct nvkmd_ctx_exec){.addr = ARGS_VA + offset, .size_B = bytes, .no_prefetch = true,
                                  .written_count = 2, .written_allocations = written_a};
}
static void gap(void) { push_words[push_cursor++] = 0; } /* break contiguity */

struct scenario {
   const char *name;
   struct nvkmd_ctx_exec execs[8];
   uint32_t count;
   unsigned v1, v2; /* submissions expected on each route */
};

static VkResult run(struct windows_ctx *ctx, const struct scenario *s)
{
   return win_ctx_exec(&ctx->base, &(struct vk_object_base){0}, s->count, s->execs);
}

static uint64_t fnv(const uint8_t *p, uint32_t n)
{
   uint64_t h = 0xcbf29ce484222325ull;
   while (n--) { h ^= *p++; h *= 0x100000001b3ull; }
   return h;
}

static void print_route(enum route route, unsigned first, const char *tag)
{
   for (unsigned i = first; i < record_count[route]; ++i) {
      const struct record *r = &records[route][i];
      printf("%s s%u v%u addr=%#llx bytes=%u count=%u written=%#x,%#x data=%016llx\n", tag,
             r->scenario, r->kind, (unsigned long long)r->address, r->bytes, r->count,
             r->written[0], r->written[1], (unsigned long long)fnv(r->data, r->bytes));
   }
}

static void write_records(const char *path, enum route route)
{
   FILE *f = fopen(path, "wb");
   CHECK(f);
   for (unsigned i = 0; i < record_count[route]; ++i) {
      const struct record *r = &records[route][i];
      CHECK(fwrite(r, offsetof(struct record, data), 1, f) == 1);
      CHECK(fwrite(r->data, 1, r->bytes, f) == r->bytes);
   }
   CHECK(!fclose(f));
}

int main(int argc, char **argv)
{
   CHECK(argc == 3); /* runtime-route output, KMT-route output */
   mems[0] = (struct nvkmd_mem){.va = PUSH_VA, .size_B = PUSH_BYTES, .cpu = push_words};
   mems[1] = (struct nvkmd_mem){.va = ARGS_VA, .size_B = ARGS_BYTES, .cpu = arg_words};
   kmt_ctx = (struct windows_ctx){.base = {&kmt_dev}, .context = 9};
   runtime_ctx = (struct windows_ctx){.base = {&runtime_dev}, .runtime_context = &runtime_token};

   static struct scenario s[8];
   unsigned n = 0;

   /* 0: linear only; two contiguous ranges coalesce, a third does not. */
   {
      const uint32_t a[] = {HOST_WFI, IMMD(0, NVB197_NO_OPERATION, 0)};
      const uint32_t b[] = {IMMD(0, NVB197_NO_OPERATION, 0)};
      s[n] = (struct scenario){"linear", {push(a, 2, false), push(b, 1, false)}, 3, 2, 0};
      s[n].execs[1].written_allocations = written_b;
      gap(); s[n].execs[2] = push(b, 1, false); ++n;
   }
   /* 1: stream output resume, as tgd3d's record_draw() reaches
    * vkCmdBeginTransformFeedbackEXT with a counter buffer. */
   {
      const uint32_t state[] = {IMMD(0, NVB197_NO_OPERATION, 0)};
      const uint32_t prefix[] = {
         IMMD(0, NVB197_SET_STREAM_OUTPUT, NVB197_SET_STREAM_OUTPUT_ENABLE_TRUE),
         IMMD(0, NVB197_SET_STREAM_OUT_BUFFER_LOAD_WRITE_POINTER(0), 0),
         IMMD(0, NVB197_SET_STREAM_OUT_BUFFER_LOAD_WRITE_POINTER(1), 0),
         IMMD(0, NVB197_SET_STREAM_OUT_BUFFER_LOAD_WRITE_POINTER(2), 0),
         IMMD(0, NVB197_SET_STREAM_OUT_BUFFER_LOAD_WRITE_POINTER(3), 0),
         HOST_WFI, ONEINCR(0, NVB197_CALL_MME_MACRO(NVK_MME_XFB_COUNTER_LOAD), 2), 0,
      };
      const uint32_t suffix[] = {IMMD(0, NVB197_NO_OPERATION, 0),
                                 IMMD(0, NVB197_SET_STREAM_OUTPUT, NVB197_SET_STREAM_OUTPUT_ENABLE_FALSE)};
      gap();
      s[n] = (struct scenario){"stream-output resume",
         {push(state, 1, false), push(prefix, ARRAY_SIZE(prefix), true), args(0x10, 4),
          push(suffix, 2, false)}, 4, 2, 1};
      ++n;
   }
   /* 2: DrawAuto. */
   {
      const uint32_t prefix[] = {
         IMMD(0, NVB197_SET_DRAW_AUTO_START, 0), IMMD(0, NVB197_SET_DRAW_AUTO_STRIDE, 16),
         HOST_WFI, ONEINCR(0, NVB197_CALL_MME_MACRO(NVK_MME_XFB_DRAW_INDIRECT), 3), 1, 0,
      };
      gap();
      s[n] = (struct scenario){"DrawAuto", {push(prefix, ARRAY_SIZE(prefix), true), args(0x10, 4)}, 2, 0, 1};
      ++n;
   }
   /* 3: DrawInstancedIndirect. */
   {
      const uint32_t prefix[] = {HOST_WFI, ONEINCR(0, NVB197_CALL_MME_MACRO(NVK_MME_DRAW_INDIRECT), 6), 1, 0};
      gap();
      s[n] = (struct scenario){"DrawInstancedIndirect", {push(prefix, 4, true), args(0x100, 16)}, 2, 0, 1};
      ++n;
   }
   /* 4: DrawIndexedInstancedIndirect, followed by an ordinary linear range. */
   {
      const uint32_t prefix[] = {INCR(0, NVB06F_WFI, 1), NVB06F_WFI_SCOPE_ALL,
                                 ONEINCR(0, NVB197_CALL_MME_MACRO(NVK_MME_DRAW_INDEXED_INDIRECT), 7), 1, 0};
      const uint32_t after[] = {IMMD(0, NVB197_NO_OPERATION, 0)};
      gap();
      s[n] = (struct scenario){"DrawIndexedInstancedIndirect",
         {push(prefix, 5, true), args(0x200, 20), push(after, 1, false)}, 3, 1, 1};
      ++n;
   }
   /* 5: DispatchIndirect, prefix + arguments + continuation. */
   {
      enum { SUFFIX = 3, Q_HDR = SUFFIX + 7, PCAS = Q_HDR + 1 + TG_GPU_QMD_RECORD_WORDS };
      uint32_t disp[PCAS + 3] = {
         [0] = INCR(0, NVB06F_WFI, 1), [1] = NVB06F_WFI_SCOPE_ALL,
         [2] = ONEINCR(0, NVB197_CALL_MME_MACRO(NVK_MME_DISPATCH_INDIRECT), 8),
         [SUFFIX + 1] = 0x90000, [SUFFIX + 4] = 64,
         [SUFFIX + 5] = INCR(0, NVB06F_WFI, 1), [SUFFIX + 6] = NVB06F_WFI_SCOPE_ALL,
         [Q_HDR] = (0x60000000u | (TG_GPU_QMD_RECORD_WORDS << 16) | (1u << 13) | (NVB1C0_NO_OPERATION >> 2)),
         [PCAS] = INCR(1, NVB1C0_SEND_PCAS_A, 1),
         [PCAS + 2] = IMMD(1, NVB1C0_SEND_SIGNALING_PCAS_B, 3),
      };
      uint32_t *qmd = disp + Q_HDR + 1;
      NVVAL_MW_SET(qmd, NVB1C0, QMDV00_06, PROGRAM_OFFSET, 0x200);
      NVVAL_MW_SET(qmd, NVB1C0, QMDV00_06, API_VISIBLE_CALL_LIMIT, 1);
      NVVAL_MW_SET(qmd, NVB1C0, QMDV00_06, CTA_RASTER_WIDTH, 1);
      NVVAL_MW_SET(qmd, NVB1C0, QMDV00_06, CTA_RASTER_HEIGHT, 1);
      NVVAL_MW_SET(qmd, NVB1C0, QMDV00_06, CTA_RASTER_DEPTH, 1);
      NVVAL_MW_SET(qmd, NVB1C0, QMDV00_06, QMD_VERSION, 6);
      NVVAL_MW_SET(qmd, NVB1C0, QMDV00_06, CTA_THREAD_DIMENSION0, 8);
      NVVAL_MW_SET(qmd, NVB1C0, QMDV00_06, CTA_THREAD_DIMENSION1, 8);
      NVVAL_MW_SET(qmd, NVB1C0, QMDV00_06, CTA_THREAD_DIMENSION2, 1);
      NVVAL_MW_SET(qmd, NVB1C0, QMDV00_06, L1_CONFIGURATION, 1);
      NVVAL_MW_SET(qmd, NVB1C0, QMDV00_06, REGISTER_COUNT, 16);
      NVVAL_MW_SET(qmd, NVB1C0, QMDV00_06, SASS_VERSION, 0x30);
      NVVAL_MW_SET(qmd, NVB1C0, QMDV00_06, CONSTANT_BUFFER_VALID, 0, 1);
      NVVAL_MW_SET(qmd, NVB1C0, QMDV00_06, CONSTANT_BUFFER_ADDR_LOWER, 0, 0x90000);
      NVVAL_MW_SET(qmd, NVB1C0, QMDV00_06, CONSTANT_BUFFER_SIZE, 0, 256);
      gap();
      s[n] = (struct scenario){"DispatchIndirect", {push(disp, SUFFIX, true), args(0x300, 12)}, 3, 0, 1};
      s[n].execs[2] = push(disp + SUFFIX, ARRAY_SIZE(disp) - SUFFIX, false);
      ++n;
   }

   unsigned failures[ROUTES] = {0};
   (void)failures;
   for (unsigned i = 0; i < n; ++i) {
      for (enum route route = 0; route < ROUTES; ++route) {
         scenario = i;
         const unsigned before = record_count[route];
         const VkResult result = run(route == ROUTE_KMT ? &kmt_ctx : &runtime_ctx, &s[i]);
         unsigned v1 = 0, v2 = 0;
         for (unsigned r = before; r < record_count[route]; ++r)
            records[route][r].kind == 1 ? ++v1 : ++v2;
#ifdef TG_EXPECT_BASELINE
         if (route == ROUTE_RUNTIME && s[i].v2) {
            /* The old runtime path rejects the first indirect packet. */
            CHECK(result == VK_ERROR_FEATURE_NOT_PRESENT && !v2);
            printf("BASELINE %s: runtime-owned context returned VK_ERROR_FEATURE_NOT_PRESENT "
                   "after %u of %u linear submissions; KMT-owned context submitted it\n",
                   s[i].name, v1, s[i].v1);
            ++failures[route];
            continue;
         }
#endif
         CHECK(result == VK_SUCCESS && v1 == s[i].v1 && v2 == s[i].v2);
      }
   }

   /* The same packets reach both transports unchanged. */
#ifndef TG_EXPECT_BASELINE
   CHECK(record_count[ROUTE_KMT] == record_count[ROUTE_RUNTIME]);
   for (unsigned i = 0; i < record_count[ROUTE_KMT]; ++i) {
      const struct record *k = &records[ROUTE_KMT][i], *r = &records[ROUTE_RUNTIME][i];
      CHECK(k->kind == r->kind && k->scenario == r->scenario && k->address == r->address &&
            k->bytes == r->bytes && k->count == r->count &&
            !memcmp(k->written, r->written, sizeof(k->written)) && !memcmp(k->data, r->data, k->bytes));
   }
   /* The two linear written lists merge in order. */
   CHECK(records[ROUTE_RUNTIME][0].count == 3 && records[ROUTE_RUNTIME][0].written[2] == 0x53);
   /* The stream-output packet carries the counter address, not its value. */
   for (unsigned i = 0; i < record_count[ROUTE_RUNTIME]; ++i) {
      const struct record *r = &records[ROUTE_RUNTIME][i];
      if (r->kind != 2) continue;
      struct tg_gpu_submit_request q; struct tg_gpu_submit_indirect ind;
      memcpy(&q, r->data, sizeof(q)); memcpy(&ind, r->data + sizeof(q), sizeof(ind));
      CHECK(q.version == TG_GPU_SUBMIT_ABI_INDIRECT && q.size == r->bytes && !q.reserved);
      CHECK(ind.address >= ARGS_VA && ind.address < ARGS_VA + ARGS_BYTES);
      CHECK(r->address >= PUSH_VA && r->address < PUSH_VA + PUSH_BYTES);
   }
#endif
   print_route(ROUTE_KMT, 0, "KMT");
   print_route(ROUTE_RUNTIME, 0, "RUNTIME");
   write_records(argv[1], ROUTE_RUNTIME);
   write_records(argv[2], ROUTE_KMT);

   /* Failures on the runtime-owned context stay failures and leak nothing. */
   const unsigned runtime_before = record_count[ROUTE_RUNTIME];
   scenario = 100;
#ifndef TG_EXPECT_BASELINE
   runtime_status = VK_ERROR_DEVICE_LOST;
   CHECK(run(&runtime_ctx, &s[3]) == VK_ERROR_DEVICE_LOST);
   CHECK(record_count[ROUTE_RUNTIME] == runtime_before + 1);
   runtime_status = VK_SUCCESS;
   mems[1].hidden = true; /* argument buffer no longer mapped */
   CHECK(run(&runtime_ctx, &s[3]) == VK_ERROR_DEVICE_LOST);
   mems[1].hidden = false;
   map_result = VK_ERROR_MEMORY_MAP_FAILED;
   CHECK(run(&runtime_ctx, &s[3]) == VK_ERROR_MEMORY_MAP_FAILED);
   map_result = VK_SUCCESS;
   CHECK(record_count[ROUTE_RUNTIME] == runtime_before + 1);
#endif
   {
      /* A prefix that does not end in an open MME call is still rejected. */
      const unsigned seen = record_count[ROUTE_RUNTIME], kmt_seen = record_count[ROUTE_KMT];
      const uint32_t bad[] = {HOST_WFI, IMMD(0, NVB197_NO_OPERATION, 0)};
      gap();
      struct scenario m = {"malformed", {push(bad, 2, true), args(0x10, 4)}, 2, 0, 0};
      CHECK(run(&runtime_ctx, &m) == VK_ERROR_FEATURE_NOT_PRESENT);
      CHECK(run(&kmt_ctx, &m) == VK_ERROR_FEATURE_NOT_PRESENT);
      /* The words of test-win32-sync.c's malformed_indirect case. */
      const uint32_t sync_words[] = {0x12345678, 0x00998877, 0x42, 0x10};
      gap();
      struct scenario w = {"test-win32-sync", {push(sync_words, 4, true), args(0, 4)}, 2, 0, 0};
      CHECK(run(&runtime_ctx, &w) == VK_ERROR_FEATURE_NOT_PRESENT);
      CHECK(run(&kmt_ctx, &w) == VK_ERROR_FEATURE_NOT_PRESENT);
      CHECK(record_count[ROUTE_RUNTIME] == seen && record_count[ROUTE_KMT] == kmt_seen);
   }
   (void)runtime_before;
   CHECK(!mems[0].refs && !mems[0].maps && !mems[1].refs && !mems[1].maps);
   CHECK(payload_allocs == payload_frees);
#ifdef TG_EXPECT_BASELINE
   CHECK(failures[ROUTE_RUNTIME] == 5);
   printf("BASELINE: %u of 5 indirect scenarios fail on runtime-owned contexts; 0 on KMT-owned contexts\n",
          failures[ROUTE_RUNTIME]);
#else
   printf("PASS NVK: %u scenarios, %u submissions per route, runtime payloads byte-identical to KMT; "
          "%u builder allocations freed; failures propagate without callbacks or leaks\n",
          n, record_count[ROUTE_KMT], payload_allocs);
#endif
   return 0;
}
