/* SPDX-License-Identifier: MIT */
#ifndef TEGRA_GPU_ALLOCATION_ABI_H
#define TEGRA_GPU_ALLOCATION_ABI_H
#include <stdint.h>
#include "abi_layout.h"

#define TG_GPU_ALLOCATION_ABI 1u
#define TG_GPU_ALLOCATION_CPU_VISIBLE 1u
#define TG_GPU_ALLOCATION_DISPLAY_PRIMARY 2u
#define TG_GPU_ALLOCATION_LINEAR_SURFACE 4u
/* Shared KMD/UMD description of GPU storage. DISPLAY_PRIMARY selects the
 * fixed native scanout format and contiguous VidMm segment. No request
 * supplies an address. GPU VA alignment is chosen when mapping the allocation.
 * Host-visible backing is initially write-combined; cached/coherent memory
 * types are not advertised by this request.
 */
struct tg_gpu_allocation_request {
    uint32_t version, flags;
    uint64_t bytes;
};
TG_GPU_ABI_ASSERT(sizeof(struct tg_gpu_allocation_request) == 16, "tg_gpu_allocation_request size");
TG_GPU_ABI_OFFSET(tg_gpu_allocation_request, version, 0);
TG_GPU_ABI_OFFSET(tg_gpu_allocation_request, flags, 4);
TG_GPU_ABI_OFFSET(tg_gpu_allocation_request, bytes, 8);

/* Explicit pitch-linear primary/shadow layout. Format and Rotation use the
 * numeric D3DDDIFORMAT and D3DDDI_ROTATION values; neither is a raw display
 * register value. Width/Height/Pitch and Rotation describe allocation storage.
 * ModeRotation is the primary's display-mode rotation for DescribeAllocation,
 * independent of storage: NONPREROTATED pixels still scan out in portrait.
 * Zero retains the old descriptor's Rotation value. Shadows leave it zero.
 * This uses the last formerly reserved DWORD without changing the size;
 * older KMDs reject nonzero values instead of misinterpreting the layout.
 * The old 32-byte portrait descriptor ended with a zero reserved word and
 * is still accepted by the KMD. New producers supply all 48 bytes. */
#define TG_GPU_PRIMARY_LEGACY_BYTES 32u
struct tg_gpu_primary_allocation_request {
    struct tg_gpu_allocation_request Buffer;
    uint32_t Format;
    struct { uint32_t Numerator, Denominator; } RefreshRate;
    uint32_t Rotation;
    uint32_t Width, Height, Pitch, ModeRotation;
};
TG_GPU_ABI_ASSERT(sizeof(struct tg_gpu_primary_allocation_request) == 48, "tg_gpu_primary_allocation_request size");
TG_GPU_ABI_OFFSET(tg_gpu_primary_allocation_request, Buffer, 0);
TG_GPU_ABI_OFFSET(tg_gpu_primary_allocation_request, Format, 16);
TG_GPU_ABI_OFFSET(tg_gpu_primary_allocation_request, RefreshRate, 20);
TG_GPU_ABI_OFFSET(tg_gpu_primary_allocation_request, RefreshRate.Numerator, 20);
TG_GPU_ABI_OFFSET(tg_gpu_primary_allocation_request, RefreshRate.Denominator, 24);
TG_GPU_ABI_OFFSET(tg_gpu_primary_allocation_request, Rotation, 28);
TG_GPU_ABI_OFFSET(tg_gpu_primary_allocation_request, Width, 32);
TG_GPU_ABI_OFFSET(tg_gpu_primary_allocation_request, Height, 36);
TG_GPU_ABI_OFFSET(tg_gpu_primary_allocation_request, Pitch, 40);
TG_GPU_ABI_OFFSET(tg_gpu_primary_allocation_request, ModeRotation, 44);

/* Existing linear-surface ABI: 128-byte rows, four-row storage height,
 * and page-rounded backing. Format uses D3DDDIFORMAT values. */
struct tg_gpu_linear_allocation_request {
    struct tg_gpu_allocation_request Buffer;
    uint32_t Format, Width, Height, Pitch;
};
TG_GPU_ABI_ASSERT(sizeof(struct tg_gpu_linear_allocation_request) == 32, "tg_gpu_linear_allocation_request size");
TG_GPU_ABI_OFFSET(tg_gpu_linear_allocation_request, Buffer, 0);
TG_GPU_ABI_OFFSET(tg_gpu_linear_allocation_request, Format, 16);
TG_GPU_ABI_OFFSET(tg_gpu_linear_allocation_request, Width, 20);
TG_GPU_ABI_OFFSET(tg_gpu_linear_allocation_request, Height, 24);
TG_GPU_ABI_OFFSET(tg_gpu_linear_allocation_request, Pitch, 28);

/* Resource-level data precedes the UMD's image/layout descriptor. VidMm
 * retains that descriptor for OpenResource; the KMD validates only the
 * storage envelope. This is one atomic allocation set, as required when
 * creating a shared D3D resource. Appending allocations would invalidate
 * both its storage size and the retained layout descriptor.
 *
 * allocation_bytes is the sum of page-rounded allocation sizes. All fields
 * are values: the UMD payload must contain no process-local pointers or
 * handles. A resource without private data keeps the original buffer ABI.
 */
#define TG_GPU_RESOURCE_ABI 1u
struct tg_gpu_resource_request {
    uint32_t version, header_bytes;
    uint32_t allocation_count, driver_data_bytes;
    uint64_t allocation_bytes;
    uint32_t reserved[2];
};
TG_GPU_ABI_ASSERT(sizeof(struct tg_gpu_resource_request) == 32, "tg_gpu_resource_request size");
TG_GPU_ABI_OFFSET(tg_gpu_resource_request, version, 0);
TG_GPU_ABI_OFFSET(tg_gpu_resource_request, header_bytes, 4);
TG_GPU_ABI_OFFSET(tg_gpu_resource_request, allocation_count, 8);
TG_GPU_ABI_OFFSET(tg_gpu_resource_request, driver_data_bytes, 12);
TG_GPU_ABI_OFFSET(tg_gpu_resource_request, allocation_bytes, 16);
TG_GPU_ABI_OFFSET(tg_gpu_resource_request, reserved, 24);
#endif
