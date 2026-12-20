/* SPDX-License-Identifier: MIT */
/* KMD half of tests/test_runtime_indirect_submit.py.
 *
 * Compiles TgGpuCaptureCommandSnapshot() and TgGpuFreeCommandSnapshot() from
 * windows/command_snapshot.c with core/command_stream.c. Pool, timing and
 * WDDM argument types are host stand-ins.
 *
 * Each runtime-route submission recorded by the tgd3d stage becomes the
 * DXGKARG_SUBMITCOMMANDVIRTUAL dxgkrnl builds from D3DDDICB_SUBMITCOMMAND:
 * Commands and CommandLength become the DMA address and size, and the private
 * data is copied into a buffer of the context's DmaBufferPrivateDataSize. The
 * matching KMT-route submission is serialized as tg_kmt_submit_primaries() or
 * tg_kmt_submit_payload() passes it to D3DKMTSubmitCommand. Both must give the
 * same arguments and the same KMD snapshot. Not a dxgkrnl or GPU test.
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../core/command_stream.h"
#include "submit_abi.h"
#include "native_payload.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

typedef int32_t NTSTATUS;
typedef uint32_t UINT;
typedef uint32_t ULONG;
typedef uint64_t ULONGLONG;
typedef unsigned char UCHAR;
typedef unsigned char BOOLEAN;
typedef void VOID;
typedef void *HANDLE;
#define TRUE 1
#define FALSE 0
#define STATUS_SUCCESS ((NTSTATUS)0)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xC000000Du)
#define STATUS_NO_MEMORY ((NTSTATUS)0xC0000017u)
#define PAGED_CODE() ((void)0)
#define POOL_FLAG_NON_PAGED 0x40ull
#define RtlCopyMemory(d, s, n) memcpy((d), (s), (n))
#define RtlZeroMemory(d, n) memset((d), 0, (n))
#define TAG 0x53674754u /* command_snapshot.c */

static unsigned pool_allocs, pool_frees;
static void *ExAllocatePool2(ULONGLONG flags, size_t bytes, ULONG tag)
{
   CHECK(flags == POOL_FLAG_NON_PAGED && tag == TAG);
   ++pool_allocs;
   return malloc(bytes);
}
static void ExFreePoolWithTag(void *p, ULONG tag)
{
   CHECK(p && tag == TAG);
   ++pool_frees;
   free(p);
}

enum tg_gpu_timing_kind { TgGpuTimingAdmission = 1, TgGpuTimingCapture, TgGpuTimingWorker };
typedef struct _TG_GPU_SUBMISSION_TIMING {
   ULONG Kind, Fence, ContextId, Flags, Bytes, Polls;
   NTSTATUS Status;
   ULONG Reserved;
   ULONGLONG Ticks[12];
} TG_GPU_SUBMISSION_TIMING;
static TG_GPU_SUBMISSION_TIMING last_timing;
static TG_GPU_SUBMISSION_TIMING *TgGpuBeginTiming(TG_GPU_SUBMISSION_TIMING *s, enum tg_gpu_timing_kind kind)
{
   memset(s, 0, sizeof(*s));
   s->Kind = kind;
   return s;
}
static VOID TgGpuMarkTiming(TG_GPU_SUBMISSION_TIMING *s, ULONG slot) { if (s) s->Ticks[slot] = slot; }
static VOID TgGpuEndTiming(TG_GPU_SUBMISSION_TIMING *s, NTSTATUS status)
{
   if (s) { s->Status = status; last_timing = *s; }
}

/* The members TgGpuCaptureCommandSnapshot() reads. */
typedef struct _DXGKARG_SUBMITCOMMANDVIRTUAL {
   HANDLE hContext;
   uint64_t DmaBufferVirtualAddress;
   UINT DmaBufferSize;
   void *pDmaBufferPrivateData;
   UINT DmaBufferPrivateDataSize;
   UINT DmaBufferUmdPrivateDataSize;
   UINT SubmissionFenceId;
} DXGKARG_SUBMITCOMMANDVIRTUAL;

#include TG_SNAPSHOT_TYPE_FRAGMENT
#include TG_CAPTURE_FRAGMENT

/* windows/context.c gives application contexts, including the D3D runtime's,
 * sizeof(TG_GPU_QUEUE_ENTRY) plus this much private data. */
#define APP_PRIVATE_BYTES ((UINT)(sizeof(struct tg_gpu_submit_request) + \
   sizeof(struct tg_gpu_submit_indirect) + TG_GPU_SUBMIT_MAX_BYTES))

struct nvk_record { uint32_t kind, scenario, count, bytes; uint64_t address; uint32_t written[16]; };
struct dma_record {
   uint32_t scenario, sequence;
   uint64_t commands;
   uint32_t command_length, private_bytes, count, kind;
   uint32_t written[16];
};
_Static_assert(sizeof(struct nvk_record) == 88, "NVK record header");
_Static_assert(sizeof(struct dma_record) == 96, "DMA record header");

/* One D3DDDICB_SUBMITCOMMAND / D3DKMT_SUBMITCOMMAND as the KMD will see it. */
struct submission {
   uint32_t scenario, kind, count;
   uint64_t commands;
   uint32_t command_length, private_bytes;
   uint32_t written[16];
   uint8_t *data;
};

static FILE *open_input(const char *path)
{
   FILE *f = fopen(path, "rb");
   CHECK(f);
   return f;
}

static unsigned read_runtime(const char *path, struct submission *out, unsigned max)
{
   FILE *f = open_input(path);
   unsigned n = 0;
   struct dma_record h;
   while (fread(&h, sizeof(h), 1, f) == 1) {
      CHECK(n < max && h.private_bytes && h.count <= 16);
      struct submission *s = &out[n++];
      *s = (struct submission){h.scenario, h.kind, h.count, h.commands, h.command_length,
                               h.private_bytes, {0}, malloc(h.private_bytes)};
      memcpy(s->written, h.written, sizeof(s->written));
      CHECK(s->data && fread(s->data, 1, h.private_bytes, f) == h.private_bytes);
   }
   CHECK(feof(f) && !fclose(f));
   return n;
}

/* Serialize as kmt_native.c does before D3DKMTSubmitCommand. */
static unsigned read_kmt(const char *path, struct submission *out, unsigned max)
{
   FILE *f = open_input(path);
   unsigned n = 0;
   struct nvk_record h;
   while (fread(&h, sizeof(h), 1, f) == 1) {
      CHECK(n < max && h.bytes && h.count <= 16);
      uint8_t *data = malloc(h.bytes);
      CHECK(data && fread(data, 1, h.bytes, f) == h.bytes);
      struct submission *s = &out[n++];
      *s = (struct submission){h.scenario, h.kind, h.count, h.address, 0, 0, {0}, NULL};
      memcpy(s->written, h.written, sizeof(s->written));
      if (h.kind == 1) { /* tg_kmt_submit_primaries() -> tg_kmt_submit_indirect(..., NULL, ...) */
         CHECK(tg_native_submit_valid(9, h.address, h.bytes, NULL, h.count, h.written, 16));
         const uint32_t header = sizeof(struct tg_gpu_submit_request);
         s->data = malloc(header + h.bytes);
         CHECK(s->data);
         s->private_bytes = tg_native_payload_write_header(s->data, h.bytes, NULL);
         memcpy(s->data + header, data, h.bytes);
         s->command_length = h.bytes;
         free(data);
      } else { /* tg_kmt_submit_payload() */
         s->command_length = tg_native_payload_command_bytes(9, h.address, data, h.bytes, h.count,
                                                             h.written, 16);
         CHECK(s->command_length);
         s->private_bytes = h.bytes;
         s->data = data;
      }
   }
   CHECK(feof(f) && !fclose(f));
   return n;
}

static const struct tg_gpu_command_va va = {0x300000000, 0x80000000, 0x80100000};
static UINT fence;

/* What dxgkrnl passes to DxgkDdiSubmitCommandVirtual for one submission. */
static NTSTATUS capture(const struct submission *s, UINT context_private, UINT dma_size,
                        UINT umd_size, TG_GPU_COMMAND_SNAPSHOT **out)
{
   CHECK(umd_size <= s->private_bytes);
   uint8_t *kernel = calloc(1, context_private);
   CHECK(kernel);
   memcpy(kernel, s->data, umd_size < context_private ? umd_size : context_private);
   const DXGKARG_SUBMITCOMMANDVIRTUAL a = {
      .hContext = (HANDLE)(uintptr_t)0x44, .DmaBufferVirtualAddress = s->commands,
      .DmaBufferSize = dma_size, .pDmaBufferPrivateData = kernel,
      .DmaBufferPrivateDataSize = context_private, .DmaBufferUmdPrivateDataSize = umd_size,
      .SubmissionFenceId = ++fence,
   };
   const NTSTATUS status = TgGpuCaptureCommandSnapshot(&a, &va, out);
   free(kernel);
   return status;
}

static bool same_info(const struct tg_gpu_command_info *a, const struct tg_gpu_command_info *b)
{
   for (unsigned e = 0; e < TG_GPU_PROGRAM_ENGINES; ++e)
      for (unsigned p = 0; p < TG_GPU_TEXTURE_POOLS; ++p)
         if (a->texture_pool[e][p].base != b->texture_pool[e][p].base ||
             a->texture_pool[e][p].end != b->texture_pool[e][p].end)
            return false;
   return a->va_end == b->va_end && a->reserved_base == b->reserved_base &&
          !memcmp(a->programs.end, b->programs.end, sizeof(a->programs.end)) &&
          !memcmp(a->programs.graphics_offset, b->programs.graphics_offset,
                  sizeof(a->programs.graphics_offset)) &&
          a->programs.graphics_enabled == b->programs.graphics_enabled &&
          a->programs.shadow_mode == b->programs.shadow_mode &&
          !memcmp(a->requires_texture_pool, b->requires_texture_pool, sizeof(a->requires_texture_pool)) &&
          a->compute_slm.bytes_per_tpc == b->compute_slm.bytes_per_tpc &&
          a->compute_slm.va_end == b->compute_slm.va_end &&
          a->required_compute_slm_per_tpc == b->required_compute_slm_per_tpc &&
          a->requires_program == b->requires_program && a->uploads_mme == b->uploads_mme &&
          a->requires_mme == b->requires_mme && a->requires_cb0 == b->requires_cb0 &&
          a->has_qmd == b->has_qmd && a->cb0_end == b->cb0_end;
}

int main(int argc, char **argv)
{
   CHECK(argc == 3); /* runtime-route DMA records, KMT-route NVK records */
   static struct submission rt[64], kmt[64];
   const unsigned n = read_runtime(argv[1], rt, 64), k = read_kmt(argv[2], kmt, 64);
   CHECK(n && n == k);

   unsigned indirect = 0, qmd = 0;
   for (unsigned i = 0; i < n; ++i) {
      const struct submission *r = &rt[i], *m = &kmt[i];
      /* The D3D runtime route and D3DKMTSubmitCommand carry the same call. */
      CHECK(r->scenario == m->scenario && r->kind == m->kind && r->commands == m->commands &&
            r->command_length == m->command_length && r->private_bytes == m->private_bytes &&
            r->count == m->count && !memcmp(r->written, m->written, sizeof(r->written)) &&
            !memcmp(r->data, m->data, r->private_bytes));
      CHECK(r->private_bytes <= APP_PRIVATE_BYTES); /* dxgkrnl's limit for the context */
      TG_GPU_COMMAND_SNAPSHOT *a = NULL, *b = NULL;
      CHECK(capture(r, APP_PRIVATE_BYTES, r->command_length, r->private_bytes, &a) == STATUS_SUCCESS);
      CHECK(last_timing.Kind == TgGpuTimingCapture && last_timing.Fence == fence &&
            last_timing.Bytes == r->command_length && last_timing.Flags == (r->kind == 2) &&
            last_timing.Status == STATUS_SUCCESS);
      CHECK(capture(m, APP_PRIVATE_BYTES, m->command_length, m->private_bytes, &b) == STATUS_SUCCESS);
      CHECK(a && b && a->Bytes == b->Bytes && a->Bytes == r->command_length &&
            a->HasIndirect == b->HasIndirect && a->HasIndirect == (r->kind == 2) &&
            a->Indirect.address == b->Indirect.address && a->Indirect.bytes == b->Indirect.bytes &&
            a->Indirect.suffix_offset == b->Indirect.suffix_offset &&
            !memcmp(a->Words, b->Words, a->Bytes) && same_info(&a->Info, &b->Info));
      if (r->kind == 2) {
         struct tg_gpu_submit_indirect d;
         memcpy(&d, r->data + sizeof(struct tg_gpu_submit_request), sizeof(d));
         CHECK(a->Indirect.address == d.address && a->Indirect.bytes == d.bytes &&
               a->Indirect.suffix_offset == d.suffix_offset && a->Info.requires_mme);
         ++indirect;
         qmd += a->Info.has_qmd;
      }
      TgGpuFreeCommandSnapshot(a);
      TgGpuFreeCommandSnapshot(b);
   }
   CHECK(indirect && qmd == 1);

   /* The KMD rejects the shapes a wrong runtime-route call would deliver. */
   unsigned rejected = 0;
   for (unsigned i = 0; i < n; ++i) {
      const struct submission *r = &rt[i];
      if (r->kind != 2) continue;
      TG_GPU_COMMAND_SNAPSHOT *s = (TG_GPU_COMMAND_SNAPSHOT *)(uintptr_t)1;
      /* CommandLength set to the private data size. */
      CHECK(capture(r, APP_PRIVATE_BYTES, r->private_bytes, r->private_bytes, &s) == STATUS_INVALID_PARAMETER && !s);
      /* Truncated private data. */
      CHECK(capture(r, APP_PRIVATE_BYTES, r->command_length, r->private_bytes - 4, &s) == STATUS_INVALID_PARAMETER);
      /* A context without room for the indirect descriptor. */
      CHECK(capture(r, r->private_bytes - 4, r->command_length, r->private_bytes, &s) == STATUS_INVALID_PARAMETER);
      /* The indirect descriptor read as linear commands. */
      struct submission v1 = *r;
      v1.data = malloc(r->private_bytes);
      CHECK(v1.data);
      memcpy(v1.data, r->data, r->private_bytes);
      struct tg_gpu_submit_request q;
      memcpy(&q, v1.data, sizeof(q));
      q.version = TG_GPU_SUBMIT_ABI;
      memcpy(v1.data, &q, sizeof(q));
      CHECK(capture(&v1, APP_PRIVATE_BYTES, r->command_length, r->private_bytes, &s) == STATUS_INVALID_PARAMETER);
      free(v1.data);
      rejected += 4;
   }
   for (unsigned i = 0; i < n; ++i) { free(rt[i].data); free(kmt[i].data); }
   CHECK(pool_allocs == pool_frees);
   printf("PASS KMD: %u runtime-route submissions (%u indirect, %u with a QMD) captured identically to "
          "D3DKMTSubmitCommand; %u malformed runtime-route shapes rejected; %u pool allocations freed\n",
          n, indirect, qmd, rejected, pool_allocs);
   return 0;
}
