/* SPDX-License-Identifier: MIT */
#ifndef TG_GPU_MEMORY_QUERY_ABI_H
#define TG_GPU_MEMORY_QUERY_ABI_H
#include <stdbool.h>
#include <stdint.h>
#include "abi_layout.h"
#include "adapter_abi.h"
#include "display_abi.h"

/* The KMD's admission rule for ordinary allocations: every allocation except
 * display primaries, charged to one adapter-wide counter shared by all
 * processes. Appended after the display trailer of the UMDRIVERPRIVATE reply.
 *
 * The 48-byte base keeps memory_budget_bytes at the legacy 512 MiB, which
 * older NVK, tgd3d and D3D10 builds require exactly. Only a caller that asks
 * for this trailer sees a larger ceiling. Zero-initialize the reply: an older
 * KMD leaves the trailer untouched, and NVK then keeps the legacy ceiling.
 */
#define TG_MEMORY_QUERY_ABI 0x00010001u
#define TG_MEMORY_QUERY_LOW_MEMORY 1u /* admission is held at the floor now */
/* Largest working set (ordinary allocations plus the scanout segment) a KMD
 * may derive from physical memory. The page-table pool grows with it. */
#define TG_GPU_WORKING_SET_MAX_BYTES (UINT64_C(2048) * 1024 * 1024)

struct tg_gpu_memory_info {
   uint32_t version, size, flags, reserved;
   uint64_t limit_bytes;    /* admission limit for a new charge, now */
   uint64_t ceiling_bytes;  /* limit while the OS reports no low-memory condition */
   uint64_t floor_bytes;    /* legacy limit: 512 MiB minus the scanout segment */
   uint64_t charged_bytes;  /* adapter-wide ordinary charge, all processes */
   uint64_t scanout_bytes;  /* scanout segment; not part of the charge */
   uint64_t table_bytes;    /* page-table segment; not part of the charge */
   uint64_t physical_bytes; /* RAM the ceiling was derived from; 0 if unknown */
};
struct tg_gpu_adapter_memory_info {
   struct tg_gpu_adapter_display_info display;
   struct tg_gpu_memory_info memory;
};
TG_GPU_ABI_ASSERT(sizeof(struct tg_gpu_memory_info) == 72, "memory trailer ABI");
TG_GPU_ABI_ASSERT(sizeof(struct tg_gpu_adapter_memory_info) == 240, "memory query ABI");
TG_GPU_ABI_OFFSET(tg_gpu_adapter_memory_info, memory, 168);
TG_GPU_ABI_OFFSET(tg_gpu_memory_info, limit_bytes, 16);
TG_GPU_ABI_OFFSET(tg_gpu_memory_info, ceiling_bytes, 24);
TG_GPU_ABI_OFFSET(tg_gpu_memory_info, floor_bytes, 32);
TG_GPU_ABI_OFFSET(tg_gpu_memory_info, charged_bytes, 40);
TG_GPU_ABI_OFFSET(tg_gpu_memory_info, scanout_bytes, 48);
TG_GPU_ABI_OFFSET(tg_gpu_memory_info, table_bytes, 56);
TG_GPU_ABI_OFFSET(tg_gpu_memory_info, physical_bytes, 64);

/* Accept a trailer only as a whole and only with the KMD's own invariants:
 * floor + scanout is the legacy 512 MiB, ceiling + scanout never exceeds the
 * maximum working set, and the limit is the ceiling or, under low memory,
 * the floor. The charge may exceed the limit after memory became low.
 */
static inline bool
tg_gpu_memory_info_valid(const struct tg_gpu_memory_info *m)
{
   if (m->version != TG_MEMORY_QUERY_ABI || m->size != sizeof(*m) || m->reserved ||
       (m->flags & ~TG_MEMORY_QUERY_LOW_MEMORY) ||
       m->scanout_bytes >= TG_GPU_MEMORY_BUDGET_BYTES ||
       m->floor_bytes != TG_GPU_MEMORY_BUDGET_BYTES - m->scanout_bytes ||
       m->ceiling_bytes < m->floor_bytes ||
       m->ceiling_bytes > TG_GPU_WORKING_SET_MAX_BYTES - m->scanout_bytes ||
       (m->ceiling_bytes & 4095))
      return false;
   return m->limit_bytes ==
      ((m->flags & TG_MEMORY_QUERY_LOW_MEMORY) ? m->floor_bytes : m->ceiling_bytes);
}

/* The ordinary ceiling a UMD applies to its heap size and device counter. */
static inline uint64_t
tg_gpu_memory_ceiling(uint64_t legacy, const struct tg_gpu_memory_info *m)
{
   return m && tg_gpu_memory_info_valid(m) ? m->ceiling_bytes : legacy;
}

/* What any process can still charge before the KMD rejects a new allocation. */
static inline uint64_t
tg_gpu_memory_headroom(const struct tg_gpu_memory_info *m)
{
   return m->charged_bytes < m->limit_bytes ? m->limit_bytes - m->charged_bytes : 0;
}

#endif
