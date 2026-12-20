/* SPDX-License-Identifier: MIT */
#ifndef TEGRA_GPU_MEMORY_POLICY_H
#define TEGRA_GPU_MEMORY_POLICY_H
/* Ordinary-allocation admission for one adapter start: integer rules only,
 * shared by the KMD and its host controls. No WDK dependency.
 *
 * The working set is ordinary allocations plus the scanout segment, as the
 * fixed 512 MiB budget was. It grows with physical RAM up to half of it, the
 * share Mesa's os_gpu_heap_size heuristic already gives a GPU heap on systems
 * of up to 4 GiB, less the largest page-table pool the growth can require,
 * and never beyond TG_GPU_WORKING_SET_MAX_BYTES. The legacy 512 MiB is the
 * minimum, and the whole result with less than about 1.2 GiB of RAM.
 * Under the OS low-memory condition a new charge is admitted only within the
 * legacy floor; existing allocations are never revoked.
 */
#include <stdbool.h>
#include <stdint.h>
#include "adapter_abi.h"
#include "memory_abi.h"
#include "../core/gm20b_mmu.h"

/* One leaf page table maps one directory entry: 64 MiB of GPU VA. */
#define TG_GPU_WORKING_SET_GRANULE (UINT64_C(1) << TG_GPU_DIRECTORY_SHIFT)
/* The legacy 16 MiB pool, sized from the .150 desktop exhaustion record. */
#define TG_GPU_BASE_TABLE_COUNT 128u
/* Each 64 MiB of growth may be mapped densely by its owner and by one
 * importer (for example DWM composing a shared surface). */
#define TG_GPU_GROWTH_TABLES 2u
#define TG_GPU_MAX_TABLE_COUNT (TG_GPU_BASE_TABLE_COUNT + TG_GPU_GROWTH_TABLES * \
    (uint32_t)((TG_GPU_WORKING_SET_MAX_BYTES - TG_GPU_MEMORY_BUDGET_BYTES) / TG_GPU_WORKING_SET_GRANULE))
#define TG_GPU_MAX_TABLE_BYTES ((uint64_t)TG_GPU_MAX_TABLE_COUNT * TG_GPU_TABLE_BYTES)

_Static_assert(TG_GPU_WORKING_SET_MAX_BYTES % TG_GPU_WORKING_SET_GRANULE == 0, "working-set granule");
_Static_assert(TG_GPU_MEMORY_BUDGET_BYTES % TG_GPU_WORKING_SET_GRANULE == 0, "legacy working set");
_Static_assert(TG_GPU_MAX_TABLE_BYTES < (UINT64_C(1) << 31), "table pool fits SIZE_T and ULONG");

static inline uint64_t
tg_gpu_working_set_bytes(uint64_t physical_bytes)
{
    uint64_t share = physical_bytes / 2u;
    share = share > TG_GPU_MAX_TABLE_BYTES ? share - TG_GPU_MAX_TABLE_BYTES : 0;
    share -= share % TG_GPU_WORKING_SET_GRANULE;
    if (share <= TG_GPU_MEMORY_BUDGET_BYTES)
        return TG_GPU_MEMORY_BUDGET_BYTES;
    return share < TG_GPU_WORKING_SET_MAX_BYTES ? share : TG_GPU_WORKING_SET_MAX_BYTES;
}

/* Page-table segment for a working set; the legacy working set keeps the
 * legacy 128-table pool byte for byte. */
static inline uint64_t
tg_gpu_table_pool_bytes(uint64_t working_set)
{
    uint64_t tables = TG_GPU_BASE_TABLE_COUNT;
    if (working_set > TG_GPU_WORKING_SET_MAX_BYTES)
        working_set = TG_GPU_WORKING_SET_MAX_BYTES;
    if (working_set > TG_GPU_MEMORY_BUDGET_BYTES)
        tables += TG_GPU_GROWTH_TABLES * ((working_set - TG_GPU_MEMORY_BUDGET_BYTES +
            TG_GPU_WORKING_SET_GRANULE - 1) / TG_GPU_WORKING_SET_GRANULE);
    return tables * TG_GPU_TABLE_BYTES;
}

/* The legacy rule, 512 MiB minus the scanout segment. */
static inline uint64_t
tg_gpu_ordinary_floor(uint64_t scanout_bytes)
{
    return scanout_bytes < TG_GPU_MEMORY_BUDGET_BYTES ? TG_GPU_MEMORY_BUDGET_BYTES - scanout_bytes : 0;
}

/* A zero working set (an engine that was never sized) is the legacy rule. */
static inline uint64_t
tg_gpu_ordinary_ceiling(uint64_t working_set, uint64_t scanout_bytes)
{
    const uint64_t floor = tg_gpu_ordinary_floor(scanout_bytes);
    if (working_set > TG_GPU_WORKING_SET_MAX_BYTES)
        working_set = TG_GPU_WORKING_SET_MAX_BYTES;
    const uint64_t grown = working_set > scanout_bytes ? working_set - scanout_bytes : 0;
    return grown > floor ? grown : floor;
}

static inline uint64_t
tg_gpu_ordinary_limit(uint64_t working_set, uint64_t scanout_bytes, bool low_memory)
{
    return low_memory ? tg_gpu_ordinary_floor(scanout_bytes) :
        tg_gpu_ordinary_ceiling(working_set, scanout_bytes);
}

/* Admit `bytes` more against `charged` within `limit`, overflow-safe. */
static inline bool
tg_gpu_ordinary_fits(uint64_t charged, uint64_t bytes, uint64_t limit)
{
    return charged <= limit && bytes <= limit - charged;
}

#endif
